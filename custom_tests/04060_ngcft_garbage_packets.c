/* 04060_ngcft_garbage_packets.c - a peer sends thousands of broken packets while
 * a transfer is running. */

#include "ngcft_custom_test.h"

int main(void)
{
    start_clients(2);
    Client *a = &g_clients[0];
    Client *b = &g_clients[1];
    uint32_t group_a = make_group(a);
    uint32_t group_b = invite(a, group_a, b);
    srand(7);

    Ids t = make_ids(a, group_a, b, group_b, 1);
    make_file(&t, 1, 20000000, "good.bin");
    CHECK(offer(&t), "offer");
    WAIT_FOR(to_file(&t)->written > 100000, 60, "it is in the middle");

    for (int i = 0; i < 20000; i++)
    {
        uint8_t packet[1372];
        Tox_Err_Group_Peer_Query peer_error;
        Tox_Err_Group_Send_Custom_Private_Packet error;

        for (size_t k = 0; k < sizeof(packet); k++)
        {
            packet[k] = (uint8_t)rand();
        }

        packet[0] = (uint8_t)(0xC0 + rand() % 8);

        if (rand() % 2 == 0)
        {
            /* The right group and keys, but an unknown file_id. */
            memcpy(packet + 1, t.ids, 96);
        }

        uint32_t peer_id = tox_group_peer_by_public_key(a->tox, group_a, t.ids[2], &peer_error);
        tox_group_send_custom_private_packet(a->tox, group_a, peer_id, false, packet,
                                             (size_t)(1 + rand() % (int)sizeof(packet)), &error);

        if (i % 20 == 0)
        {
            run_once();
        }
    }

    WAIT_FOR(both_ended(&t), 120, "both have ended");
    CHECK(is_complete(&t), "the file is complete and correct");

    stop_clients();
    return 0;
}
