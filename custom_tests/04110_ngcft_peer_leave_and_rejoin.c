/* 04110_ngcft_peer_leave_and_rejoin.c - the receiver disconnects from the group
 * and comes back with the same key: the transfer goes on. Then it leaves and
 * joins again with a new key: this is a new peer, and the transfer does not go
 * on. */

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

    Tox_Err_Group_Disconnect disconnect_error;
    tox_group_disconnect(b->tox, group_b, &disconnect_error);
    CHECK(disconnect_error == TOX_ERR_GROUP_DISCONNECT_OK, "2 disconnects from the group");
    WAIT_FOR(!sees_peer(a, group_a, t.ids[2]), 90, "1 does not see 2 any more");
    CHECK(from_file(&t)->ended == 0 && to_file(&t)->ended == 0, "both wait");
    uint64_t written = to_file(&t)->written;

    Tox_Err_Group_Reconnect reconnect_error;
    tox_group_reconnect(b->tox, group_b, &reconnect_error);
    CHECK(reconnect_error == TOX_ERR_GROUP_RECONNECT_OK, "2 comes back");
    WAIT_FOR(sees_peer(a, group_a, t.ids[2]), 120, "1 sees 2 again, with the same key");
    WAIT_FOR(to_file(&t)->written > written + 1000000, 60, "it goes on");
    CHECK(to_file(&t)->writes == (int)((to_file(&t)->written + 1335) / 1336),
          "it did not start again at 0");

    Tox_Err_Group_Leave leave_error;
    tox_group_leave(b->tox, group_b, NULL, 0, &leave_error);
    WAIT_FOR(to_file(&t)->ended > 0, 5, "2 leaves the group, the transfer has ended");
    group_b = invite(a, group_a, b);
    Ids u = make_ids(a, group_a, b, group_b, 1);
    CHECK(memcmp(u.ids[2], t.ids[2], 32) != 0, "2 has a new key");
    run_for(3000);
    CHECK(to_file(&u)->offers == 0, "nothing comes to the new key");
    make_file(&u, 2, 200000, "new.bin");
    CHECK(offer(&u), "offer to the new key");
    WAIT_FOR(both_ended(&u), 60, "both have ended");
    CHECK(is_complete(&u), "the file is complete and correct");

    stop_clients();
    return 0;
}
