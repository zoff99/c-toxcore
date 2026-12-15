/*
 * test_ngcft_api.c - parameters, return values, filenames, limits and what you
 * can do inside of a callback.
 */
#include "test_app.h"

static bool test_wrong_parameters(void)
{
    App *a = app_new();
    App *b = app_new();
    Test_Transfer t = make_transfer(a, b, 0, 1);
    const uint8_t *g = t.group_id;
    const uint8_t *s = t.sender_key;
    const uint8_t *r = t.receiver_key;
    const uint8_t *f = t.file_id;
    const uint8_t *name = (const uint8_t *)"x";
    NGCFT *ft = a->ft;

    T_ASSERT_FALSE(ngcft_offer(NULL, g, s, r, f, 0, 1, NULL, 0), "no ngcft");
    T_ASSERT_FALSE(ngcft_offer(ft, NULL, s, r, f, 0, 1, NULL, 0), "no group");
    T_ASSERT_FALSE(ngcft_offer(ft, g, NULL, r, f, 0, 1, NULL, 0), "no sender");
    T_ASSERT_FALSE(ngcft_offer(ft, g, s, NULL, f, 0, 1, NULL, 0), "no receiver");
    T_ASSERT_FALSE(ngcft_offer(ft, g, s, r, NULL, 0, 1, NULL, 0), "no file_id");
    T_ASSERT_FALSE(ngcft_offer(ft, g, s, s, f, 0, 1, NULL, 0), "to myself");
    T_ASSERT_FALSE(ngcft_offer(ft, g, s, r, f, 0, 1, NULL, 1), "no filename");
    T_ASSERT_FALSE(ngcft_offer(ft, g, s, r, f, 0, 1, name, 256), "filename too long");
    T_ASSERT_FALSE(ngcft_request(NULL, g, s, r, f), "no ngcft");
    T_ASSERT_FALSE(ngcft_request(ft, g, s, r, NULL), "no file_id");
    T_ASSERT_FALSE(ngcft_answer(NULL, g, s, r, f, true), "no ngcft");
    T_ASSERT_FALSE(ngcft_answer(ft, g, s, r, f, true), "unknown transfer");
    T_ASSERT_FALSE(ngcft_answer(ft, g, s, NULL, f, true), "no receiver");
    T_ASSERT_FALSE(ngcft_stop(NULL, g, s, r, f), "no ngcft");
    T_ASSERT_FALSE(ngcft_stop(ft, g, s, r, f), "unknown transfer");
    T_ASSERT_FALSE(ngcft_stop(ft, NULL, s, r, f), "no group");
    ngcft_iterate(NULL, a->tox);
    ngcft_iterate(ft, NULL);
    ngcft_feed(NULL, 0, 0, name, 1, ft);
    ngcft_feed(a->tox, 0, 0, NULL, 1, ft);
    ngcft_feed(a->tox, 0, 0, name, 0, ft);
    ngcft_feed(a->tox, 0, 0, name, 1, NULL);
    ngcft_set_on_offer_cb(NULL, on_offer, NULL);
    ngcft_kill(NULL);

    /* Not in this group, or not my key: on_ended tells it. */
    mock_group_id(2, t.group_id);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(20);
    T_ASSERT_INT_EQ(from_file(&t)->ended, 1, "ended");
    T_ASSERT_INT_EQ(from_file(&t)->reason, NGCFT_END_REASON_NOT_IN_GROUP, "reason");
    Test_Transfer wrong = make_transfer(b, a, 0, 1);
    T_ASSERT_TRUE(ngcft_offer(a->ft, wrong.group_id, wrong.sender_key, wrong.receiver_key,
                              wrong.file_id, 0, 1, NULL, 0), "offer with a wrong own key");
    App_File *file = app_file(a, wrong.group_id, wrong.sender_key, wrong.receiver_key,
                              wrong.file_id);
    file->is_active = true;
    step(20);
    T_ASSERT_INT_EQ(file->ended, 1, "ended");
    T_ASSERT_INT_EQ(file->reason, NGCFT_END_REASON_NOT_IN_GROUP, "reason");
    free_apps();
    return true;
}

typedef struct Name_Test
{
    const char *in;
    size_t in_length;
    const char *out;
} Name_Test;

static bool test_filenames(void)
{
    static const Name_Test names[] =
    {
        { "", 0, "" },
        { "a.txt", 5, "a.txt" },
        { "a\0b", 3, "a" },
        { "\0\0\0", 3, "" },
        { "\xC3\xA4.txt", 6, "\xC3\xA4.txt" },                        /* a umlaut */
        { "\xE2\x82\xAC", 3, "\xE2\x82\xAC" },                        /* euro */
        { "\xF0\x9F\x98\x80", 4, "\xF0\x9F\x98\x80" },                /* smiley */
        { "\xFF\xFEx", 3, "__x" },                                    /* never valid */
        { "x\xC3", 2, "x_" },                                         /* cut off */
        { "\xF0\x9F\x98", 3, "___" },                                 /* cut off */
        { "\xC0\xAF", 2, "__" },                                      /* a hidden slash */
        { "\xE0\x80\xAF", 3, "___" },                                 /* a hidden slash */
        { "\xED\xA0\x80", 3, "___" },                                 /* surrogate */
        { "\xF4\x90\x80\x80", 4, "____" },                            /* too big */
        { "\xC3(", 2, "_(" },
    };
    App *a = app_new();
    App *b = app_new();

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
    {
        Test_Transfer t = make_transfer(a, b, 0, (uint8_t)(i + 1));
        from_file(&t)->is_active = true;
        T_ASSERT_TRUE(ngcft_offer(a->ft, t.group_id, t.sender_key, t.receiver_key, t.file_id,
                                  0, 0, (const uint8_t *)names[i].in, names[i].in_length), "offer");
        step(100);
        T_ASSERT_INT_EQ(to_file(&t)->offers, 1, "on_offer");
        T_ASSERT_TRUE(strcmp(to_file(&t)->filename, names[i].out) == 0, names[i].out);
        T_ASSERT_INT_EQ(to_file(&t)->filename_length, strlen(names[i].out), "length");
    }

    /* The longest name has no null byte in the packet. */
    Test_Transfer t = make_transfer(a, b, 0, 99);
    memset(from_file(&t)->filename, 'x', 255);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(100);
    T_ASSERT_INT_EQ(to_file(&t)->filename_length, 255, "length");
    T_ASSERT_TRUE(strcmp(to_file(&t)->filename, from_file(&t)->filename) == 0, "name");
    free_apps();
    return true;
}

/* Not more than 64 transfers with one peer, but other peers still work. */
static bool test_limit_of_64_transfers(void)
{
    App *a = app_new();
    App *b = app_new();
    App *c = app_new();
    b->answer = ANSWER_LATER;

    for (int i = 0; i < 64; i++)
    {
        Test_Transfer t = make_transfer(a, b, 0, (uint8_t)(i + 1));
        T_ASSERT_TRUE(offer(&t), "offer");
    }

    Test_Transfer t = make_transfer(a, b, 0, 65);
    T_ASSERT_FALSE(offer(&t), "one too much");
    T_ASSERT_FALSE(ngcft_request(a->ft, t.group_id, t.receiver_key, t.sender_key, t.file_id),
                   "also in the other direction");
    Test_Transfer u = make_transfer(a, c, 0, 1);
    T_ASSERT_TRUE(offer(&u), "offer to another peer");
    step(1000);
    T_ASSERT_INT_EQ(b->file_count, 64, "all have arrived");

    /* One has ended. After END_ACK there is room for another one. */
    Test_Transfer first = make_transfer(a, b, 0, 1);
    T_ASSERT_TRUE(stop(a, &first), "stop");
    step(100);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(100);
    T_ASSERT_INT_EQ(to_file(&t)->offers, 1, "on_offer");
    free_apps();
    return true;
}

/* Ended transfers are forgotten after 6 minutes, also if the peer never comes back. */
static bool test_ended_transfers_are_forgotten(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_set_online(b->tox, false);

    for (int i = 0; i < 64; i++)
    {
        Test_Transfer t = make_transfer(a, b, 0, (uint8_t)(i + 1));
        T_ASSERT_TRUE(offer(&t) && stop(a, &t), "offer and stop");
    }

    step(350000);
    Test_Transfer t = make_transfer(a, b, 0, 65);
    T_ASSERT_FALSE(offer(&t), "not yet");
    step(11000);
    T_ASSERT_TRUE(offer(&t), "now there is room");
    free_apps();
    return true;
}

/* ngcft_iterate() is never called: not more than 4096 packets are kept. */
static bool test_full_inbox(void)
{
    App *a = app_new();
    App *b = app_new();
    Test_Transfer t = make_transfer(a, b, 0, 1);
    uint8_t end[130] = { 0xC6 };
    memcpy(end + 1, t.group_id, 32);
    memcpy(end + 33, t.sender_key, 32);
    memcpy(end + 65, t.receiver_key, 32);

    for (int i = 0; i < 5000; i++)
    {
        ngcft_feed(b->tox, 0, mock_get_peer_id(b->tox, 0, a->tox), end, 130, b->ft);
    }

    ngcft_iterate(b->ft, b->tox);
    T_ASSERT_INT_EQ(mock_sent(0xC5), 4096, "one END_ACK for each");
    free_apps();
    return true;
}

/* A bad peer offers and requests thousands of files. */
static bool test_flood(void)
{
    App *a = app_new();
    App *b = app_new();
    b->answer = ANSWER_LATER;
    Test_Transfer t = make_transfer(a, b, 0, 1);
    uint32_t peer_id = mock_get_peer_id(b->tox, 0, a->tox);

    for (int i = 0; i < 20000; i++)
    {
        uint8_t packet[397] = { 0 };
        bool is_init = i % 2 == 0;
        packet[0] = is_init ? 0xC1 : 0xC0;
        memcpy(packet + 1, t.group_id, 32);
        memcpy(packet + 33, is_init ? t.sender_key : t.receiver_key, 32);
        memcpy(packet + 65, is_init ? t.receiver_key : t.sender_key, 32);
        memcpy(packet + 97, &i, sizeof(i));
        packet[129] = 2;
        ngcft_feed(b->tox, 0, peer_id, packet, is_init ? 397 : 130, b->ft);

        if (i % 500 == 0)
        {
            ngcft_iterate(b->ft, b->tox);
        }
    }

    /* A full inbox must not break anything. */
    ngcft_iterate(b->ft, b->tox);
    T_ASSERT_TRUE(b->file_count <= 200, "not too many callbacks");
    int offers = 0;

    for (int i = 0; i < b->file_count; i++)
    {
        offers += b->files[i].offers;
    }

    T_ASSERT_TRUE(offers > 0 && offers <= 64, "not more than 64 offers");
    free_apps();
    return true;
}

/* Without callbacks, offers and requests are refused. */
static bool test_no_callbacks(void)
{
    App *a = app_new();
    App *b = app_new();
    ngcft_set_on_offer_cb(b->ft, NULL, NULL);
    ngcft_set_on_request_cb(b->ft, NULL, NULL);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    T_ASSERT_TRUE(offer(&t), "offer");
    Test_Transfer u = make_transfer(b, a, 0, 2);
    T_ASSERT_TRUE(request(&u), "request");
    step(1000);
    T_ASSERT_INT_EQ(from_file(&t)->reason, NGCFT_END_REASON_NOT_WANTED, "offer");
    T_ASSERT_INT_EQ(to_file(&u)->reason, NGCFT_END_REASON_NO_FILE, "request");
    T_ASSERT_TRUE(apps_are_ok(), "no on_ended for an app that knows nothing");
    ngcft_set_on_ended_cb(b->ft, NULL, NULL);
    T_ASSERT_INT_EQ(packets_in_a_minute(), 0, "silence at the end");

    /* No read and no write callback. */
    ngcft_set_on_read_cb(a->ft, NULL, NULL);
    ngcft_set_on_offer_cb(b->ft, on_offer, b);
    ngcft_set_on_ended_cb(b->ft, on_ended, b);
    t = make_transfer(a, b, 0, 3);
    file_fill(from_file(&t), 1, 5000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(1000);
    T_ASSERT_TRUE(both_ended(&t, NGCFT_END_REASON_NO_FILE), "no on_read");
    ngcft_set_on_read_cb(a->ft, on_read, a);
    ngcft_set_on_write_cb(b->ft, NULL, NULL);
    t = make_transfer(a, b, 0, 4);
    file_fill(from_file(&t), 1, 5000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(1000);
    T_ASSERT_TRUE(both_ended(&t, NGCFT_END_REASON_STOPPED), "no on_write");
    free_apps();
    return true;
}

/* ------------------------------------------------------------------ */

static Test_Transfer g_t;
static int g_stop_in;                  /* in which callback do we stop? */
static int g_nested;                   /* > 0: inside of a callback */

static void do_forbidden_things(App *app)
{
    if (g_nested > 0)
    {
        bad_call(app, "a callback was called inside of a callback");
        return;
    }

    g_nested++;
    ngcft_iterate(app->ft, app->tox);  /* must do nothing */
    ngcft_kill(app->ft);               /* must do nothing */
    g_nested--;
}

static bool stop_on_read(Tox *tox, const uint8_t *g, const uint8_t *s, const uint8_t *r,
                         const uint8_t *f, uint64_t position, uint8_t *data, size_t length,
                         void *user_data)
{
    App *app = (App *)user_data;
    do_forbidden_things(app);
    bool is_ok = on_read(tox, g, s, r, f, position, data, length, user_data);

    if (g_stop_in == 1 && !stop(app, &g_t))
    {
        bad_call(app, "ngcft_stop() in on_read returned false");
    }

    return is_ok;
}

static bool stop_on_write(Tox *tox, const uint8_t *g, const uint8_t *s, const uint8_t *r,
                          const uint8_t *f, uint64_t position, const uint8_t *data, size_t length,
                          void *user_data)
{
    App *app = (App *)user_data;
    do_forbidden_things(app);
    bool is_ok = on_write(tox, g, s, r, f, position, data, length, user_data);

    if (g_stop_in == 2 && !stop(app, &g_t))
    {
        bad_call(app, "ngcft_stop() in on_write returned false");
    }

    return is_ok;
}

static void stop_on_offer(Tox *tox, const uint8_t *g, const uint8_t *s, const uint8_t *r,
                          const uint8_t *f, uint32_t kind, uint64_t size, const uint8_t *name,
                          size_t name_length, void *user_data)
{
    App *app = (App *)user_data;
    do_forbidden_things(app);
    on_offer(tox, g, s, r, f, kind, size, name, name_length, user_data);

    if (g_stop_in == 3 && !stop(app, &g_t))
    {
        bad_call(app, "ngcft_stop() in on_offer returned false");
    }
}

/* Start the same transfer again from on_ended. */
static void offer_on_ended(Tox *tox, const uint8_t *g, const uint8_t *s, const uint8_t *r,
                           const uint8_t *f, NGCFT_End_Reason reason, void *user_data)
{
    App *app = (App *)user_data;
    do_forbidden_things(app);
    on_ended(tox, g, s, r, f, reason, user_data);

    if (g_stop_in != 0 && app == g_t.from_app)
    {
        g_stop_in = 0;

        if (!offer(&g_t))
        {
            bad_call(app, "ngcft_offer() in on_ended returned false");
        }
    }
}

static bool test_calls_inside_of_callbacks(void)
{
    App *a = app_new();
    App *b = app_new();

    for (int i = 0; i < 2; i++)
    {
        ngcft_set_on_read_cb(g_apps[i]->ft, stop_on_read, g_apps[i]);
        ngcft_set_on_write_cb(g_apps[i]->ft, stop_on_write, g_apps[i]);
        ngcft_set_on_offer_cb(g_apps[i]->ft, stop_on_offer, g_apps[i]);
        ngcft_set_on_ended_cb(g_apps[i]->ft, offer_on_ended, g_apps[i]);
    }

    for (int i = 1; i <= 3; i++)
    {
        g_t = make_transfer(a, b, 0, (uint8_t)i);
        file_fill(from_file(&g_t), 1, 50000);
        g_stop_in = i;
        T_ASSERT_TRUE(offer(&g_t), "offer");
        step(5000);
        T_ASSERT_INT_EQ(from_file(&g_t)->ended, 2, "stopped and complete");
        T_ASSERT_INT_EQ(to_file(&g_t)->ended, 2, "stopped and complete");
        T_ASSERT_TRUE(same_content(&g_t), "content");
        T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    }

    free_apps();
    return true;
}

/* kill in each phase. ASan finds lost memory. After that all calls do nothing. */
static bool test_kill_at_any_time(void)
{
    for (int i = 0; i < 40; i++)
    {
        App *a = app_new();
        App *b = app_new();
        mock_net(20, 50, 50);
        Test_Transfer t = make_transfer(a, b, 0, 1);
        file_fill(from_file(&t), 1, 300000);
        T_ASSERT_TRUE(offer(&t), "offer");
        step((uint64_t)i * 60);
        mock_advance(60);
        mock_deliver();                       /* the inbox is not empty */
        ngcft_kill(a->ft);
        ngcft_kill(a->ft);
        T_ASSERT_FALSE(offer(&t), "offer after kill");
        T_ASSERT_FALSE(stop(a, &t), "stop after kill");
        ngcft_iterate(a->ft, a->tox);
        uint8_t packet[130] = { 0xC6 };
        ngcft_feed(a->tox, 0, 2, packet, 130, a->ft);
        free_apps();
    }

    return true;
}

/* Two NGCFT at the same time do not know each other. */
static bool test_transfers_are_separate(void)
{
    App *a = app_new();
    App *b = app_new();
    NGCFT *other = ngcft_new();
    T_ASSERT_PTR_NOT_NULL(other, "ngcft_new");
    Test_Transfer t = make_transfer(a, b, 0, 1);
    T_ASSERT_TRUE(offer(&t), "offer");
    T_ASSERT_FALSE(ngcft_stop(other, t.group_id, t.sender_key, t.receiver_key, t.file_id), "stop");
    ngcft_kill(other);
    T_ASSERT_TRUE(stop(a, &t), "stop");
    free_apps();
    return true;
}

int main(void)
{
    printf("test_ngcft_api\n");
    TEST_SUITE("parameters");
    RUN_TEST(test_wrong_parameters);
    RUN_TEST(test_filenames);
    TEST_SUITE("limits");
    RUN_TEST(test_limit_of_64_transfers);
    RUN_TEST(test_ended_transfers_are_forgotten);
    RUN_TEST(test_full_inbox);
    RUN_TEST(test_flood);
    TEST_SUITE("callbacks and kill");
    RUN_TEST(test_no_callbacks);
    RUN_TEST(test_calls_inside_of_callbacks);
    RUN_TEST(test_kill_at_any_time);
    RUN_TEST(test_transfers_are_separate);
    SUITE_END();
    return test_summary("test_ngcft_api");
}
