/* 04070_ngcft_peer_silence_timeout.c - a client sleeps for 35 seconds and then
 * goes on, like a phone. Later it never wakes up: the transfer ends after 5
 * minutes. This test takes about 6 minutes. */

#include "ngcft_custom_test.h"

int main(void)
{
    start_clients(2);
    Client *a = &g_clients[0];
    Client *b = &g_clients[1];
    uint32_t group_a = make_group(a);
    uint32_t group_b = invite(a, group_a, b);

    Ids t = make_ids(a, group_a, b, group_b, 1);
    make_file(&t, 1, 20000000, "big.bin");
    CHECK(offer(&t), "offer");
    WAIT_FOR(to_file(&t)->written > 100000, 60, "it is in the middle");
    b->is_stopped = true;
    run_for(35000);
    CHECK(from_file(&t)->ended == 0, "1 waits for 2");
    b->is_stopped = false;
    uint64_t written = to_file(&t)->written;
    WAIT_FOR(to_file(&t)->written > written + 1000000, 30, "it goes on");
    CHECK(to_file(&t)->writes == (int)((to_file(&t)->written + 1335) / 1336),
          "it did not start again at 0");

    b->is_stopped = true;
    run_for(290000);
    CHECK(from_file(&t)->ended == 0, "1 still waits after 290 seconds");
    WAIT_FOR(from_file(&t)->ended > 0, 15, "it has ended");
    CHECK(from_file(&t)->reason == NGCFT_END_REASON_TIMEOUT, "the reason is TIMEOUT");

    stop_clients();
    return 0;
}
