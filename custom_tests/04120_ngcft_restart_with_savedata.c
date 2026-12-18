/* 04120_ngcft_restart_with_savedata.c - the app of the receiver is closed and
 * started again with its savedata. It has the same key in the group, but ngcft
 * has forgotten the transfer. */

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

    size_t length = tox_get_savedata_size(b->tox);
    uint8_t *savedata = (uint8_t *)malloc(length);
    CHECK(savedata != NULL, "memory");
    tox_get_savedata(b->tox, savedata);
    ngcft_kill(b->ft);
    tox_kill(b->tox);
    start_tox(b, savedata, length);
    start_ngcft(b);
    free(savedata);
    LOG("2 was restarted");

    uint8_t key[32];
    get_own_key(b, group_b, key);
    CHECK(memcmp(key, t.ids[2], 32) == 0, "2 has the same key");
    WAIT_FOR(from_file(&t)->ended > 0, 200, "it has ended for 1");
    CHECK(from_file(&t)->reason == NGCFT_END_REASON_UNKNOWN_TRANSFER,
          "the reason is UNKNOWN_TRANSFER");
    CHECK(to_file(&t)->offers == 1, "the user was not asked again");

    CHECK(offer(&t), "1 offers it again");
    WAIT_FOR(to_file(&t)->ended > 0 && from_file(&t)->ended == 2, 90, "both have ended");
    CHECK(from_file(&t)->reason == NGCFT_END_REASON_COMPLETE, "it is complete");
    CHECK(memcmp(from_file(&t)->bytes, to_file(&t)->bytes, 5000000) == 0, "content");

    stop_clients();
    return 0;
}
