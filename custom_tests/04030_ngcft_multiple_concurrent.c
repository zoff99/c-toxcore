/* 04030_ngcft_multiple_concurrent.c - 3 clients, everybody sends 5 files to
 * everybody at the same time. */

#include "ngcft_custom_test.h"

#define FILES 5

int main(void)
{
    start_clients(3);
    Client *a = &g_clients[0];
    uint32_t group[3];
    group[0] = make_group(a);
    group[1] = invite(a, group[0], &g_clients[1]);
    group[2] = invite(a, group[0], &g_clients[2]);
    bool is_ready = is_connected(&g_clients[1], group[1], &g_clients[2], group[2]);

    for (int i = 0; i < 6 && !is_ready; i++)
    {
        LOG("2 and 3 do not connect, 3 joins again");
        leave_group(&g_clients[2], group[2]);
        group[2] = invite(a, group[0], &g_clients[2]);
        is_ready = is_connected(&g_clients[1], group[1], &g_clients[2], group[2]);
    }

    CHECK(is_ready, "2 and 3 are connected");

    Ids all[3 * 2 * FILES];
    int count = 0;

    for (int i = 0; i < 3; i++)
    {
        for (int k = 0; k < 3; k++)
        {
            for (int n = 0; n < FILES && i != k; n++)
            {
                /* The same file_ids for everybody, but another content. */
                all[count] = make_ids(&g_clients[i], group[i], &g_clients[k], group[k],
                                      (uint8_t)(n + 1));
                make_file(&all[count], (uint32_t)count, 100000 + (uint64_t)count, "file");
                CHECK(offer(&all[count]), "offer");
                count++;
            }
        }
    }

    for (int i = 0; i < count; i++)
    {
        WAIT_FOR(both_ended(&all[i]), 120, "both have ended");
        CHECK(is_complete(&all[i]), "the file is complete and correct");
    }

    stop_clients();
    return 0;
}
