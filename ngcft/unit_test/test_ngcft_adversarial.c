/*
 * test_ngcft_adversarial.c - hostile network and malformed input: garbage
 * and truncated packets, wrong transfer ids, duplicates, reordering, a
 * lossy link, and a blackhole that must time out then recover.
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
                    uint8_t tf, uint64_t size,
                    const uint8_t *filename, size_t filename_size, void *ud)
{
    U *u = (U *)ud;
    u->recv_init_count++;
    u->last_tf = tf;
    u->recv_bytes = 0;
    u->recv_ok = true;
    u->file_id_size = file_id_size <= 64 ? file_id_size : 64;
    memcpy(u->file_id_seen, file_id, u->file_id_size);
    u->seed = file_id_size > 0 ? file_id[0] : 0;
    (void)filename; (void)filename_size;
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

/* On a blackhole the sender gives up; the receiver may not end at all. */
static bool sender_ended(U *a, U *b)
{
    (void)b;
    return a->ended_count >= 1;
}

static bool test_garbage_flood(void)
{
    NGCFT_Options opts = { 1.0f, 6.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 0x33;

    uint8_t id[32] = { 0x33, 1, 2, 3 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 300000, NULL, 0, &tf), "start");

    /* Feed pure garbage to b alongside the real transfer. */
    uint8_t junk[64];

    for (int i = 0; i < 64; i++)
    {
        junk[i] = (uint8_t)(i * 3 + 1);
    }

    for (int turn = 0; turn < 4000; turn++)
    {
        ngcft_iterate(a.ft, a.tox);
        ngcft_iterate(b.ft, b.tox);
        mock_pump();

        if (turn % 3 == 0)
        {
            ngcft_feed(b.tox, 0, 1, junk, sizeof(junk), b.ft);
            ngcft_feed(b.tox, 0, 1, junk, 1, b.ft);          /* truncated */
            ngcft_feed(b.tox, 0, 1, NULL, 0, b.ft);          /* empty */
        }

        if (a.ended_count >= 1 && b.ended_count >= 1)
        {
            break;
        }

        usleep(500);
    }

    T_ASSERT_INT_EQ(a.last_reason, NGCFT_END_COMPLETED, "sender completes despite garbage");
    T_ASSERT_INT_EQ(b.recv_bytes, 300000, "all bytes received");
    T_ASSERT_TRUE(b.recv_ok, "data verifies despite garbage");

    teardown(&a, &b);
    return true;
}

static bool test_lossy_link(void)
{
    NGCFT_Options opts = { 0.3f, 8.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 0x44;
    mock_net_loss(20);
    mock_net_reorder(25);
    mock_net_dup(5);

    uint8_t id[32] = { 0x44, 1, 2, 3 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 200000, NULL, 0, &tf), "start");
    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 20000), "completes under loss");
    T_ASSERT_INT_EQ(b.recv_bytes, 200000, "all bytes under loss");
    T_ASSERT_TRUE(b.recv_ok, "data verifies under loss/reorder/dup");

    teardown(&a, &b);
    return true;
}

static bool test_blackhole_timeout_then_resume(void)
{
    NGCFT_Options opts = { 0.3f, 1.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 0x55;

    uint8_t id[32] = { 0x55, 1, 2, 3 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 5000000, NULL, 0, &tf), "start");
    T_ASSERT_TRUE(pump_until(&a, &b, recv_flowing, 8000), "data flows first");

    mock_net_blackhole(true);
    T_ASSERT_TRUE(pump_until(&a, &b, sender_ended, 8000), "blackhole -> timeout");
    T_ASSERT_INT_EQ(a.last_reason, NGCFT_END_TIMEOUT, "sender times out");
    mock_net_blackhole(false);

    /* A fresh transfer after the network recovers must work. */
    a.ended_count = 0;
    b.ended_count = 0;
    a.seed = 0x56;   /* match the new file_id's first byte */
    uint8_t id2[32] = { 0x56, 1, 2, 3 };
    uint8_t tf2 = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id2, sizeof(id2), 50000, NULL, 0, &tf2), "restart");
    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 10000), "recovers");
    T_ASSERT_INT_EQ(a.last_reason, NGCFT_END_COMPLETED, "fresh transfer completes");
    T_ASSERT_TRUE(b.recv_ok, "fresh data verifies");

    teardown(&a, &b);
    return true;
}

static bool test_wrong_tf_ignored(void)
{
    NGCFT_Options opts = { 1.0f, 6.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 0x66;

    uint8_t id[32] = { 0x66, 1, 2, 3 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 100000, NULL, 0, &tf), "start");
    T_ASSERT_TRUE(pump_until(&a, &b, recv_flowing, 8000), "flowing");

    /* Hand-crafted DATA for a transfer id that does not exist (tf=200).
     * DATA layout: id u8 | tf u8 | seq u16 | payload (payload at offset 4). */
    uint8_t fake[4 + CHUNK];
    fake[0] = 0x8B;
    fake[1] = 200;
    fake[2] = 0;
    fake[3] = 0;

    for (unsigned i = 0; i < CHUNK; i++)
    {
        fake[4 + i] = (uint8_t)i;
    }

    for (int i = 0; i < 50; i++)
    {
        ngcft_feed(b.tox, 0, 1, fake, sizeof(fake), b.ft);
    }

    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 10000), "real transfer still completes");
    T_ASSERT_INT_EQ(b.recv_bytes, 100000, "wrong-tf data did not corrupt count");
    T_ASSERT_TRUE(b.recv_ok, "data still verifies");

    teardown(&a, &b);
    return true;
}

int main(void)
{
    TEST_SUITE("ngcft adversarial / hostile input and network");
    RUN_TEST(test_garbage_flood);
    RUN_TEST(test_lossy_link);
    RUN_TEST(test_blackhole_timeout_then_resume);
    RUN_TEST(test_wrong_tf_ignored);
    SUITE_END();

    return test_summary("ngcft adversarial");
}
