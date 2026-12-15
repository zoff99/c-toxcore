/* 04020_ngcft_deny_and_stop.c - refuse a file, and stop it in the middle from
 * each side. */

#include "ngcft_custom_test.h"

int main(void)
{
    start_clients(2);
    Client *a = &g_clients[0];
    Client *b = &g_clients[1];
    uint32_t group_a = make_group(a);
    uint32_t group_b = invite(a, group_a, b);

    b->accept = false;
    Ids t = make_ids(a, group_a, b, group_b, 1);
    make_file(&t, 1, 200000, "refused.txt");
    CHECK(offer(&t), "offer");
    WAIT_FOR(both_ended(&t), 30, "both have ended");
    CHECK(from_file(&t)->reason == NGCFT_END_REASON_NOT_WANTED, "reason for 1");
    CHECK(to_file(&t)->reason == NGCFT_END_REASON_NOT_WANTED, "reason for 2");
    b->accept = true;

    for (int i = 0; i < 2; i++)
    {
        Ids u = make_ids(a, group_a, b, group_b, (uint8_t)(2 + i));
        make_file(&u, 1, 20000000, "big.bin");
        CHECK(offer(&u), "offer");
        WAIT_FOR(to_file(&u)->written > 100000, 60, "it is in the middle");
        CHECK(stop(i == 0 ? a : b, &u), i == 0 ? "the sender stops" : "the receiver stops");
        WAIT_FOR(both_ended(&u), 10, "both have ended");
        CHECK(from_file(&u)->reason == NGCFT_END_REASON_STOPPED, "reason for 1");
        CHECK(to_file(&u)->reason == NGCFT_END_REASON_STOPPED, "reason for 2");
        int writes = to_file(&u)->writes;
        run_for(1000);
        CHECK(to_file(&u)->writes == writes && to_file(&u)->ended == 1, "nothing comes later");
    }

    stop_clients();
    return 0;
}
