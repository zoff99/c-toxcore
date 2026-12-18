/* 04050_ngcft_group_number_reuse.c - both leave the group, and make a new group
 * that gets the same group numbers. The old transfer must not go on there. */

#include "ngcft_custom_test.h"

int main(void)
{
    start_clients(2);
    Client *a = &g_clients[0];
    Client *b = &g_clients[1];
    uint32_t group_a = make_group(a);
    uint32_t group_b = invite(a, group_a, b);

    Ids old = make_ids(a, group_a, b, group_b, 1);
    make_file(&old, 1, 20000000, "old.bin");
    CHECK(offer(&old), "offer");
    WAIT_FOR(to_file(&old)->written > 100000, 60, "it is in the middle");

    /* Leave and join without ngcft_iterate(), so ngcft does not see the gap. Tox
     * needs some rounds until the number is free. */
    Tox_Err_Group_Leave error;
    tox_group_leave(a->tox, group_a, NULL, 0, &error);
    tox_group_leave(b->tox, group_b, NULL, 0, &error);

    for (int i = 0; i < 50; i++)
    {
        tox_iterate(a->tox, a);
        tox_iterate(b->tox, b);
        usleep(10000);
    }

    uint32_t new_group_a = make_group(a);
    CHECK(new_group_a == group_a, "the new group has the same number");
    int writes = to_file(&old)->writes;
    uint32_t new_group_b = invite(a, new_group_a, b);
    CHECK(new_group_b == group_b, "also for 2");
    CHECK(from_file(&old)->ended == 1 && to_file(&old)->ended == 1, "the old transfer has ended");
    CHECK(from_file(&old)->reason == NGCFT_END_REASON_NOT_IN_GROUP, "reason for 1");
    CHECK(to_file(&old)->reason == NGCFT_END_REASON_NOT_IN_GROUP, "reason for 2");

    /* The same file_id in the new group is a new transfer. */
    Ids t = make_ids(a, new_group_a, b, new_group_b, 1);
    make_file(&t, 2, 200000, "new.bin");
    CHECK(offer(&t), "offer in the new group");
    WAIT_FOR(both_ended(&t), 60, "both have ended");
    CHECK(is_complete(&t), "the file is complete and correct");
    CHECK(to_file(&old)->writes == writes, "nothing was written into the old file");

    stop_clients();
    return 0;
}
