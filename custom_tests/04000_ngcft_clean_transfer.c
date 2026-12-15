/* 04000_ngcft_clean_transfer.c - send one file in each direction. */

#include "ngcft_custom_test.h"

int main(void)
{
    start_clients(2);
    Client *a = &g_clients[0];
    Client *b = &g_clients[1];
    uint32_t group_a = make_group(a);
    uint32_t group_b = invite(a, group_a, b);

    Ids t = make_ids(a, group_a, b, group_b, 1);
    make_file(&t, 1, 1000000, "my caf\xC3\xA9 photo.jpg");
    CHECK(offer(&t), "offer from 1 to 2");
    WAIT_FOR(both_ended(&t), 60, "both have ended");
    CHECK(is_complete(&t), "the file is complete and correct");

    Ids u = make_ids(b, group_b, a, group_a, 2);
    make_file(&u, 2, 300000, "back.txt");
    CHECK(offer(&u), "offer from 2 to 1");
    WAIT_FOR(both_ended(&u), 60, "both have ended");
    CHECK(is_complete(&u), "the file is complete and correct");

    stop_clients();
    return 0;
}
