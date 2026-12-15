/*
 * test_ngcft_resume.c - phones that sleep, lost networks, restarted apps and
 * peers that never come back.
 */
#include "test_app.h"

/* A network problem of this length, in the middle of a transfer. */
static bool offline_for(uint64_t ms, bool sender_is_away, bool is_frozen)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(5, 50, 20);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 1000000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(2000);
    uint64_t written = to_file(&t)->written;
    T_ASSERT_TRUE(written > 0 && written < 1000000, "it is in the middle");

    Tox *away = sender_is_away ? a->tox : b->tox;

    if (is_frozen)
    {
        mock_set_frozen(away, true);
    }
    else
    {
        mock_set_online(away, false);
    }

    step(ms);
    mock_set_frozen(away, false);
    mock_set_online(away, true);
    step(40000);
    T_ASSERT_TRUE(is_complete(&t), "complete");
    uint64_t all_chunks = 1000000 / CHUNK + 1;
    T_ASSERT_TRUE((uint64_t)to_file(&t)->writes == all_chunks, "it did not start again at 0");
    T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    free_apps();
    return true;
}

static bool test_resume_after_an_interruption(void)
{
    static const uint64_t times[7] = { 1000, 8000, 29000, 40000, 57000, 70000, 280000 };

    for (int i = 0; i < 7; i++)
    {
        for (int k = 0; k < 4; k++)
        {
            if (!offline_for(times[i], k % 2 == 0, k >= 2))
            {
                printf("%d ms, case %d\n", (int)times[i], k);
                return false;
            }
        }
    }

    return true;
}

/* The peer is not there when the offer is made, and comes 4 minutes later. */
static bool test_offer_to_a_peer_that_is_away(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_set_online(b->tox, false);
    step(70000);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 10000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(240000);
    T_ASSERT_INT_EQ(mock_sent(0xC1), 0, "nothing is sent to nobody");
    mock_set_online(b->tox, true);
    step(2000);
    T_ASSERT_TRUE(is_complete(&t), "complete");
    free_apps();
    return true;
}

/* Packets are lost while the peer looks connected. When it comes back, the next
 * packet is sent at once, and not after 30 seconds. */
static bool test_repeat_at_once_when_the_peer_is_back(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_set_online(b->tox, false);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(60000);
    T_ASSERT_INT_EQ(mock_sent(0xC1), 4, "after 0, 5, 15 and 35 seconds");
    mock_set_online(b->tox, true);
    step(100);
    T_ASSERT_INT_EQ(mock_sent(0xC1), 5, "sent at once");
    T_ASSERT_INT_EQ(to_file(&t)->ended, 1, "an empty file is complete at once");
    free_apps();

    /* The same if we have slept. */
    a = app_new();
    b = app_new();
    mock_set_callback(b->tox, NULL, NULL);
    t = make_transfer(a, b, 0, 1);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(36000);
    uint32_t sent = mock_sent(0xC1);
    mock_set_frozen(a->tox, true);
    step(20000);
    T_ASSERT_INT_EQ(mock_sent(0xC1), sent, "nothing while we sleep");
    mock_set_frozen(a->tox, false);
    step(100);
    T_ASSERT_INT_EQ(mock_sent(0xC1), sent + 1, "sent at once");
    free_apps();
    return true;
}

/* The app of the sender was restarted while the user was asked. The receiver is
 * told at once. */
static bool test_answer_to_a_restarted_sender(void)
{
    App *a = app_new();
    App *b = app_new();
    b->answer = ANSWER_LATER;
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 5000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(1000);
    app_restart(a);
    T_ASSERT_TRUE(answer(&t, true), "answer");
    step(1000);
    T_ASSERT_INT_EQ(to_file(&t)->ended, 1, "ended");
    T_ASSERT_INT_EQ(to_file(&t)->reason, NGCFT_END_REASON_UNKNOWN_TRANSFER, "reason");
    free_apps();
    return true;
}

/* The peer never comes back. Each side must end after 5 minutes. */
static bool test_peer_never_comes_back(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 50, 0);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 1000000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(1000);
    mock_set_online(b->tox, false);
    step(295000);
    T_ASSERT_INT_EQ(from_file(&t)->ended + to_file(&t)->ended, 0, "not yet");
    step(10000);
    T_ASSERT_TRUE(both_ended(&t, NGCFT_END_REASON_TIMEOUT), "both have ended");

    /* It comes back before everything is forgotten. Nothing happens twice. */
    mock_set_online(b->tox, true);
    step(60000);
    T_ASSERT_TRUE(both_ended(&t, NGCFT_END_REASON_TIMEOUT), "only once");
    T_ASSERT_INT_EQ(packets_in_a_minute(), 0, "silence at the end");
    free_apps();
    return true;
}

static bool test_time_limit_of_all_states(void)
{
    App *a = app_new();
    App *b = app_new();
    b->answer = ANSWER_LATER;
    Test_Transfer t = make_transfer(a, b, 0, 1);      /* OFFERED and DECIDING */
    T_ASSERT_TRUE(offer(&t), "offer");
    Test_Transfer u = make_transfer(b, a, 0, 2);      /* REQUESTED */
    from_file(&u)->can_read = true;
    T_ASSERT_TRUE(request(&u), "request");
    step(301000);
    T_ASSERT_TRUE(both_ended(&t, NGCFT_END_REASON_TIMEOUT), "offer");
    T_ASSERT_INT_EQ(to_file(&u)->ended, 1, "request");
    T_ASSERT_INT_EQ(to_file(&u)->reason, NGCFT_END_REASON_TIMEOUT, "request");
    T_ASSERT_INT_EQ(from_file(&u)->ended, 0, "was never offered");
    T_ASSERT_INT_EQ(packets_in_a_minute(), 0, "silence at the end");
    free_apps();
    return true;
}

/* A slow transfer can take longer than 5 minutes, if there is progress. */
static bool test_long_transfer_has_no_time_limit(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(50, 600, 400);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 600000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(360000);
    T_ASSERT_INT_EQ(from_file(&t)->ended, 0, "still running after 6 minutes");
    step(1500000);
    T_ASSERT_TRUE(is_complete(&t), "complete");
    free_apps();
    return true;
}

/* The app of the receiver was restarted. The user is not asked again. */
static bool test_receiver_restarts(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 50, 0);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 1000000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(1000);
    app_restart(b);
    step(40000);
    T_ASSERT_INT_EQ(from_file(&t)->ended, 1, "ended");
    T_ASSERT_INT_EQ(from_file(&t)->reason, NGCFT_END_REASON_UNKNOWN_TRANSFER, "reason");
    T_ASSERT_INT_EQ(to_file(&t)->offers, 1, "no second question");

    /* The sender can offer it again at once. */
    T_ASSERT_TRUE(offer(&t), "offer");
    step(10000);
    T_ASSERT_INT_EQ(from_file(&t)->reason, NGCFT_END_REASON_COMPLETE, "complete");
    T_ASSERT_TRUE(same_content(&t), "content");
    free_apps();
    return true;
}

static bool test_receiver_restarts_and_requests(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 50, 0);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 500000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(1000);
    app_restart(b);
    T_ASSERT_TRUE(request(&t), "request");
    step(10000);
    T_ASSERT_INT_EQ(from_file(&t)->ended, 2, "the old one and the new one");
    T_ASSERT_INT_EQ(to_file(&t)->ended, 1, "the new one");
    T_ASSERT_TRUE(same_content(&t), "content");
    T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    free_apps();
    return true;
}

/* The app of the sender was restarted and offers the file again. The content is
 * not the same any more: the two contents must not be mixed. */
static bool test_sender_restarts_with_other_content(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 50, 0);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 1000000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(2000);
    T_ASSERT_INT_GT(to_file(&t)->written, 0, "it is in the middle");
    app_restart(a);
    file_fill(from_file(&t), 4, 1000000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(20000);
    T_ASSERT_TRUE(is_complete(&t), "complete");
    T_ASSERT_INT_EQ(to_file(&t)->offers, 1, "no second question");
    T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    free_apps();
    return true;
}

static bool test_sender_restarts_with_other_size_or_name(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 50, 0);

    for (int i = 0; i < 2; i++)
    {
        Test_Transfer t = make_transfer(a, b, 0, (uint8_t)(i + 1));
        file_fill(from_file(&t), 3, 1000000);
        T_ASSERT_TRUE(offer(&t), "offer");
        step(1000);
        app_restart(a);

        if (i == 0)
        {
            file_fill(from_file(&t), 3, 1000001);
        }
        else
        {
            strcpy(from_file(&t)->filename, "other name");
        }

        T_ASSERT_TRUE(offer(&t), "offer");
        step(3000);
        T_ASSERT_TRUE(both_ended(&t, NGCFT_END_REASON_FILE_CHANGED), "ended");
    }

    free_apps();
    return true;
}

/* The sender was restarted and does not offer it again. The receiver must end. */
static bool test_sender_restarts_and_forgets(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 50, 0);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 1000000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(1000);
    app_restart(a);
    step(40000);
    T_ASSERT_INT_EQ(to_file(&t)->ended, 1, "ended");
    T_ASSERT_INT_EQ(to_file(&t)->reason, NGCFT_END_REASON_UNKNOWN_TRANSFER, "reason");
    free_apps();
    return true;
}

/* A stop while the peer sleeps must still arrive, up to 6 minutes later. */
static bool test_stop_while_the_peer_sleeps(void)
{
    static const uint64_t times[3] = { 10000, 100000, 290000 };

    for (int i = 0; i < 3; i++)
    {
        App *a = app_new();
        App *b = app_new();
        mock_net(0, 50, 0);
        Test_Transfer t = make_transfer(a, b, 0, 1);
        file_fill(from_file(&t), 3, 1000000);
        T_ASSERT_TRUE(offer(&t), "offer");
        step(1000);
        mock_set_frozen(b->tox, true);
        step(1000);
        T_ASSERT_TRUE(stop(a, &t), "stop");
        step(times[i]);
        mock_set_frozen(b->tox, false);
        step(2000);
        T_ASSERT_TRUE(both_ended(&t, NGCFT_END_REASON_STOPPED), "ended");
        step(40000);
        T_ASSERT_INT_EQ(packets_in_a_minute(), 0, "silence at the end");
        free_apps();
    }

    return true;
}

static bool test_leave_the_group(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 50, 0);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 1000000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(1000);
    mock_leave(b->tox, 0);
    step(100);
    T_ASSERT_INT_EQ(to_file(&t)->ended, 1, "ended at once for the one who left");
    T_ASSERT_INT_EQ(to_file(&t)->reason, NGCFT_END_REASON_NOT_IN_GROUP, "reason");

    /* It joins again with a new key. This is a new peer. */
    mock_join(b->tox, 0);
    step(305000);
    T_ASSERT_INT_EQ(from_file(&t)->ended, 1, "ended");
    T_ASSERT_INT_EQ(from_file(&t)->reason, NGCFT_END_REASON_TIMEOUT, "reason");

    Test_Transfer u = make_transfer(a, b, 0, 1);
    file_fill(from_file(&u), 4, 10000);
    T_ASSERT_TRUE(offer(&u), "offer");
    step(3000);
    T_ASSERT_TRUE(is_complete(&u), "complete");
    T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    free_apps();
    return true;
}

/* Join again with the same key before the limit: it goes on. Like
 * tox_group_disconnect() and tox_group_reconnect(). */
static bool test_away_from_the_group_with_the_same_key(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_net(0, 50, 0);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 3, 1000000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(2000);
    mock_leave(b->tox, 0);
    /* No ngcft_iterate() for b, so it does not notice that the group is gone. */
    mock_set_frozen(b->tox, true);
    step(200000);
    uint8_t key[32];
    mock_key(b->tox, 0, key);
    T_ASSERT_MEM_EQ(key, t.receiver_key, 32, "the same key");
    mock_rejoin(b->tox, 0);
    mock_set_peer_id(a->tox, 0, b->tox, 33);
    mock_set_frozen(b->tox, false);
    step(20000);
    T_ASSERT_TRUE(is_complete(&t), "complete");
    T_ASSERT_INT_EQ(to_file(&t)->writes, 1000000 / CHUNK + 1, "it did not start again at 0");
    free_apps();
    return true;
}

int main(void)
{
    printf("test_ngcft_resume\n");
    TEST_SUITE("go on after an interruption");
    RUN_TEST(test_resume_after_an_interruption);
    RUN_TEST(test_offer_to_a_peer_that_is_away);
    RUN_TEST(test_repeat_at_once_when_the_peer_is_back);
    RUN_TEST(test_away_from_the_group_with_the_same_key);
    TEST_SUITE("always end");
    RUN_TEST(test_peer_never_comes_back);
    RUN_TEST(test_time_limit_of_all_states);
    RUN_TEST(test_long_transfer_has_no_time_limit);
    RUN_TEST(test_stop_while_the_peer_sleeps);
    RUN_TEST(test_leave_the_group);
    TEST_SUITE("restarted apps");
    RUN_TEST(test_receiver_restarts);
    RUN_TEST(test_receiver_restarts_and_requests);
    RUN_TEST(test_sender_restarts_with_other_content);
    RUN_TEST(test_sender_restarts_with_other_size_or_name);
    RUN_TEST(test_sender_restarts_and_forgets);
    RUN_TEST(test_answer_to_a_restarted_sender);
    SUITE_END();
    return test_summary("test_ngcft_resume");
}
