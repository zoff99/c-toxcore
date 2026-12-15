/* 04010_ngcft_request_flow.c - ask a peer for a file. */

#include "ngcft_custom_test.h"

int main(void)
{
    start_clients(2);
    Client *a = &g_clients[0];
    Client *b = &g_clients[1];
    uint32_t group_a = make_group(a);
    uint32_t group_b = invite(a, group_a, b);

    Ids t = make_ids(a, group_a, b, group_b, 1);
    make_file(&t, 1, 200000, "wanted.txt");
    CHECK(request(&t), "2 asks 1 for a file");
    WAIT_FOR(both_ended(&t), 60, "both have ended");
    CHECK(is_complete(&t), "the file is complete and correct");
    CHECK(from_file(&t)->requests == 1, "1 was asked once");

    Ids u = make_ids(a, group_a, b, group_b, 2);
    CHECK(request(&u), "2 asks 1 for a file that 1 does not have");
    WAIT_FOR(to_file(&u)->ended > 0, 30, "it has ended");
    CHECK(to_file(&u)->reason == NGCFT_END_REASON_NO_FILE, "the reason is NO_FILE");

    stop_clients();
    return 0;
}
