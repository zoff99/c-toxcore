/* 04080_ngcft_kill_during_ft.c - the receiver loses its NGCFT in the middle of a
 * transfer, like an app that was restarted. Then it asks for the file again. */

#include "ngcft_custom_test.h"

int main(void)
{
    start_clients(2);
    Client *a = &g_clients[0];
    Client *b = &g_clients[1];
    uint32_t group_a = make_group(a);
    uint32_t group_b = invite(a, group_a, b);

    Ids t = make_ids(a, group_a, b, group_b, 1);
    make_file(&t, 1, 5000000, "big.bin");
    CHECK(offer(&t), "offer");
    WAIT_FOR(to_file(&t)->written > 100000, 60, "it is in the middle");
    ngcft_kill(b->ft);
    start_ngcft(b);
    CHECK(request(&t), "2 asks for the file again");
    WAIT_FOR(to_file(&t)->ended > 0 && from_file(&t)->ended == 2, 90, "both have ended");
    CHECK(to_file(&t)->reason == NGCFT_END_REASON_COMPLETE, "reason for 2");
    CHECK(from_file(&t)->reason == NGCFT_END_REASON_COMPLETE, "reason for 1");
    CHECK(to_file(&t)->written == 5000000
          && memcmp(from_file(&t)->bytes, to_file(&t)->bytes, 5000000) == 0, "content");

    /* Now both are killed in the middle. */
    Ids u = make_ids(a, group_a, b, group_b, 2);
    make_file(&u, 1, 5000000, "big.bin");
    CHECK(offer(&u), "offer");
    WAIT_FOR(to_file(&u)->written > 100000, 60, "it is in the middle");
    stop_clients();
    return 0;
}
