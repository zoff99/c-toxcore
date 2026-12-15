/* 04090_ngcft_size_extremes.c - empty files, 1 byte, and sizes around the size
 * of a chunk. */

#include "ngcft_custom_test.h"

int main(void)
{
    static const uint64_t sizes[10] =
    {
        0, 1, NGCFT_CHUNK_SIZE - 1, NGCFT_CHUNK_SIZE, NGCFT_CHUNK_SIZE + 1,
        32 * NGCFT_CHUNK_SIZE, 32 * NGCFT_CHUNK_SIZE + 1, 33 * NGCFT_CHUNK_SIZE, 100000, 10000000
    };
    char filename[256];
    start_clients(2);
    Client *a = &g_clients[0];
    Client *b = &g_clients[1];
    uint32_t group_a = make_group(a);
    uint32_t group_b = invite(a, group_a, b);

    for (int i = 0; i < 10; i++)
    {
        Ids t = make_ids(a, group_a, b, group_b, (uint8_t)(i + 1));
        memset(filename, 'x', sizeof(filename));
        filename[i == 9 ? 255 : i] = 0;      /* also no name and the longest name */
        make_file(&t, (uint32_t)i, sizes[i], filename);
        CHECK(offer(&t), "offer");
        WAIT_FOR(both_ended(&t), 180, "both have ended");
        CHECK(is_complete(&t), "the file is complete and correct");
    }

    stop_clients();
    return 0;
}
