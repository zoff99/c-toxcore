/*
 * test_ngcft_identity.c - the bytes never go to the wrong peer, the wrong group
 * or the wrong file.
 *
 * Tox gives group numbers and peer ids to somebody else after a while. Here
 * this happens all the time, much more often than in real life.
 */
#include "test_app.h"

static bool g_shuffle = false;

/* Give all groups and all peers new numbers, often the old number of another. */
static void shuffle_numbers(void)
{
    for (int i = 0; i < MAX_APPS; i++)
    {
        if (g_apps[i] == NULL)
        {
            continue;
        }

        uint32_t first = mock_random(MOCK_MAX_GROUPS);

        for (int group = 0; group < MOCK_MAX_GROUPS; group++)
        {
            mock_set_group_number(g_apps[i]->tox, group,
                                  (first + (uint32_t)group) % MOCK_MAX_GROUPS);
            uint32_t first_peer = mock_random(MAX_APPS);

            for (int k = 0; k < MAX_APPS; k++)
            {
                if (g_apps[k] != NULL)
                {
                    mock_set_peer_id(g_apps[i]->tox, group, g_apps[k]->tox,
                                     (first_peer + (uint32_t)k) % MAX_APPS);
                }
            }
        }
    }
}

/* The numbers change while the app reads the file. So ngcft must not look them
 * up before the callback. */
static bool on_read_and_shuffle(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                                const uint8_t *receiver_key, const uint8_t *file_id,
                                uint64_t position, uint8_t *data, size_t length, void *user_data)
{
    if (g_shuffle)
    {
        shuffle_numbers();
    }

    return on_read(tox, group_id, sender_key, receiver_key, file_id, position, data, length,
                   user_data);
}

/* 4 clients in 3 groups. Everybody sends a file to everybody in each group. All
 * files have the same file_id, but another content. */
static bool test_numbers_change_all_the_time(void)
{
    App *apps[4];
    mock_seed(3);
    mock_net(5, 30, 30);

    for (int i = 0; i < 4; i++)
    {
        apps[i] = app_new();
        mock_join(apps[i]->tox, 1);
        mock_join(apps[i]->tox, 2);
        ngcft_set_on_read_cb(apps[i]->ft, on_read_and_shuffle, apps[i]);
    }

    g_shuffle = true;

    for (int group = 0; group < 3; group++)
    {
        for (int i = 0; i < 4; i++)
        {
            for (int k = 0; k < 4; k++)
            {
                if (i != k)
                {
                    Test_Transfer t = make_transfer(apps[i], apps[k], group, 1);
                    file_fill(from_file(&t), (uint32_t)(group * 16 + i * 4 + k), 60000);
                    T_ASSERT_TRUE(offer(&t), "offer");
                }
            }
        }
    }

    for (int round = 0; round < 1500; round++)
    {
        shuffle_numbers();
        mock_advance(20);
        mock_deliver();
        shuffle_numbers();

        for (int i = 0; i < 4; i++)
        {
            ngcft_iterate(apps[i]->ft, apps[i]->tox);
        }
    }

    for (int group = 0; group < 3; group++)
    {
        for (int i = 0; i < 4; i++)
        {
            for (int k = 0; k < 4; k++)
            {
                if (i != k)
                {
                    Test_Transfer t = make_transfer(apps[i], apps[k], group, 1);
                    T_ASSERT_TRUE(is_complete(&t), "complete with the right content");
                }
            }
        }
    }

    for (int i = 0; i < 4; i++)
    {
        T_ASSERT_INT_EQ(apps[i]->file_count, 18, "no transfer with wrong IDs");
    }

    T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    free_apps();
    return true;
}

/* ------------------------------------------------------------------ */

typedef struct Recorded
{
    const Tox *from;
    size_t length;
    uint8_t data[1400];
} Recorded;

static Recorded g_record[2000];
static int g_record_count = 0;

static void spy(const Tox *from, const uint8_t *data, size_t length, bool lossless)
{
    (void)lossless;

    if (g_record_count < 2000)
    {
        g_record[g_record_count].from = from;
        g_record[g_record_count].length = length;
        memcpy(g_record[g_record_count].data, data, length);
        g_record_count++;
    }
}

/* Record a transfer from a to b. Then the same packets come from a wrong peer,
 * in the wrong group, or from the wrong side. Nothing may happen. */
static bool test_packets_from_somebody_else(void)
{
    App *a = app_new();
    App *b = app_new();
    App *c = app_new();
    mock_join(a->tox, 1);
    mock_join(b->tox, 1);
    mock_join(c->tox, 1);
    mock_net(0, 30, 0);
    mock_set_spy(spy);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 1, 100000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(700);
    T_ASSERT_TRUE(to_file(&t)->written > 0 && to_file(&t)->ended == 0, "it is in the middle");
    mock_set_spy(NULL);
    T_ASSERT_INT_GT(g_record_count, 20, "packets were recorded");

    int reads = from_file(&t)->reads;
    int writes = to_file(&t)->writes;
    uint32_t ends = mock_sent(0xC5) + mock_sent(0xC6);
    App *both[2] = { a, b };

    /* All bad packets that can end or change a transfer. */
    for (int id = 0xC0; id <= 0xC7; id++)
    {
        Recorded *r = &g_record[g_record_count];
        g_record_count++;
        static const size_t lengths[8] = { 130, 397, 138, 1361, 29, 129, 130, 129 };
        memset(r, 0, sizeof(Recorded));
        memcpy(r->data, g_record[0].data, 129);
        r->data[0] = (uint8_t)id;
        r->data[129] = 2;
        r->length = lengths[id - 0xC0];
    }

    for (int i = 0; i < g_record_count; i++)
    {
        const Recorded *r = &g_record[i];

        for (int k = 0; k < 2; k++)
        {
            App *victim = both[k];
            App *other = both[1 - k];
            uint32_t c_id = mock_get_peer_id(victim->tox, 0, c->tox);
            uint32_t other_id = mock_get_peer_id(victim->tox, 1, other->tox);
            ngcft_feed(victim->tox, 0, c_id, r->data, r->length, victim->ft);
            ngcft_feed(victim->tox, 1, other_id, r->data, r->length, victim->ft);

            /* Unknown numbers: the peer has just left. */
            ngcft_feed(victim->tox, 0, 63, r->data, r->length, victim->ft);
            ngcft_feed(victim->tox, 63, c_id, r->data, r->length, victim->ft);
        }

        /* c gets packets that are not for it. */
        ngcft_feed(c->tox, 0, mock_get_peer_id(c->tox, 0, a->tox), r->data, r->length, c->ft);
    }

    for (int i = 0; i < 3; i++)
    {
        ngcft_iterate(g_apps[i]->ft, g_apps[i]->tox);
    }

    T_ASSERT_INT_EQ(from_file(&t)->reads, reads, "no DATA was sent");
    T_ASSERT_INT_EQ(to_file(&t)->writes, writes, "nothing was written");
    T_ASSERT_INT_EQ(from_file(&t)->ended + to_file(&t)->ended, 0, "it did not end");
    T_ASSERT_INT_EQ(mock_sent(0xC5) + mock_sent(0xC6), ends, "no answer");
    T_ASSERT_INT_EQ(c->file_count, 0, "c knows nothing");
    step(5000);
    T_ASSERT_TRUE(is_complete(&t), "complete");
    free_apps();
    return true;
}

/* Our own key has changed: the old transfer must not go on with the new key. */
static bool test_own_key_changes(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 30, 0);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 1, 1000000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(1000);
    mock_new_key(a->tox, 0);
    step(100);
    T_ASSERT_INT_EQ(from_file(&t)->ended, 1, "ended");
    T_ASSERT_INT_EQ(from_file(&t)->reason, NGCFT_END_REASON_NOT_IN_GROUP, "reason");
    free_apps();
    return true;
}

/* file_ids that differ only in one bit. */
static bool test_similar_file_ids(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(10, 30, 30);
    Test_Transfer t[16];

    for (int i = 0; i < 16; i++)
    {
        t[i] = make_transfer(a, b, 0, 0);
        t[i].file_id[i * 2] = (uint8_t)(1 << (i % 8));
        file_fill(from_file(&t[i]), (uint32_t)i, 30000);
        T_ASSERT_TRUE(offer(&t[i]), "offer");
    }

    step(30000);

    for (int i = 0; i < 16; i++)
    {
        T_ASSERT_TRUE(is_complete(&t[i]), "complete");
    }

    free_apps();
    return true;
}

int main(void)
{
    printf("test_ngcft_identity\n");
    TEST_SUITE("never the wrong peer, group or file");
    RUN_TEST(test_numbers_change_all_the_time);
    RUN_TEST(test_packets_from_somebody_else);
    RUN_TEST(test_own_key_changes);
    RUN_TEST(test_similar_file_ids);
    SUITE_END();
    return test_summary("test_ngcft_identity");
}
