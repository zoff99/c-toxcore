/* 04040_ngcft_group_delete_during_ft.c - the receiver leaves the group in the
 * middle of a transfer. */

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

    Tox_Err_Group_Leave error;
    tox_group_leave(b->tox, group_b, (const uint8_t *)"bye", 3, &error);
    CHECK(error == TOX_ERR_GROUP_LEAVE_OK, "2 leaves the group");
    WAIT_FOR(to_file(&t)->ended > 0, 5, "it has ended for 2");
    CHECK(to_file(&t)->reason == NGCFT_END_REASON_NOT_IN_GROUP, "the reason is NOT_IN_GROUP");

    int writes = to_file(&t)->writes;
    run_for(3000);
    CHECK(to_file(&t)->writes == writes, "nothing is written any more");
    CHECK(from_file(&t)->ended == 0, "1 still waits, for up to 5 minutes");
    CHECK(stop(a, &t), "1 does not want to wait");
    WAIT_FOR(from_file(&t)->ended > 0, 5, "it has ended for 1");

    stop_clients();
    return 0;
}
