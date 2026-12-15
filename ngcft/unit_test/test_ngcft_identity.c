/*
 * test_ngcft_identity.c - the security guarantee: transfers are bound to
 * the group chat id and peer public key, never to the reusable slot
 * numbers. A reused slot must end the old transfer with PEER_LOST and
 * let no byte cross; a new transfer to the new occupant works.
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


static bool test_identity_epoch_flip(void)
{
    NGCFT_Options opts = { 0.3f, 6.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 0x21;

    uint8_t id[32] = { 0x21, 1, 2, 3 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 5000000, NULL, 0, &tf), "start");
    T_ASSERT_TRUE(pump_until(&a, &b, recv_flowing, 8000), "flowing");
    uint64_t frozen = b.recv_bytes;
    uint64_t pulled_frozen = a.pulled;

    /* Both slots now resolve to a different identity. */
    mock_set_identity_epoch(1);

    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 8000), "ends after identity change");
    T_ASSERT_INT_EQ(a.last_reason, NGCFT_END_PEER_LOST, "sender PEER_LOST");
    T_ASSERT_INT_EQ(b.last_reason, NGCFT_END_PEER_LOST, "receiver PEER_LOST");
    T_ASSERT_INT_EQ(b.recv_bytes, frozen, "no data crossed identities");
    T_ASSERT_INT_EQ(a.pulled, pulled_frozen, "no data pulled after identity change");

    mock_set_identity_epoch(0);
    teardown(&a, &b);
    return true;
}

static bool test_peer_gone(void)
{
    NGCFT_Options opts = { 0.3f, 6.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 0x22;

    uint8_t id[32] = { 0x22, 1, 2, 3 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 5000000, NULL, 0, &tf), "start");
    T_ASSERT_TRUE(pump_until(&a, &b, recv_flowing, 8000), "flowing");

    mock_set_peer_present(false);
    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 8000), "ends when peer gone");
    T_ASSERT_INT_EQ(a.last_reason, NGCFT_END_PEER_LOST, "sender PEER_LOST");
    mock_set_peer_present(true);

    teardown(&a, &b);
    return true;
}

static bool test_group_gone(void)
{
    NGCFT_Options opts = { 0.3f, 6.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 0x23;

    uint8_t id[32] = { 0x23, 1, 2, 3 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 5000000, NULL, 0, &tf), "start");
    T_ASSERT_TRUE(pump_until(&a, &b, recv_flowing, 8000), "flowing");

    mock_set_group_present(false);
    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 8000), "ends when group gone");
    T_ASSERT_INT_EQ(a.last_reason, NGCFT_END_PEER_LOST, "sender PEER_LOST");
    mock_set_group_present(true);

    teardown(&a, &b);
    return true;
}

static bool test_new_transfer_after_replacement(void)
{
    NGCFT_Options opts = { 0.3f, 6.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 0x24;

    uint8_t id[32] = { 0x24, 1, 2, 3 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 5000000, NULL, 0, &tf), "start old");
    T_ASSERT_TRUE(pump_until(&a, &b, recv_flowing, 8000), "flowing");
    uint64_t frozen = b.recv_bytes;

    mock_set_identity_epoch(1);
    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 8000), "old dies");
    T_ASSERT_INT_EQ(a.last_reason, NGCFT_END_PEER_LOST, "old PEER_LOST");

    /* The new identity is now the legitimate occupant: a fresh transfer works. */
    a.ended_count = 0;
    b.ended_count = 0;
    a.seed = 0x25;
    uint8_t id2[32] = { 0x25, 1, 2, 3 };
    uint8_t tf2 = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id2, sizeof(id2), 60000, NULL, 0, &tf2), "start new");
    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 10000), "new completes");
    T_ASSERT_INT_EQ(a.last_reason, NGCFT_END_COMPLETED, "new COMPLETED");
    T_ASSERT_INT_EQ(b.recv_bytes, 60000, "new got all bytes");
    T_ASSERT_TRUE(b.recv_ok, "new data verifies");
    T_ASSERT_INT_EQ(frozen > 0, 1, "old had flowed before replacement");

    mock_set_identity_epoch(0);
    teardown(&a, &b);
    return true;
}

static bool test_receive_drops_on_mismatch(void)
{
    NGCFT_Options opts = { 0.3f, 6.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 0x26;

    uint8_t id[32] = { 0x26, 1, 2, 3 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 200000, NULL, 0, &tf), "start");
    T_ASSERT_TRUE(pump_until(&a, &b, recv_flowing, 8000), "flowing");
    uint64_t frozen = b.recv_bytes;

    /* Change identity but freeze the sender so it cannot notice via iterate;
     * any DATA still delivered must be dropped by the receiver's lookup. */
    mock_set_identity_epoch(1);
    pump_n(&a, &b, 30);
    T_ASSERT_INT_EQ(b.recv_bytes, frozen, "receiver accepted no data for a stranger");

    mock_set_identity_epoch(0);
    teardown(&a, &b);
    return true;
}

int main(void)
{
    TEST_SUITE("ngcft identity / security binding");
    RUN_TEST(test_identity_epoch_flip);
    RUN_TEST(test_peer_gone);
    RUN_TEST(test_group_gone);
    RUN_TEST(test_new_transfer_after_replacement);
    RUN_TEST(test_receive_drops_on_mismatch);
    SUITE_END();

    return test_summary("ngcft identity");
}
