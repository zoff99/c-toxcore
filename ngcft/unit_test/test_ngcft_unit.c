/*
 * test_ngcft_unit.c - core ngcft behaviour: lifecycle, argument checks,
 * a clean transfer, the request flow, deny, stop from both sides, unique
 * transfer ids, file-id echo, re-entrant callbacks and the raw packet
 * handler. Uses the deterministic mock pump (see tox_mocks.c).
 */
#include "test_framework.h"
#include "ngcft.h"

#include <unistd.h>

/* Mock controls (defined in tox_mocks.c). */
Tox *mock_tox_new(void *user_data);
void mock_tox_kill(Tox *tox);
void mock_pair(Tox *a, Tox *b);
void mock_set_delivery(Tox *tox, void (*cb)(Tox *, uint32_t, uint32_t,
                       const uint8_t *, size_t, void *), void *user_data);
void mock_reset(void);
int  mock_pump(void);
void mock_set_connection(Tox_Connection conn);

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
    uint8_t filename_seen[NGCFT_MAX_FILENAME + 1];
    size_t filename_size;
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
    (void)tox;
    (void)g;
    (void)p;
    (void)file_id;
    (void)file_id_size;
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
    memcpy(u->filename_seen, filename, filename_size + 1);   /* +1: zero byte */
    u->filename_size = filename_size;
    (void)tox;
    (void)g;
    (void)p;
    (void)kind;
    (void)size;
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
    (void)tox;
    (void)g;
    (void)p;
    (void)tf;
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
    (void)tox;
    (void)g;
    (void)p;
    (void)tf;
}

static void on_ended(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                     NGCFT_End_Reason reason, void *ud)
{
    U *u = (U *)ud;
    u->ended_count++;
    u->last_reason = reason;
    u->last_tf = tf;
    (void)tox;
    (void)g;
    (void)p;
}

__attribute__((unused)) static void on_packet(Tox *tox, uint32_t g, uint32_t p, uint8_t id,
                      const uint8_t *payload, size_t n, void *ud)
{
    U *u = (U *)ud;
    u->packet_count++;
    u->packet_id_seen = id;
    (void)tox;
    (void)g;
    (void)p;
    (void)payload;
    (void)n;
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

static bool both_ended(U *a, U *b)
{
    return a->ended_count >= 1 && b->ended_count >= 1;
}

__attribute__((unused)) static bool recv_flowing(U *a, U *b)
{
    (void)a;
    return b->recv_bytes > 4096;
}

/* On deny the receiver never creates a transfer, so only the sender ends. */
static bool sender_ended(U *a, U *b)
{
    (void)b;
    return a->ended_count >= 1;
}

/* ------------------------------------------------------------------ */

static bool test_new_kill_defaults(void)
{
    NGCFT *ft = ngcft_new(NULL);
    T_ASSERT_PTR_NOT_NULL(ft, "ngcft_new(NULL) should succeed");
    ngcft_set_recv_init_cb(ft, NULL, NULL);
    ngcft_set_ended_cb(ft, NULL, NULL);
    ngcft_kill(ft);

    NGCFT_Options opts;
    opts.init_retry_timeout = 1.0f;
    opts.give_up_timeout = 5.0f;
    opts.max_window_chunks = 8;
    NGCFT *ft2 = ngcft_new(&opts);
    T_ASSERT_PTR_NOT_NULL(ft2, "ngcft_new(opts) should succeed");
    ngcft_kill(ft2);

    ngcft_kill(NULL);   /* must be a safe no-op */
    return true;
}

static bool test_invalid_args(void)
{
    U a, b;
    setup(&a, &b, NULL);
    uint8_t id[32] = { 1, 2, 3, 4 };
    uint8_t tf = 0;

    T_ASSERT_FALSE(ngcft_start(NULL, a.tox, 0, 1, 1, id, sizeof(id), 100, NULL, 0, &tf),
                   "start with NULL ft must fail");
    T_ASSERT_FALSE(ngcft_start(a.ft, NULL, 0, 1, 1, id, sizeof(id), 100, NULL, 0, &tf),
                   "start with NULL tox must fail");
    T_ASSERT_FALSE(ngcft_start(a.ft, a.tox, 0, 1, 1, NULL, 32, 100, NULL, 0, &tf),
                   "start with NULL file_id must fail");
    T_ASSERT_FALSE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, 0, 100, NULL, 0, &tf),
                   "start with empty file_id must fail");
    /* A NULL out_transfer_id is allowed. */
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 100, NULL, 0, NULL),
                  "start with NULL out_transfer_id is accepted");

    /* Offline peer must be refused. */
    mock_set_connection(TOX_CONNECTION_NONE);
    T_ASSERT_FALSE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 100, NULL, 0, &tf),
                   "start to offline peer must fail");
    T_ASSERT_FALSE(ngcft_request(a.ft, a.tox, 0, 1, 1, id, sizeof(id)),
                   "request to offline peer must fail");
    mock_set_connection(TOX_CONNECTION_UDP);

    T_ASSERT_FALSE(ngcft_stop(a.ft, a.tox, 0, 1, 99, 0),
                   "stop of unknown transfer must fail");

    teardown(&a, &b);
    return true;
}

static bool test_clean_transfer(void)
{
    NGCFT_Options opts = { 1.0f, 5.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 0x42;

    uint8_t id[32] = { 0x42, 0xaa, 0xbb, 0xcc };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 50000, NULL, 0, &tf),
                  "start should succeed");

    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 8000),
                  "transfer should complete");
    T_ASSERT_INT_EQ(a.last_reason, NGCFT_END_COMPLETED, "sender completed");
    T_ASSERT_INT_EQ(b.last_reason, NGCFT_END_COMPLETED, "receiver completed");
    T_ASSERT_INT_EQ(b.recv_bytes, 50000, "receiver got all bytes");
    T_ASSERT_INT_EQ(a.pulled, 50000, "sender pulled all bytes");
    T_ASSERT_TRUE(b.recv_ok, "received data must match the pattern");

    teardown(&a, &b);
    return true;
}

static bool test_request_flow(void)
{
    NGCFT_Options opts = { 1.0f, 5.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 0x77;

    uint8_t id[32] = { 0x77, 1, 2, 3 };
    /* b asks a for the file; a's request callback offers it. */
    T_ASSERT_TRUE(ngcft_request(b.ft, b.tox, 0, 1, 1, id, sizeof(id)),
                  "request should succeed");

    for (int i = 0; i < 200 && a.request_count == 0; i++)
    {
        ngcft_iterate(a.ft, a.tox);
        ngcft_iterate(b.ft, b.tox);
        mock_pump();
        usleep(1000);
    }

    T_ASSERT_INT_EQ(a.request_count, 1, "sender saw the request");
    T_ASSERT_INT_EQ(a.request_kind, 1, "request kind echoed");

    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 30000, NULL, 0, &tf),
                  "sender offers after request");
    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 8000), "request transfer completes");
    T_ASSERT_INT_EQ(b.recv_bytes, 30000, "receiver got all bytes");
    T_ASSERT_TRUE(b.recv_ok, "data matches");

    teardown(&a, &b);
    return true;
}

static bool test_deny(void)
{
    NGCFT_Options opts = { 1.0f, 5.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    b.accept = false;   /* receiver refuses */
    a.seed = 1;

    uint8_t id[32] = { 1, 2, 3, 4 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 10000, NULL, 0, &tf),
                  "start should succeed");
    T_ASSERT_TRUE(pump_until(&a, &b, sender_ended, 8000), "deny should end sender");
    T_ASSERT_INT_EQ(a.last_reason, NGCFT_END_DENIED, "sender sees DENIED");
    T_ASSERT_INT_EQ(b.recv_bytes, 0, "no data accepted on deny");

    teardown(&a, &b);
    return true;
}

static bool test_stop_local(void)
{
    NGCFT_Options opts = { 1.0f, 5.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 9;

    uint8_t id[32] = { 9, 9, 9, 9 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 5000000, NULL, 0, &tf),
                  "start should succeed");
    T_ASSERT_TRUE(pump_until(&a, &b, recv_flowing, 8000), "data should flow");

    T_ASSERT_TRUE(ngcft_stop(a.ft, a.tox, 0, 1, tf, 0), "local stop succeeds");
    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 8000), "stop ends both");
    T_ASSERT_INT_EQ(a.last_reason, NGCFT_END_STOPPED_LOCAL, "local side STOPPED_LOCAL");
    T_ASSERT_INT_EQ(b.last_reason, NGCFT_END_STOPPED_REMOTE, "peer side STOPPED_REMOTE");

    teardown(&a, &b);
    return true;
}

static bool test_stop_remote(void)
{
    NGCFT_Options opts = { 1.0f, 5.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 5;

    uint8_t id[32] = { 5, 5, 5, 5 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 5000000, NULL, 0, &tf),
                  "start should succeed");
    T_ASSERT_TRUE(pump_until(&a, &b, recv_flowing, 8000), "data should flow");

    T_ASSERT_TRUE(ngcft_stop(b.ft, b.tox, 0, 1, b.last_tf, 0), "remote stop succeeds");
    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 8000), "stop ends both");
    T_ASSERT_INT_EQ(b.last_reason, NGCFT_END_STOPPED_LOCAL, "stopper STOPPED_LOCAL");
    T_ASSERT_INT_EQ(a.last_reason, NGCFT_END_STOPPED_REMOTE, "sender STOPPED_REMOTE");

    teardown(&a, &b);
    return true;
}

static bool test_tf_unique(void)
{
    NGCFT_Options opts = { 1.0f, 5.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 3;

    uint8_t id1[32] = { 3, 1, 1, 1 };
    uint8_t id2[32] = { 3, 2, 2, 2 };
    uint8_t tf1 = 0;
    uint8_t tf2 = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id1, sizeof(id1), 20000, NULL, 0, &tf1), "start 1");
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id2, sizeof(id2), 20000, NULL, 0, &tf2), "start 2");
    T_ASSERT_TRUE(tf1 != tf2, "two transfers must get distinct ids");

    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 8000), "both complete");
    teardown(&a, &b);
    return true;
}

static bool test_file_id_echo(void)
{
    NGCFT_Options opts = { 1.0f, 5.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 0xAB;

    uint8_t id[32] = { 0xAB, 0xcd, 0xef, 0x01, 0x23, 0x45, 0x67, 0x89 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 1000, NULL, 0, &tf), "start");
    T_ASSERT_TRUE(pump_until(&a, &b, both_ended, 8000), "complete");
    T_ASSERT_INT_EQ(b.file_id_size, 32, "file id size echoed");
    T_ASSERT_MEM_EQ(b.file_id_seen, id, sizeof(id), "file id bytes echoed exactly");

    teardown(&a, &b);
    return true;
}

/* The ended callback re-enters the API: must not deadlock or crash. */
static bool g_reentrant_ok;
static NGCFT *g_reentrant_ft;
static Tox *g_reentrant_tox;

static void reentrant_ended(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                            NGCFT_End_Reason reason, void *ud)
{
    (void)tox;
    (void)g;
    (void)p;
    (void)tf;
    (void)reason;
    (void)ud;
    ngcft_iterate(g_reentrant_ft, g_reentrant_tox);
    ngcft_stop(g_reentrant_ft, g_reentrant_tox, 0, 1, 200, 0);
    g_reentrant_ok = true;
}

static bool reentry_done(U *a, U *b)
{
    (void)a;
    return g_reentrant_ok && b->ended_count >= 1;
}

static bool test_reentrant_callback(void)
{
    NGCFT_Options opts = { 1.0f, 5.0f, 16 };
    U a, b;
    setup(&a, &b, &opts);
    a.seed = 2;
    g_reentrant_ok = false;
    g_reentrant_ft = a.ft;
    g_reentrant_tox = a.tox;
    ngcft_set_ended_cb(a.ft, reentrant_ended, NULL);

    uint8_t id[32] = { 2, 2, 2, 2 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 5000, NULL, 0, &tf), "start");
    T_ASSERT_TRUE(pump_until(&a, &b, reentry_done, 8000), "complete");
    T_ASSERT_TRUE(g_reentrant_ok, "re-entrant ended callback ran");

    teardown(&a, &b);
    return true;
}

static bool test_packet_handler(void)
{
    U a, b;
    setup(&a, &b, NULL);
    T_ASSERT_TRUE(ngcft_set_packet_handler(b.ft, 0x42, on_packet, &b),
                  "register raw handler for id 0x42");

    /* a sends a raw 0x42 packet straight through the mock. */
    uint8_t raw[3] = { 0x42, 0xde, 0xad };
    Tox_Err_Group_Send_Custom_Private_Packet err;
    T_ASSERT_TRUE(tox_group_send_custom_private_packet(a.tox, 0, 1, true,
                  raw, sizeof(raw), &err), "raw send succeeds");
    mock_pump();
    T_ASSERT_INT_EQ(b.packet_count, 1, "raw handler fired once");
    T_ASSERT_INT_EQ(b.packet_id_seen, 0x42, "raw id delivered");

    teardown(&a, &b);
    return true;
}

/* Offer 10 files without pumping the network in between. All offers stay
 * pending and get the transfer ids 0 to 9. */
static bool start_ten_offers(U *a)
{
    uint8_t file_id[32] = { 9, 9, 9, 9 };
    uint8_t transfer_id = 0;

    for (int i = 0; i < 10; i++)
    {
        bool ok = ngcft_start(a->ft, a->tox, 0, 1, 1, file_id, sizeof(file_id), 1000, NULL, 0, &transfer_id);

        if (!ok)
        {
            return false;
        }
    }

    return transfer_id == 9;
}

/* Packets from solanaceae_ngc_ft1 must not touch our transfers.
 * FT1_HAVE (0x8E) starts with file kind 9. INIT_DENY used 0x8E before,
 * so that packet cancelled our transfer 9. */
static bool test_solanaceae_ids_ignored(void)
{
    U a, b;
    setup(&a, &b, NULL);
    T_ASSERT_TRUE(start_ten_offers(&a), "10 offers pending");

    const uint8_t ft1_message[5] = { 0x8D, 9, 0, 0, 0 };
    const uint8_t ft1_have[5] = { 0x8E, 9, 0, 0, 0 };
    ngcft_feed(a.tox, 0, 1, ft1_message, sizeof(ft1_message), a.ft);
    ngcft_feed(a.tox, 0, 1, ft1_have, sizeof(ft1_have), a.ft);
    T_ASSERT_INT_EQ(a.ended_count, 0, "no transfer ended");

    teardown(&a, &b);
    return true;
}

/* Pin the wire values of STOP (0xB0) and INIT_DENY (0xB1). */
static bool test_stop_and_deny_ids(void)
{
    U a, b;
    setup(&a, &b, NULL);
    T_ASSERT_TRUE(start_ten_offers(&a), "10 offers pending");

    const uint8_t stop[3] = { 0xB0, 8, 0 };
    ngcft_feed(a.tox, 0, 1, stop, sizeof(stop), a.ft);
    T_ASSERT_INT_EQ(a.ended_count, 1, "0xB0 ended one transfer");
    T_ASSERT_INT_EQ(a.last_reason, NGCFT_END_STOPPED_REMOTE, "0xB0 is STOP");

    const uint8_t deny[2] = { 0xB1, 9 };
    ngcft_feed(a.tox, 0, 1, deny, sizeof(deny), a.ft);
    T_ASSERT_INT_EQ(a.ended_count, 2, "0xB1 ended one more transfer");
    T_ASSERT_INT_EQ(a.last_reason, NGCFT_END_DENIED, "0xB1 is INIT_DENY");

    teardown(&a, &b);
    return true;
}

/* Our own ids are refused, the ids of solanaceae are free for the app. */
static bool test_reserved_ids(void)
{
    U a, b;
    setup(&a, &b, NULL);

    T_ASSERT_TRUE(!ngcft_set_packet_handler(a.ft, 0x88, on_packet, &a), "0x88 reserved");
    T_ASSERT_TRUE(!ngcft_set_packet_handler(a.ft, 0x8C, on_packet, &a), "0x8C reserved");
    T_ASSERT_TRUE(!ngcft_set_packet_handler(a.ft, 0xB0, on_packet, &a), "0xB0 reserved");
    T_ASSERT_TRUE(!ngcft_set_packet_handler(a.ft, 0xB1, on_packet, &a), "0xB1 reserved");
    T_ASSERT_TRUE(!ngcft_set_packet_handler(a.ft, 0xB2, on_packet, &a), "0xB2 reserved");
    T_ASSERT_TRUE(ngcft_set_packet_handler(a.ft, 0x8D, on_packet, &a), "0x8D free");
    T_ASSERT_TRUE(ngcft_set_packet_handler(a.ft, 0x8E, on_packet, &a), "0x8E free");

    teardown(&a, &b);
    return true;
}

/* Offer one file with this filename and check what the receiver gets. */
static bool filename_arrives(const uint8_t *filename, size_t filename_size)
{
    U a, b;
    setup(&a, &b, NULL);
    uint8_t id[32] = { 1 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, sizeof(id), 100,
                              filename, filename_size, &tf), "start");
    mock_pump();

    T_ASSERT_INT_EQ(b.recv_init_count, 1, "offer arrived");
    T_ASSERT_INT_EQ(b.filename_size, filename_size, "filename size");
    T_ASSERT_INT_EQ(b.filename_seen[filename_size], 0, "filename is zero terminated");

    if (filename_size > 0)
    {
        T_ASSERT_MEM_EQ(b.filename_seen, filename, filename_size, "filename bytes");
    }

    teardown(&a, &b);
    return true;
}

static bool test_filename_sizes(void)
{
    uint8_t name[256];
    memset(name, 'x', sizeof(name));

    T_ASSERT_TRUE(filename_arrives(NULL, 0), "no filename");
    T_ASSERT_TRUE(filename_arrives((const uint8_t *)"cat.jpg", 7), "normal filename");
    T_ASSERT_TRUE(filename_arrives(name, 255), "longest filename");

    U a, b;
    setup(&a, &b, NULL);
    uint8_t id[32] = { 1 };
    T_ASSERT_FALSE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, 32, 100, name, 256, NULL),
                   "256 byte filename rejected");
    T_ASSERT_FALSE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, 32, 100, NULL, 7, NULL),
                   "NULL filename with a size rejected");
    teardown(&a, &b);
    return true;
}

/* Pin the byte layout of INIT and check packets that are too short or
 * too long. Field sizes: packet id 1, kind 4, size 8, tf 1, file id 32,
 * filename 255. Together 301 bytes. */
static bool test_init_packet_layout(void)
{
    U a, b;
    setup(&a, &b, NULL);
    uint8_t init[302] = { 0xB2, 1, 0, 0, 0, 0xE8, 3, 0, 0, 0, 0, 0, 0, 5 };
    init[14] = 0xDE;   /* first byte of the file id */
    init[45] = 0xEF;   /* last byte of the file id */
    memcpy(init + 46, "cat.jpg", 7);

    for (size_t length = 1; length < 301; length++)
    {
        ngcft_feed(b.tox, 0, 1, init, length, b.ft);
    }

    ngcft_feed(b.tox, 0, 1, init, 302, b.ft);
    T_ASSERT_INT_EQ(b.recv_init_count, 0, "too short and too long INITs dropped");

    ngcft_feed(b.tox, 0, 1, init, 301, b.ft);
    T_ASSERT_INT_EQ(b.recv_init_count, 1, "correct INIT accepted");
    T_ASSERT_INT_EQ(b.last_tf, 5, "transfer id");
    T_ASSERT_INT_EQ(b.file_id_seen[0], 0xDE, "first file id byte");
    T_ASSERT_INT_EQ(b.file_id_seen[31], 0xEF, "last file id byte");
    T_ASSERT_INT_EQ(b.filename_size, 7, "filename size");
    T_ASSERT_MEM_EQ(b.filename_seen, "cat.jpg", 8, "filename with zero byte");

    init[0] = 0x89;    /* the old INIT id of tox_ngc_ft1 */
    init[13] = 6;      /* a new transfer id */
    ngcft_feed(b.tox, 0, 1, init, 301, b.ft);
    T_ASSERT_INT_EQ(b.recv_init_count, 1, "old INIT id ignored");

    teardown(&a, &b);
    return true;
}

/* Send an INIT with these raw filename field bytes to b. The rest of the
 * 255 byte field is null bytes. Check which name the app gets. */
static bool field_gives_name(const char *field, size_t field_size, const char *expected)
{
    U a, b;
    setup(&a, &b, NULL);
    uint8_t init[301] = { 0xB2, 1, 0, 0, 0, 0xE8, 3, 0, 0, 0, 0, 0, 0, 5 };
    memcpy(init + 46, field, field_size);
    ngcft_feed(b.tox, 0, 1, init, sizeof(init), b.ft);

    T_ASSERT_INT_EQ(b.recv_init_count, 1, "offer arrived");
    T_ASSERT_INT_EQ(b.filename_size, strlen(expected), "filename size");
    T_ASSERT_MEM_EQ(b.filename_seen, expected, strlen(expected) + 1, "filename");

    teardown(&a, &b);
    return true;
}

static bool test_filename_null_bytes(void)
{
    char full[256];
    memset(full, 'x', 255);
    full[255] = 0;

    T_ASSERT_TRUE(field_gives_name("", 0, ""), "only null bytes: no name");
    T_ASSERT_TRUE(field_gives_name("a", 1, "a"), "one byte name");
    T_ASSERT_TRUE(field_gives_name("a\0b", 3, "a"), "name ends at the first null byte");
    T_ASSERT_TRUE(field_gives_name("\0b", 2, ""), "null byte first: no name");
    T_ASSERT_TRUE(field_gives_name(full, 255, full), "full field has no null byte");
    return true;
}

static bool test_filename_broken_utf8(void)
{
    /* valid characters with 2, 3 and 4 bytes stay as they are */
    T_ASSERT_TRUE(field_gives_name("\xC3\xA9", 2, "\xC3\xA9"), "2 bytes");
    T_ASSERT_TRUE(field_gives_name("\xE2\x82\xAC", 3, "\xE2\x82\xAC"), "3 bytes");
    T_ASSERT_TRUE(field_gives_name("\xF0\x9F\x98\x80", 4, "\xF0\x9F\x98\x80"), "4 bytes");

    /* every broken byte becomes one '_' */
    T_ASSERT_TRUE(field_gives_name("a\xFF.b", 4, "a_.b"), "impossible byte");
    T_ASSERT_TRUE(field_gives_name("\x80", 1, "_"), "continuation byte alone");
    T_ASSERT_TRUE(field_gives_name("\xC3.b", 3, "_.b"), "second byte missing");
    T_ASSERT_TRUE(field_gives_name("a\xE2\x82", 3, "a__"), "cut at the end of the name");
    T_ASSERT_TRUE(field_gives_name("\xC0\xAF", 2, "__"), "'/' hidden in 2 bytes");
    T_ASSERT_TRUE(field_gives_name("\xED\xA0\x80", 3, "___"), "surrogate");
    T_ASSERT_TRUE(field_gives_name("\xF4\x90\x80\x80", 4, "____"), "above U+10FFFF");

    /* a character that is cut by the end of the full field */
    char full[256];
    memset(full, 'x', 255);
    full[254] = '\xC3';
    full[255] = 0;
    char expected[256];
    memcpy(expected, full, sizeof(full));
    expected[254] = '_';
    T_ASSERT_TRUE(field_gives_name(full, 255, expected), "cut at byte 255");
    return true;
}

static uint8_t g_sent_packet[400];
static size_t g_sent_size = 0;

/* Takes the place of the receiver and keeps the raw packet. */
static void keep_packet(Tox *tox, uint32_t g, uint32_t p,
                        const uint8_t *data, size_t length, void *ud)
{
    (void)tox; (void)g; (void)p; (void)ud;

    if (length <= sizeof(g_sent_packet))
    {
        memcpy(g_sent_packet, data, length);
        g_sent_size = length;
    }
}

/* Check the filename field that ngcft_start() really sends. */
static bool test_sent_filename_field(void)
{
    U a, b;
    setup(&a, &b, NULL);
    mock_set_delivery(b.tox, keep_packet, NULL);
    uint8_t id[32] = { 1 };
    uint8_t expected[255] = { 'a', '_' };   /* the rest is null bytes */

    /* 0xFF is broken UTF-8, and the name ends at the null byte */
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, 32, 100,
                              (const uint8_t *)"a\xFF\0b", 4, NULL), "short name");
    mock_pump();
    T_ASSERT_INT_EQ(g_sent_size, 301, "INIT is always 301 bytes");
    T_ASSERT_MEM_EQ(g_sent_packet + 46, expected, 255, "rest is null bytes");

    memset(expected, 'x', sizeof(expected));
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, 32, 100, expected, 255, NULL),
                  "longest name");
    mock_pump();
    T_ASSERT_INT_EQ(g_sent_size, 301, "INIT is always 301 bytes");
    T_ASSERT_MEM_EQ(g_sent_packet + 46, expected, 255, "full field, no null byte");

    memset(expected, 0, sizeof(expected));
    T_ASSERT_TRUE(ngcft_start(a.ft, a.tox, 0, 1, 1, id, 32, 100, NULL, 0, NULL), "no name");
    mock_pump();
    T_ASSERT_INT_EQ(g_sent_size, 301, "INIT is always 301 bytes");
    T_ASSERT_MEM_EQ(g_sent_packet + 46, expected, 255, "only null bytes");

    teardown(&a, &b);
    return true;
}

int main(void)
{
    TEST_SUITE("ngcft unit / core behaviour");
    RUN_TEST(test_new_kill_defaults);
    RUN_TEST(test_invalid_args);
    RUN_TEST(test_clean_transfer);
    RUN_TEST(test_request_flow);
    RUN_TEST(test_deny);
    RUN_TEST(test_stop_local);
    RUN_TEST(test_stop_remote);
    RUN_TEST(test_tf_unique);
    RUN_TEST(test_file_id_echo);
    RUN_TEST(test_reentrant_callback);
    RUN_TEST(test_packet_handler);
    RUN_TEST(test_solanaceae_ids_ignored);
    RUN_TEST(test_stop_and_deny_ids);
    RUN_TEST(test_reserved_ids);
    RUN_TEST(test_filename_sizes);
    RUN_TEST(test_init_packet_layout);
    RUN_TEST(test_filename_null_bytes);
    RUN_TEST(test_filename_broken_utf8);
    RUN_TEST(test_sent_filename_field);
    SUITE_END();

    return test_summary("ngcft unit");
}
