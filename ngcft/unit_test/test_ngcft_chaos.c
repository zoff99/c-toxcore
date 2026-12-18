/*
 * test_ngcft_chaos.c - random clients do random things for a long time, with
 * lost packets, sleeping phones and restarted apps.
 *
 * At the end, everything must have ended, and no file may be broken. If a run
 * fails, its seed is printed. Use ./test_ngcft_chaos SEED to see it again.
 */
#include "test_app.h"

#define CLIENTS 3
#define FILE_IDS 3

/* The content of each version of a file is made from this number. */
static uint32_t make_seed(const uint8_t *file_id, uint32_t version)
{
    return file_id[0] * 1000u + version;
}

static uint32_t g_version = 1;

/* Is this exactly one version of the file, and not a mix of two? */
static bool is_one_version(const App_File *file)
{
    for (uint32_t version = 1; version <= g_version; version++)
    {
        uint32_t seed = make_seed(file->file_id, version);
        uint64_t i = 0;

        while (i < file->size && file->bytes[i] == file_byte(seed, i))
        {
            i++;
        }

        if (i == file->size)
        {
            return true;
        }
    }

    return false;
}

static int g_completed = 0;

static void chaos_on_ended(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                           const uint8_t *receiver_key, const uint8_t *file_id,
                           NGCFT_End_Reason reason, void *user_data)
{
    App *app = (App *)user_data;
    on_ended(tox, group_id, sender_key, receiver_key, file_id, reason, user_data);
    uint8_t own_key[32];
    mock_key(app->tox, 0, own_key);
    bool is_receiver = memcmp(own_key, receiver_key, 32) == 0;

    if (reason == NGCFT_END_REASON_COMPLETE && is_receiver)
    {
        const App_File *file = app_file(app, group_id, sender_key, receiver_key, file_id);
        g_completed++;

        if (file->written != file->size || !is_one_version(file))
        {
            bad_call(app, "the file is complete, but its content is wrong");
        }
    }
}

static void chaos_start(App *app)
{
    ngcft_set_on_ended_cb(app->ft, chaos_on_ended, app);
}

static void random_action(App **apps, uint64_t *wake_up)
{
    int i = (int)mock_random(CLIENTS);
    int k = (i + 1 + (int)mock_random(CLIENTS - 1)) % CLIENTS;
    App *app = apps[i];
    uint8_t file_id = (uint8_t)(1 + mock_random(FILE_IDS));
    Test_Transfer t = make_transfer(app, apps[k], 0, file_id);
    Test_Transfer u = make_transfer(apps[k], app, 0, file_id);

    if (mock_is_frozen(app->tox))
    {
        return;
    }

    switch (mock_random(12))
    {
        case 0:
        case 1:
        case 2:
        {
            if (!from_file(&t)->is_active)
            {
                static const uint64_t sizes[5] = { 0, 1000, 60000, 300000, 300000 };
                file_fill(from_file(&t), make_seed(t.file_id, g_version), sizes[mock_random(5)]);
                offer(&t);
            }

            break;
        }

        case 3:
        case 4:
        {
            request(&u);
            break;
        }

        case 5:
        {
            stop(app, mock_random(2) == 0 ? &t : &u);
            break;
        }

        case 6:
        {
            answer(&u, mock_random(4) != 0);
            break;
        }

        case 7:
        {
            app->answer = (Answer)(mock_random(6) < 4 ? 0 : 1 + mock_random(2));
            break;
        }

        case 8:
        {
            /* Restart. The files that it sends can be different after that. */
            app_restart(app);
            chaos_start(app);
            g_version++;

            for (int n = 0; n < app->file_count; n++)
            {
                App_File *file = &app->files[n];

                if (file->can_read)
                {
                    file_fill(file, make_seed(file->file_id, g_version), file->size);
                }
            }

            break;
        }

        case 9:
        case 10:
        {
            static const uint32_t times[6] = { 1000, 20000, 50000, 100000, 290000, 500000 };
            wake_up[i] = ngcft_test_clock_ms() + mock_random(times[mock_random(6)]);

            if (mock_random(2) == 0)
            {
                mock_set_frozen(app->tox, true);
            }
            else
            {
                mock_set_online(app->tox, false);
            }

            break;
        }

        default:
        {
            mock_net(mock_random(40), 10 + mock_random(200), mock_random(200));
            break;
        }
    }
}

static bool chaos(uint64_t seed)
{
    App *apps[CLIENTS];
    uint64_t wake_up[CLIENTS] = { 0 };
    mock_seed(seed);
    mock_net(5, 50, 50);
    g_version = 1;

    for (int i = 0; i < CLIENTS; i++)
    {
        apps[i] = app_new();
        chaos_start(apps[i]);
    }

    for (int round = 0; round < 40000; round++)
    {
        for (int i = 0; i < CLIENTS; i++)
        {
            if (ngcft_test_clock_ms() >= wake_up[i])
            {
                mock_set_frozen(apps[i]->tox, false);
                mock_set_online(apps[i]->tox, true);
            }
        }

        if (mock_random(100) == 0)
        {
            random_action(apps, wake_up);
        }

        round_of_all(20 + mock_random(20));
    }

    /* Everything works again. After 12 minutes, all must have ended. */
    for (int i = 0; i < CLIENTS; i++)
    {
        mock_set_frozen(apps[i]->tox, false);
        mock_set_online(apps[i]->tox, true);
    }

    for (int i = 0; i < 12 * 60 * 20; i++)
    {
        round_of_all(50);
    }

    T_ASSERT_TRUE(apps_are_ok(), "callbacks and content");

    for (int i = 0; i < CLIENTS; i++)
    {
        for (int n = 0; n < apps[i]->file_count; n++)
        {
            T_ASSERT_FALSE(apps[i]->files[n].is_active, "everything has ended");
        }
    }

    uint32_t before = mock_sent(0xC0) + mock_sent(0xC1) + mock_sent(0xC6) + mock_sent(0xC7);
    step(60000);
    uint32_t after = mock_sent(0xC0) + mock_sent(0xC1) + mock_sent(0xC6) + mock_sent(0xC7);
    T_ASSERT_INT_EQ(after, before, "silence at the end");
    free_apps();
    return true;
}

static bool test_chaos(void)
{
    for (uint64_t seed = 1; seed <= 25; seed++)
    {
        if (!chaos(seed))
        {
            printf("seed %d\n", (int)seed);
            return false;
        }
    }

    T_ASSERT_INT_GT(g_completed, 100, "many files were complete");
    return true;
}

int main(int argc, char **argv)
{
    if (argc > 1)
    {
        return chaos((uint64_t)atoi(argv[1])) ? 0 : 1;
    }

    printf("test_ngcft_chaos\n");
    TEST_SUITE("chaos");
    RUN_TEST(test_chaos);
    SUITE_END();
    return test_summary("test_ngcft_chaos");
}
