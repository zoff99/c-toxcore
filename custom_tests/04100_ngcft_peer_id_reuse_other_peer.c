/* 04100_ngcft_peer_id_reuse_other_peer.c - 2 leaves in the middle of a transfer,
 * and 3 joins and gets its place in the group. 3 must not get any byte. */

#include "ngcft_custom_test.h"

static uint32_t get_peer_id(const Client *client, uint32_t group, const uint8_t *key)
{
    Tox_Err_Group_Peer_Query error;
    return tox_group_peer_by_public_key(client->tox, group, key, &error);
}

int main(void)
{
    start_clients(3);
    Client *a = &g_clients[0];
    Client *b = &g_clients[1];
    Client *c = &g_clients[2];
    uint32_t group_a = make_group(a);
    uint32_t group_b = invite(a, group_a, b);

    Ids t = make_ids(a, group_a, b, group_b, 1);
    make_file(&t, 1, 20000000, "for 2 only");
    CHECK(offer(&t), "offer to 2");
    WAIT_FOR(to_file(&t)->written > 100000, 60, "it is in the middle");
    uint32_t old_peer_id = get_peer_id(a, group_a, t.ids[2]);

    Tox_Err_Group_Leave error;
    tox_group_leave(b->tox, group_b, NULL, 0, &error);
    WAIT_FOR(!sees_peer(a, group_a, t.ids[2]), 30, "2 has left");
    uint32_t group_c = invite(a, group_a, c);

    Ids u = make_ids(a, group_a, c, group_c, 1);
    uint32_t new_peer_id = get_peer_id(a, group_a, u.ids[2]);
    LOG("the peer id of 2 was %u, the peer id of 3 is %u", old_peer_id, new_peer_id);
    run_for(5000);
    CHECK(to_file(&u)->offers == 0 && c->file_count == 1, "3 gets nothing from this transfer");

    /* 3 gets its own file with the same file_id. */
    make_file(&u, 2, 300000, "for 3");
    CHECK(offer(&u), "offer to 3");
    WAIT_FOR(both_ended(&u), 60, "both have ended");
    CHECK(is_complete(&u), "the file is complete and correct");
    CHECK(from_file(&t)->ended == 0, "the transfer to 2 still waits");

    stop_clients();
    return 0;
}
