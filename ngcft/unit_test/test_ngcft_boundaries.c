/*
 * test_ngcft_boundaries.c - size and argument boundaries: zero / one /
 * chunk-aligned / huge files, file-id length limits, option clamping and
 * the receiver's allocation cap.
 */
#include "test_framework.h"
#include "ngcft.h"

#include <unistd.h>
#include <pthread.h>

/* Mock controls (defined in tox_mocks.c). */
Tox *mock_tox_new(void *user_data);
void mock_tox_kill(Tox *tox);
void mock_pair(Tox *a, Tox *b);
void mock_set_delivery(Tox *tox, void (*cb)(Tox *, uint32_t, uint32_t,
                       const uint8_t *, size_t, void *), void *user_data);
void mock_reset(void);
int  mock_pump(void);
void mock_set_connection(Tox_Connection conn);
void mock_net_blackhole(bool on);
void mock_net_loss(int pct);
void mock_net_reorder(int pct);
void mock_net_dup(int pct);
void mock_set_identity_epoch(uint8_t epoch);
void mock_set_group_present(bool present);
void mock_set_peer_present(bool present);

#define CHUNK 496u

static uint8_t pattern_byte(uint64_t offset, uint32_t seed)
{
    return (uint8_t)((offset * 7u + seed * 13u + 11u) & 0xffu);
}

typedef struct U
{
    Tox *tox;
    NGCFT *ft;
    bool accept;
    int recv_init_count;
    int request_count;
    int ended_count;
    int packet_count;
    NGCFT_End_Reason last_reason;
    uint8_t last_tf;
    uint64_t recv_bytes;
    uint64_t pulled;
    bool recv_ok;
    uint32_t seed;
    uint8_t file_id_seen[64];
    size_t file_id_size;
    uint32_t request_kind;
    uint8_t packet_id_seen;
} U;

static void deliver(Tox *tox, uint32_t g, uint32_t p,
                    const uint8_t *data, size_t len, void *ud)
{
    ngcft_feed(tox, g, p, data, len, (NGCFT *)ud);
}

static void on_request(Tox *tox, uint32_t g, uint32_t p, uint32_t kind,
                       const uint8_t *file_id, size_t file_id_size, void *ud)
{
    U *u = (U *)ud;
    u->request_count++;
    u->request_kind = kind;
    (void)tox; (void)g; (void)p; (void)file_id; (void)file_id_size;
}

static bool on_init(Tox *tox, uint32_t g, uint32_t p, uint32_t kind,
                    const uint8_t *file_id, size_t file_id_size,
                    uint8_t tf, uint64_t size, void *ud)
{
    U *u = (U *)ud;
    u->recv_init_count++;
    u->last_tf = tf;
    u->recv_bytes = 0;
    u->recv_ok = true;
    u->file_id_size = file_id_size <= 64 ? file_id_size : 64;
    memcpy(u->file_id_seen, file_id, u->file_id_size);
    u->seed = file_id_size > 0 ? file_id[0] : 0;
    (void)tox; (void)g; (void)p; (void)kind; (void)size;
    return u->accept;
}

static void on_send_data(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                         uint64_t offset, uint8_t *out, size_t n, void *ud)
{
    U *u = (U *)ud;

    for (size_t i = 0; i < n; i++)
    {
        out[i] = pattern_byte(offset + i, u->seed);
    }

    u->pulled += n;
    (void)tox; (void)g; (void)p; (void)tf;
}

static void on_recv_data(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                         uint64_t offset, const uint8_t *data, size_t n, void *ud)
{
    U *u = (U *)ud;

    for (size_t i = 0; i < n; i++)
    {
        if (data[i] != pattern_byte(offset + i, u->seed))
        {
            u->recv_ok = false;
        }
    }

    u->recv_bytes += n;
    (void)tox; (void)g; (void)p; (void)tf;
}

static void on_ended(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                     NGCFT_End_Reason reason, void *ud)
{
    U *u = (U *)ud;
    u->ended_count++;
    u->last_reason = reason;
    u->last_tf = tf;
    (void)tox; (void)g; (void)p;
}

__attribute__((unused)) static void on_packet(Tox *tox, uint32_t g, uint32_t p, uint8_t id,
                      const uint8_t *payload, size_t n, void *ud)
{
    U *u = (U *)ud;
    u->packet_count++;
    u->packet_id_seen = id;
    (void)tox; (void)g; (void)p; (void)payload; (void)n;
}

static void setup(U *a, U *b, const NGCFT_Options *opts)
{
    memset(a, 0, sizeof(*a));
    memset(b, 0, sizeof(*b));
    a->accept = true;
    b->accept = true;
    a->recv_ok = true;
    b->recv_ok = true;

    a->tox = mock_tox_new(a);
    b->tox = mock_tox_new(b);
    mock_pair(a->tox, b->tox);

    a->ft = ngcft_new(opts);
    b->ft = ngcft_new(opts);

    ngcft_set_recv_request_cb(a->ft, on_request, a);
    ngcft_set_recv_init_cb(a->ft, on_init, a);
    ngcft_set_send_data_cb(a->ft, on_send_data, a);
    ngcft_set_recv_data_cb(a->ft, on_recv_data, a);
    ngcft_set_ended_cb(a->ft, on_ended, a);

    ngcft_set_recv_request_cb(b->ft, on_request, b);
    ngcft_set_recv_init_cb(b->ft, on_init, b);
    ngcft_set_send_data_cb(b->ft, on_send_data, b);
    ngcft_set_recv_data_cb(b->ft, on_recv_data, b);
    ngcft_set_ended_cb(b->ft, on_ended, b);

    mock_set_delivery(a->tox, deliver, a->ft);
    mock_set_delivery(b->tox, deliver, b->ft);
}

static void teardown(U *a, U *b)
{
    ngcft_kill(a->ft);
    ngcft_kill(b->ft);
    mock_reset();
    mock_tox_kill(a->tox);
    mock_tox_kill(b->tox);
}

typedef bool (*Pred)(U *, U *);

static bool pump_until(U *a, U *b, Pred pred, int max_ms)
{
    for (int elapsed = 0; elapsed < max_ms; elapsed++)
    {
        ngcft_iterate(a->ft, a->tox);
        ngcft_iterate(b->ft, b->tox);
        mock_pump();

        if (pred(a, b))
        {
            return true;
        }

        usleep(1000);
    }

    return pred(a, b);
}

__attribute__((unused)) static void pump_n(U *a, U *b, int n)
{
    for (int i = 0; i < n; i++)
    {
        ngcft_iterate(a->ft, a->tox);
        ngcft_iterate(b->ft, b->tox);
        mock_pump();
    }
}

static bool both_ended(U *a, U *b)
{
    return a->ended_count >= 1 && b->ended_count >= 1;
}

__attribute__((unused)) static bool recv_flowing(U *a, U *b)
{
    (void)a;
    return b->recv_bytes > 4096;
}


static bool run_size(uint64_t size, uint32_t seed)
{
    NGCFT_Options opts = { 1.0f, 6.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = seed;

    uint8_t id[32] = { (uint8_t)seed, 1, 2, 3 };
    uint8_t tf = 0;

    if (!ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), size, &tf))
    {
        teardown(&a, &b);
        return false;
    }

    bool done = pump_until(&a, &b, both_ended, 12000);
    bool ok = done
              && a.last_reason == NGCFT_END_COMPLETED
              && b.last_reason == NGCFT_END_COMPLETED
              && b.recv_bytes == size
              && b.recv_ok;
    teardown(&a, &b);
    return ok;
}

static bool test_size_zero_and_too_big(void)
{
    NGCFT_Options opts = { 1.0f, 6.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 0x10;
    uint8_t id[32] = { 0x10, 1, 2, 3 };
    uint8_t tf = 0;

    T_ASSERT_FALSE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 0, &tf),
                   "zero-size file refused");
    T_ASSERT_FALSE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id),
                   NGCFT_MAX_FILE_SIZE + 1, &tf), "oversized file refused");
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id),
                  NGCFT_MAX_FILE_SIZE, &tf), "max-size file accepted");

    teardown(&a, &b);
    return true;
}

static bool test_size_one(void)
{
    T_ASSERT_TRUE(run_size(1, 0x11), "one-byte transfer completes");
    return true;
}

static bool test_size_chunk_aligned(void)
{
    T_ASSERT_TRUE(run_size(CHUNK, 0x12), "exactly one chunk");
    T_ASSERT_TRUE(run_size(CHUNK * 4, 0x13), "exactly four chunks");
    return true;
}

static bool test_size_off_by_one(void)
{
    T_ASSERT_TRUE(run_size(CHUNK + 1, 0x14), "one chunk + 1");
    T_ASSERT_TRUE(run_size(CHUNK * 3 - 1, 0x15), "three chunks - 1");
    return true;
}

static bool test_size_large(void)
{
    T_ASSERT_TRUE(run_size(2000000, 0x16), "2 MB transfer verifies");
    return true;
}

static bool test_file_id_lengths(void)
{
    NGCFT_Options opts = { 1.0f, 6.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 0x55;
    uint8_t id[64];

    for (int i = 0; i < 64; i++)
    {
        id[i] = (uint8_t)(i + 1);
    }

    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, 1, 500, &tf),
                  "1-byte file id accepted");
    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 8000), "1-byte id completes");
    T_ASSERT_INT_EQ(b.file_id_size, 1, "1-byte id echoed");

    a.ended_count = 0;
    b.ended_count = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, 64, 500, &tf),
                  "64-byte file id accepted (max)");
    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 8000), "64-byte id completes");
    T_ASSERT_INT_EQ(b.file_id_size, 64, "64-byte id echoed");
    T_ASSERT_MEM_EQ(b.file_id_seen, id, 64, "64-byte id exact");

    T_ASSERT_FALSE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, 65, 500, &tf),
                   "65-byte file id rejected");
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, 0, 500, &tf),
                  "0-byte (empty) file id accepted");

    teardown(&a, &b);
    return true;
}

static bool test_option_clamping(void)
{
    /* Extreme options must not crash or hang; a small transfer still works. */
    NGCFT_Options opts;
    opts.init_retry_timeout = 0.01f;
    opts.give_up_timeout = 0.5f;
    opts.max_window_chunks = 9999;   /* clamped to NGCFT_MAX_WINDOW */
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 0x66;

    uint8_t id[32] = { 0x66, 1, 2, 3 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 100000, &tf),
                  "start with clamped window");
    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 10000), "completes with big window");
    T_ASSERT_TRUE(b.recv_ok, "data verifies with clamped window");

    teardown(&a, &b);
    return true;
}

static bool test_unknown_peer_and_group(void)
{
    NGCFT_Options opts = { 1.0f, 6.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 1;
    uint8_t id[32] = { 1, 2, 3, 4 };
    uint8_t tf = 0;

    /* peer_id 1 is the only valid one in the mock; others are refused. */
    T_ASSERT_FALSE(ngcft_start(a.ft, a.tox, 0, 2, 1, id, sizeof(id), 100, &tf),
                   "start to unknown peer refused");
    T_ASSERT_FALSE(ngcft_request(a.ft, a.tox, 0, 2, 1, id, sizeof(id)),
                   "request to unknown peer refused");

    /* group gone -> refused. */
    mock_set_group_present(false);
    T_ASSERT_FALSE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 100, &tf),
                   "start with group gone refused");
    mock_set_group_present(true);

    teardown(&a, &b);
    return true;
}

int main(void)
{
    TEST_SUITE("ngcft boundaries / sizes and limits");
    RUN_TEST(test_size_zero_and_too_big);
    RUN_TEST(test_size_one);
    RUN_TEST(test_size_chunk_aligned);
    RUN_TEST(test_size_off_by_one);
    RUN_TEST(test_size_large);
    RUN_TEST(test_file_id_lengths);
    RUN_TEST(test_option_clamping);
    RUN_TEST(test_unknown_peer_and_group);
    SUITE_END();

    return test_summary("ngcft boundaries");
}
