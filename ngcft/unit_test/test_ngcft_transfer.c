/*
 * test_ngcft_transfer.c - normal transfers, and all ways to end one.
 */
#include "test_app.h"

static bool test_all_sizes(void)
{
    static const uint64_t sizes[] =
    {
        0, 1, CHUNK - 1, CHUNK, CHUNK + 1, 2 * CHUNK, 31 * CHUNK, 32 * CHUNK, 32 * CHUNK + 1,
        33 * CHUNK, 64 * CHUNK + 7, 1000000
    };
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 40, 0);

    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
    {
        Test_Transfer t = make_transfer(a, b, 0, (uint8_t)(i + 1));
        file_fill(from_file(&t), (uint32_t)i, sizes[i]);
        T_ASSERT_TRUE(offer(&t), "offer");
        step(15000);
        T_ASSERT_TRUE(is_complete(&t), "complete");
        T_ASSERT_INT_EQ(to_file(&t)->offers, 1, "one on_offer");
    }

    T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    T_ASSERT_INT_EQ(packets_in_a_minute(), 0, "silence at the end");
    free_apps();
    return true;
}

static bool test_bad_network(void)
{
    static const uint32_t losses[4] = { 1, 10, 30, 60 };
    App *a = app_new();
    App *b = app_new();

    for (int i = 0; i < 4; i++)
    {
        mock_net(losses[i], 100, 150);
        Test_Transfer t = make_transfer(a, b, 0, (uint8_t)(i + 1));
        file_fill(from_file(&t), 3, 300000);
        T_ASSERT_TRUE(offer(&t), "offer");
        step(400000);
        T_ASSERT_TRUE(is_complete(&t), "complete");
    }

    T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    free_apps();
    return true;
}

/* 2.5 s for a round trip: longer than the first resend time. */
static bool test_very_slow_network(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 1250, 0);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 200000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(300000);
    T_ASSERT_TRUE(is_complete(&t), "complete");
    free_apps();
    return true;
}

/* The window must become bigger, otherwise it is much too slow. */
static bool test_speed(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 50, 0);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 2000000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(14000);
    T_ASSERT_TRUE(is_complete(&t), "2 MB in 14 seconds with 100 ms round trip time");
    uint32_t chunks = 2000000 / CHUNK + 1;
    T_ASSERT_INT_EQ(mock_sent(0xC3), chunks, "no chunk is sent twice");
    T_ASSERT_TRUE(mock_sent(0xC4) <= chunks, "not more answers than chunks");
    free_apps();
    return true;
}

static bool test_many_at_once(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(5, 40, 20);

    for (int i = 0; i < 20; i++)
    {
        Test_Transfer t = i % 2 == 0 ? make_transfer(a, b, 0, (uint8_t)(i + 1))
                          : make_transfer(b, a, 0, (uint8_t)(i + 1));
        file_fill(from_file(&t), (uint32_t)i, 50000 + (uint64_t)i);
        T_ASSERT_TRUE(offer(&t), "offer");
    }

    step(40000);

    for (int i = 0; i < 20; i++)
    {
        Test_Transfer t = i % 2 == 0 ? make_transfer(a, b, 0, (uint8_t)(i + 1))
                          : make_transfer(b, a, 0, (uint8_t)(i + 1));
        T_ASSERT_TRUE(is_complete(&t), "complete");
    }

    T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    free_apps();
    return true;
}

static bool test_request(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 40, 0);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 100000);
    strcpy(from_file(&t)->filename, "asked.txt");
    T_ASSERT_TRUE(request(&t), "request");
    step(10000);
    T_ASSERT_TRUE(is_complete(&t), "complete");
    T_ASSERT_INT_EQ(from_file(&t)->requests, 1, "one on_request");
    T_ASSERT_INT_EQ(to_file(&t)->offers, 1, "one on_offer");
    T_ASSERT_TRUE(strcmp(to_file(&t)->filename, "asked.txt") == 0, "filename");
    free_apps();
    return true;
}

static bool test_request_without_file(void)
{
    App *a = app_new();
    App *b = app_new();
    Test_Transfer t = make_transfer(a, b, 0, 1);
    T_ASSERT_TRUE(request(&t), "request");
    step(2000);
    T_ASSERT_INT_EQ(to_file(&t)->ended, 1, "ended");
    T_ASSERT_INT_EQ(to_file(&t)->reason, NGCFT_END_REASON_NO_FILE, "reason");
    T_ASSERT_INT_EQ(from_file(&t)->ended, 0, "the other app has no transfer");
    T_ASSERT_INT_EQ(packets_in_a_minute(), 0, "silence at the end");
    T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    free_apps();
    return true;
}

/* The app says yes, and calls ngcft_offer() 20 seconds later. */
static bool test_request_and_offer_later(void)
{
    App *a = app_new();
    App *b = app_new();
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 10000);
    a->answer = ANSWER_LATER;
    T_ASSERT_TRUE(request(&t), "request");
    step(20000);
    T_ASSERT_INT_GT(from_file(&t)->requests, 1, "the request is repeated");
    T_ASSERT_TRUE(offer(&t), "offer");
    step(5000);
    T_ASSERT_TRUE(is_complete(&t), "complete");
    T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    free_apps();
    return true;
}

/* Both apps start at the same time, one with an offer and one with a request. */
static bool test_offer_and_request_cross(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 100, 0);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 10000);
    T_ASSERT_TRUE(offer(&t), "offer");
    T_ASSERT_TRUE(request(&t), "request");
    step(5000);
    T_ASSERT_TRUE(is_complete(&t), "complete");
    T_ASSERT_INT_EQ(from_file(&t)->requests, 0, "no on_request");
    T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    free_apps();
    return true;
}

static bool test_refuse(void)
{
    App *a = app_new();
    App *b = app_new();
    b->answer = ANSWER_NO;
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 10000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(1000);
    T_ASSERT_TRUE(both_ended(&t, NGCFT_END_REASON_NOT_WANTED), "both know it");
    T_ASSERT_INT_EQ(from_file(&t)->reads, 0, "nothing was read");
    T_ASSERT_INT_EQ(packets_in_a_minute(), 0, "silence at the end");
    free_apps();
    return true;
}

static bool test_answer_after_2_minutes(void)
{
    App *a = app_new();
    App *b = app_new();
    b->answer = ANSWER_LATER;
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 10000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(120000);
    T_ASSERT_INT_EQ(to_file(&t)->offers, 1, "the user is asked only once");
    T_ASSERT_TRUE(answer(&t, true), "answer");
    T_ASSERT_FALSE(answer(&t, true), "the second answer does nothing");
    T_ASSERT_FALSE(answer(&t, false), "the second answer does nothing");
    step(5000);
    T_ASSERT_TRUE(is_complete(&t), "complete");
    free_apps();
    return true;
}

/* Stop in each phase, by each side. Both apps must be told once. */
static bool test_stop_at_any_time(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 100, 0);

    for (int i = 0; i < 60; i++)
    {
        bool sender_stops = i % 2 == 0;
        Test_Transfer t = make_transfer(a, b, 0, (uint8_t)(i + 1));
        file_fill(from_file(&t), 3, 1000000);
        T_ASSERT_TRUE(offer(&t), "offer");
        step((uint64_t)(i / 2) * 40);
        bool is_stopped = stop(sender_stops ? a : b, &t);

        if (!is_stopped)
        {
            T_ASSERT_TRUE(!sender_stops && to_file(&t)->offers == 0, "it did not arrive yet");
            T_ASSERT_TRUE(stop(a, &t), "stop");
        }

        T_ASSERT_FALSE(stop(sender_stops ? a : b, &t), "the second stop does nothing");
        step(1000);
        T_ASSERT_INT_EQ(from_file(&t)->ended, 1, "the sender knows it");
        T_ASSERT_INT_EQ(from_file(&t)->reason, NGCFT_END_REASON_STOPPED, "reason");

        if (to_file(&t)->offers > 0)
        {
            T_ASSERT_INT_EQ(to_file(&t)->ended, 1, "the receiver knows it");
            T_ASSERT_INT_EQ(to_file(&t)->reason, NGCFT_END_REASON_STOPPED, "reason");
        }
    }

    T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    T_ASSERT_INT_EQ(packets_in_a_minute(), 0, "silence at the end");
    free_apps();
    return true;
}

static bool test_both_stop_at_once(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 100, 0);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 1000000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(1000);
    T_ASSERT_TRUE(stop(a, &t) && stop(b, &t), "stop");
    step(1000);
    T_ASSERT_TRUE(both_ended(&t, NGCFT_END_REASON_STOPPED), "ended");
    T_ASSERT_INT_EQ(packets_in_a_minute(), 0, "silence at the end");
    free_apps();
    return true;
}

static bool test_read_and_write_errors(void)
{
    App *a = app_new();
    App *b = app_new();
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 1000000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(200);
    from_file(&t)->can_read = false;
    step(1000);
    T_ASSERT_TRUE(both_ended(&t, NGCFT_END_REASON_NO_FILE), "can not read");

    t = make_transfer(a, b, 0, 2);
    file_fill(from_file(&t), 3, 1000000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(200);
    to_file(&t)->can_write = false;
    step(1000);
    T_ASSERT_TRUE(both_ended(&t, NGCFT_END_REASON_STOPPED), "can not write");
    T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    free_apps();
    return true;
}

/* The same 4 IDs again, right after the end and 2 minutes later. */
static bool test_same_ids_again(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 40, 0);
    Test_Transfer t = make_transfer(a, b, 0, 1);

    for (int i = 1; i <= 4; i++)
    {
        file_fill(from_file(&t), (uint32_t)i, 20000);
        b->answer = i == 2 ? ANSWER_NO : ANSWER_YES;
        T_ASSERT_TRUE(offer(&t), "offer");
        T_ASSERT_FALSE(offer(&t), "it is running");
        step(i == 3 ? 120000 : 4000);
        T_ASSERT_INT_EQ(from_file(&t)->ended, i, "the sender knows it");
        T_ASSERT_INT_EQ(to_file(&t)->ended, i, "the receiver knows it");
        T_ASSERT_TRUE(i == 2 || same_content(&t), "content");
    }

    T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    free_apps();
    return true;
}

/* Tox can not send anything for a while. */
static bool test_send_errors(void)
{
    App *a = app_new();
    App *b = app_new();
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 200000);
    mock_fail_sends(true);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(2000);
    mock_fail_sends(false);
    step(100);
    T_ASSERT_INT_EQ(to_file(&t)->offers, 1, "INIT is sent at once");
    mock_fail_sends(true);
    step(3000);
    mock_fail_sends(false);
    step(10000);
    T_ASSERT_TRUE(is_complete(&t), "complete");
    free_apps();
    return true;
}

/* The answer of the app can not be sent at once. It must not wait 30 seconds. */
static bool test_init_ack_can_not_be_sent(void)
{
    App *a = app_new();
    App *b = app_new();
    b->answer = ANSWER_LATER;
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 5000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(1000);
    mock_fail_sends(true);
    T_ASSERT_TRUE(answer(&t, true), "answer");
    step(1000);
    mock_fail_sends(false);
    step(1000);
    T_ASSERT_TRUE(is_complete(&t), "complete");
    free_apps();
    return true;
}

static bool test_observers(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_set_role(b->tox, 0, TOX_GROUP_ROLE_OBSERVER);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    T_ASSERT_TRUE(offer(&t), "offer to an observer");
    step(1000);
    T_ASSERT_INT_EQ(from_file(&t)->ended, 1, "ended");
    T_ASSERT_INT_EQ(from_file(&t)->reason, NGCFT_END_REASON_OBSERVER, "reason");

    t = make_transfer(b, a, 0, 2);
    T_ASSERT_TRUE(offer(&t), "offer from an observer");
    step(1000);
    T_ASSERT_INT_EQ(from_file(&t)->ended, 1, "ended");
    T_ASSERT_INT_EQ(from_file(&t)->reason, NGCFT_END_REASON_OBSERVER, "reason");

    /* It becomes an observer in the middle, and a normal user again later. */
    mock_set_role(b->tox, 0, TOX_GROUP_ROLE_USER);
    t = make_transfer(a, b, 0, 3);
    file_fill(from_file(&t), 3, 1000000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(500);
    mock_set_role(b->tox, 0, TOX_GROUP_ROLE_OBSERVER);
    step(1000);
    T_ASSERT_TRUE(both_ended(&t, NGCFT_END_REASON_OBSERVER), "ended");
    mock_set_role(b->tox, 0, TOX_GROUP_ROLE_USER);
    step(60000);
    T_ASSERT_TRUE(both_ended(&t, NGCFT_END_REASON_OBSERVER), "told only once");
    T_ASSERT_INT_EQ(packets_in_a_minute(), 0, "silence at the end");
    free_apps();
    return true;
}

int main(void)
{
    printf("test_ngcft_transfer\n");
    TEST_SUITE("send a file");
    RUN_TEST(test_all_sizes);
    RUN_TEST(test_bad_network);
    RUN_TEST(test_very_slow_network);
    RUN_TEST(test_speed);
    RUN_TEST(test_many_at_once);
    RUN_TEST(test_same_ids_again);
    RUN_TEST(test_send_errors);
    RUN_TEST(test_init_ack_can_not_be_sent);
    TEST_SUITE("ask for a file");
    RUN_TEST(test_request);
    RUN_TEST(test_request_without_file);
    RUN_TEST(test_request_and_offer_later);
    RUN_TEST(test_offer_and_request_cross);
    TEST_SUITE("end a transfer");
    RUN_TEST(test_refuse);
    RUN_TEST(test_answer_after_2_minutes);
    RUN_TEST(test_stop_at_any_time);
    RUN_TEST(test_both_stop_at_once);
    RUN_TEST(test_read_and_write_errors);
    RUN_TEST(test_observers);
    SUITE_END();
    return test_summary("test_ngcft_transfer");
}
