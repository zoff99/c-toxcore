/*
 * test_ngcft_mesh.c - many peers, many files, fully crossed and in
 * parallel. Unlike the pair-based tests, this file brings its OWN mock
 * of the four tox calls (overriding the weak ones in tox_mocks.c, as the
 * blueprint allows) modelling a real multi-peer group: every member has
 * a distinct peer id and public key, and packets are routed by
 * (group, peer id) with the sender's id reported to the receiver.
 *
 * Scenarios:
 *   - two peers exchanging several files in BOTH directions at once
 *   - four peers, every ordered pair exchanging files simultaneously
 *     (24 transfers crossing in all directions)
 *   - three peers doing the same over a lossy link
 *
 * Every transfer must complete byte-exact; nothing may cross wires.
 */
#include "test_framework.h"
#include "ngcft.h"

#include <unistd.h>

/* Only the Tox allocator is reused from the shared mock; the four tox
 * calls below are overridden with a multi-peer group model. */
Tox *mock_tox_new(void *user_data);
void mock_tox_kill(Tox *tox);

#define MESH_MAX_PEERS 8
#define MESH_SLOTS     64
#define MESH_GROUP     0u

static uint8_t pattern_byte(uint64_t offset, uint32_t seed)
{
    return (uint8_t)((offset * 7u + seed * 13u + 11u) & 0xffu);
}

typedef struct SendSlot
{
    bool used;
    uint32_t dest;       /* destination peer id */
    uint8_t tf;
    uint32_t seed;
    uint64_t size;
    uint64_t pulled;
} SendSlot;

typedef struct RecvSlot
{
    bool used;
    uint32_t sender;     /* sending peer id */
    uint8_t tf;
    uint32_t seed;
    uint64_t size;
    uint64_t recv_bytes;
    bool ok;
} RecvSlot;

typedef struct MeshPeer
{
    Tox *tox;
    NGCFT *ft;
    uint32_t group;
    uint32_t peer_id;
    uint8_t pk[TOX_PUBLIC_KEY_SIZE];
    int ended_count;
    SendSlot sends[MESH_SLOTS];
    RecvSlot recvs[MESH_SLOTS];
} MeshPeer;

static MeshPeer g_peers[MESH_MAX_PEERS];
static int g_peer_count = 0;

typedef struct MeshPkt
{
    MeshPeer *dest;
    uint32_t group;
    uint32_t sender_id;
    uint8_t *data;
    size_t len;
    bool lossless;
    struct MeshPkt *next;
} MeshPkt;

static MeshPkt *g_head = NULL;
static MeshPkt *g_tail = NULL;
static int g_mesh_loss = 0;
static uint64_t g_rng = 0xabcdef123456789ULL;

static int mesh_rand100(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (int)(g_rng % 100u);
}

static MeshPeer *peer_by_tox(const Tox *tox)
{
    for (int i = 0; i < g_peer_count; i++)
    {
        if (g_peers[i].tox == tox)
        {
            return &g_peers[i];
        }
    }

    return NULL;
}

static MeshPeer *peer_by_id(uint32_t group, uint32_t peer_id)
{
    for (int i = 0; i < g_peer_count; i++)
    {
        if (g_peers[i].group == group && g_peers[i].peer_id == peer_id)
        {
            return &g_peers[i];
        }
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/* Overridden tox API: a real multi-peer group                         */
/* ------------------------------------------------------------------ */

bool tox_group_send_custom_private_packet(const Tox *tox, uint32_t group_number,
        uint32_t peer_id, bool lossless, const uint8_t *data, size_t length,
        Tox_Err_Group_Send_Custom_Private_Packet *error)
{
    if (error != NULL)
    {
        *error = TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_OK;
    }

    if (length == 0)
    {
        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_EMPTY;
        }

        return false;
    }

    if (length > TOX_MAX_CUSTOM_PACKET_SIZE)
    {
        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_TOO_LONG;
        }

        return false;
    }

    MeshPeer *from = peer_by_tox(tox);
    MeshPeer *dest = peer_by_id(group_number, peer_id);

    if (from == NULL || dest == NULL)
    {
        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_PEER_NOT_FOUND;
        }

        return false;
    }

    MeshPkt *p = (MeshPkt *)calloc(1, sizeof(MeshPkt));

    if (p == NULL)
    {
        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_FAIL_SEND;
        }

        return false;
    }

    p->data = (uint8_t *)malloc(length);

    if (p->data == NULL)
    {
        free(p);

        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_FAIL_SEND;
        }

        return false;
    }

    memcpy(p->data, data, length);
    p->len = length;
    p->dest = dest;
    p->group = group_number;
    p->sender_id = from->peer_id;   /* receiver learns who sent it */
    p->lossless = lossless;
    p->next = NULL;

    if (g_tail != NULL)
    {
        g_tail->next = p;
    }
    else
    {
        g_head = p;
    }

    g_tail = p;
    return true;
}

bool tox_group_get_chat_id(const Tox *tox, uint32_t group_number,
                           uint8_t *chat_id, Tox_Err_Group_State_Queries *error)
{
    (void)tox;

    if (chat_id == NULL || peer_by_id(group_number, 0) == NULL)
    {
        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_STATE_QUERIES_GROUP_NOT_FOUND;
        }

        return false;
    }

    for (int i = 0; i < TOX_GROUP_CHAT_ID_SIZE; i++)
    {
        chat_id[i] = (uint8_t)(group_number + (uint32_t)i + 1u);
    }

    if (error != NULL)
    {
        *error = TOX_ERR_GROUP_STATE_QUERIES_OK;
    }

    return true;
}

bool tox_group_peer_get_public_key(const Tox *tox, uint32_t group_number,
                                   uint32_t peer_id, uint8_t *public_key,
                                   Tox_Err_Group_Peer_Query *error)
{
    (void)tox;
    MeshPeer *p = peer_by_id(group_number, peer_id);

    if (p == NULL || public_key == NULL)
    {
        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_PEER_QUERY_PEER_NOT_FOUND;
        }

        return false;
    }

    memcpy(public_key, p->pk, TOX_PUBLIC_KEY_SIZE);

    if (error != NULL)
    {
        *error = TOX_ERR_GROUP_PEER_QUERY_OK;
    }

    return true;
}

Tox_Connection tox_group_peer_get_connection_status(const Tox *tox,
        uint32_t group_number, uint32_t peer_id, Tox_Err_Group_Peer_Query *error)
{
    (void)tox;
    MeshPeer *p = peer_by_id(group_number, peer_id);

    if (p == NULL)
    {
        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_PEER_QUERY_PEER_NOT_FOUND;
        }

        return TOX_CONNECTION_NONE;
    }

    if (error != NULL)
    {
        *error = TOX_ERR_GROUP_PEER_QUERY_OK;
    }

    return TOX_CONNECTION_UDP;
}

/* Deliver queued packets to the right member, reporting the sender id. */
static void mesh_pump(void)
{
    MeshPkt *p = g_head;
    g_head = NULL;
    g_tail = NULL;

    while (p != NULL)
    {
        MeshPkt *next = p->next;
        bool drop = (!p->lossless && g_mesh_loss > 0 && mesh_rand100() < g_mesh_loss);

        if (!drop)
        {
            ngcft_feed(p->dest->tox, p->group, p->sender_id,
                       p->data, p->len, p->dest->ft);
        }

        free(p->data);
        free(p);
        p = next;
    }
}

/* ------------------------------------------------------------------ */
/* Per-peer callbacks                                                  */
/* ------------------------------------------------------------------ */

static bool mesh_recv_init(Tox *tox, uint32_t g, uint32_t p, uint32_t kind,
                           const uint8_t *file_id, size_t id_size, uint8_t tf,
                           uint64_t size,
                           const uint8_t *filename, size_t filename_size, void *ud)
{
    MeshPeer *me = (MeshPeer *)ud;

    for (int i = 0; i < MESH_SLOTS; i++)
    {
        RecvSlot *s = &me->recvs[i];

        if (!s->used)
        {
            s->used = true;
            s->sender = p;
            s->tf = tf;
            s->seed = id_size > 0 ? file_id[0] : 0;
            s->size = size;
            s->recv_bytes = 0;
            s->ok = true;
            break;
        }
    }

    (void)filename; (void)filename_size;
    (void)tox;
    (void)g;
    (void)kind;
    return true;
}

static void mesh_recv_data(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                           uint64_t offset, const uint8_t *data, size_t n, void *ud)
{
    MeshPeer *me = (MeshPeer *)ud;

    for (int i = 0; i < MESH_SLOTS; i++)
    {
        RecvSlot *s = &me->recvs[i];

        if (s->used && s->sender == p && s->tf == tf)
        {
            for (size_t k = 0; k < n; k++)
            {
                if (data[k] != pattern_byte(offset + k, s->seed))
                {
                    s->ok = false;
                }
            }

            s->recv_bytes += n;
            break;
        }
    }

    (void)tox;
    (void)g;
}

static void mesh_send_data(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                           uint64_t offset, uint8_t *out, size_t n, void *ud)
{
    MeshPeer *me = (MeshPeer *)ud;

    for (int i = 0; i < MESH_SLOTS; i++)
    {
        SendSlot *s = &me->sends[i];

        if (s->used && s->dest == p && s->tf == tf)
        {
            for (size_t k = 0; k < n; k++)
            {
                out[k] = pattern_byte(offset + k, s->seed);
            }

            s->pulled += n;
            break;
        }
    }

    (void)tox;
    (void)g;
}

static void mesh_ended(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                       NGCFT_End_Reason reason, void *ud)
{
    MeshPeer *me = (MeshPeer *)ud;
    me->ended_count++;
    (void)tox;
    (void)g;
    (void)p;
    (void)tf;
    (void)reason;
}

/* ------------------------------------------------------------------ */
/* Setup / helpers                                                     */
/* ------------------------------------------------------------------ */

static void mesh_setup(int n, const NGCFT_Options *opts)
{
    g_peer_count = n;
    g_head = NULL;
    g_tail = NULL;
    g_mesh_loss = 0;
    g_rng = 0xabcdef123456789ULL;

    for (int i = 0; i < n; i++)
    {
        MeshPeer *me = &g_peers[i];
        memset(me, 0, sizeof(*me));
        me->tox = mock_tox_new(NULL);
        me->ft = ngcft_new(opts);
        me->group = MESH_GROUP;
        me->peer_id = (uint32_t)i;

        for (int k = 0; k < TOX_PUBLIC_KEY_SIZE; k++)
        {
            me->pk[k] = (uint8_t)(0x40 + i * 7 + k);
        }

        ngcft_set_recv_init_cb(me->ft, mesh_recv_init, me);
        ngcft_set_recv_data_cb(me->ft, mesh_recv_data, me);
        ngcft_set_send_data_cb(me->ft, mesh_send_data, me);
        ngcft_set_ended_cb(me->ft, mesh_ended, me);
    }
}

static void mesh_teardown(void)
{
    for (int i = 0; i < g_peer_count; i++)
    {
        ngcft_kill(g_peers[i].ft);
        mock_tox_kill(g_peers[i].tox);
    }

    MeshPkt *p = g_head;

    while (p != NULL)
    {
        MeshPkt *next = p->next;
        free(p->data);
        free(p);
        p = next;
    }

    g_head = NULL;
    g_tail = NULL;
    g_peer_count = 0;
}

static bool mesh_start(int from, int to, uint32_t seed, uint64_t size)
{
    MeshPeer *a = &g_peers[from];
    uint8_t id[32] = { (uint8_t)seed, 0xAA, 0xBB, 0xCC };
    uint8_t tf = 0;

    if (!ngcft_start(a->ft, a->tox, MESH_GROUP, g_peers[to].peer_id,
                     1, id, sizeof(id), size, NULL, 0, &tf))
    {
        return false;
    }

    for (int i = 0; i < MESH_SLOTS; i++)
    {
        SendSlot *s = &a->sends[i];

        if (!s->used)
        {
            s->used = true;
            s->dest = g_peers[to].peer_id;
            s->tf = tf;
            s->seed = seed;
            s->size = size;
            s->pulled = 0;
            break;
        }
    }

    return true;
}

static int mesh_total_ended(void)
{
    int sum = 0;

    for (int i = 0; i < g_peer_count; i++)
    {
        sum += g_peers[i].ended_count;
    }

    return sum;
}

static bool mesh_run(int target_ended, int max_ms)
{
    for (int elapsed = 0; elapsed < max_ms; elapsed++)
    {
        for (int i = 0; i < g_peer_count; i++)
        {
            ngcft_iterate(g_peers[i].ft, g_peers[i].tox);
        }

        mesh_pump();

        if (mesh_total_ended() >= target_ended)
        {
            return true;
        }

        usleep(1000);
    }

    return mesh_total_ended() >= target_ended;
}

/* Verify every send pulled its whole file and every receive got it
 * byte-exact. Returns the number of completed receive transfers. */
static int mesh_verify(int expected, bool *ok_out)
{
    int recv_count = 0;
    int send_count = 0;
    bool ok = true;

    for (int i = 0; i < g_peer_count; i++)
    {
        for (int j = 0; j < MESH_SLOTS; j++)
        {
            SendSlot *s = &g_peers[i].sends[j];

            if (s->used)
            {
                send_count++;

                if (s->pulled != s->size)
                {
                    ok = false;
                }
            }

            RecvSlot *r = &g_peers[i].recvs[j];

            if (r->used)
            {
                recv_count++;

                if (r->recv_bytes != r->size || !r->ok)
                {
                    ok = false;
                }
            }
        }
    }

    if (send_count != expected || recv_count != expected)
    {
        ok = false;
    }

    *ok_out = ok;
    return recv_count;
}

/* ------------------------------------------------------------------ */
/* Tests                                                               */
/* ------------------------------------------------------------------ */

static bool test_bidirectional_crossed(void)
{
    NGCFT_Options opts = { 0.3f, 12.0f, 16 };
    mesh_setup(2, &opts);

    /* Three files each way, all started before any pumping. */
    int transfers = 0;

    for (int k = 0; k < 3; k++)
    {
        uint32_t seed_ab = (uint32_t)(0x10 + k);
        uint32_t seed_ba = (uint32_t)(0x20 + k);
        T_ASSERT_TRUE(mesh_start(0, 1, seed_ab, 8000 + (uint64_t)k * 4000), "a->b start");
        T_ASSERT_TRUE(mesh_start(1, 0, seed_ba, 9000 + (uint64_t)k * 3000), "b->a start");
        transfers += 2;
    }

    T_ASSERT_TRUE(mesh_run(transfers * 2, 20000), "all bidirectional transfers ended");
    bool ok = false;
    int got = mesh_verify(transfers, &ok);
    T_ASSERT_TRUE(ok, "every crossed transfer verified byte-exact");
    T_ASSERT_INT_EQ(got, transfers, "all transfers received");

    mesh_teardown();
    return true;
}

static bool test_multi_peer_mesh(void)
{
    NGCFT_Options opts = { 0.3f, 15.0f, 16 };
    mesh_setup(4, &opts);

    /* Every ordered pair (i != j) exchanges 2 files at once: 24 transfers
     * crossing in all directions simultaneously. */
    int transfers = 0;

    for (int i = 0; i < 4; i++)
    {
        for (int j = 0; j < 4; j++)
        {
            if (i == j)
            {
                continue;
            }

            for (int k = 0; k < 2; k++)
            {
                uint32_t seed = (uint32_t)((i * 16 + j * 4 + k + 1) & 0xff);
                uint64_t size = 6000 + (uint64_t)(i + j + k) * 1500;
                T_ASSERT_TRUE(mesh_start(i, j, seed, size), "mesh start");
                transfers++;
            }
        }
    }

    T_ASSERT_INT_EQ(transfers, 24, "24 crossed transfers started");
    T_ASSERT_TRUE(mesh_run(transfers * 2, 30000), "all mesh transfers ended");
    bool ok = false;
    int got = mesh_verify(transfers, &ok);
    T_ASSERT_TRUE(ok, "every mesh transfer verified byte-exact");
    T_ASSERT_INT_EQ(got, transfers, "all 24 received");

    mesh_teardown();
    return true;
}

static bool test_mesh_with_loss(void)
{
    NGCFT_Options opts = { 0.3f, 20.0f, 16 };
    mesh_setup(3, &opts);
    g_mesh_loss = 15;   /* 15% of lossy DATA dropped; retransmit must cope */

    int transfers = 0;

    for (int i = 0; i < 3; i++)
    {
        for (int j = 0; j < 3; j++)
        {
            if (i == j)
            {
                continue;
            }

            for (int k = 0; k < 2; k++)
            {
                uint32_t seed = (uint32_t)((i * 9 + j * 3 + k + 1) & 0xff);
                uint64_t size = 7000 + (uint64_t)(i + j + k) * 2000;
                T_ASSERT_TRUE(mesh_start(i, j, seed, size), "lossy mesh start");
                transfers++;
            }
        }
    }

    T_ASSERT_INT_EQ(transfers, 12, "12 crossed transfers started");
    T_ASSERT_TRUE(mesh_run(transfers * 2, 40000), "lossy mesh transfers ended");
    bool ok = false;
    int got = mesh_verify(transfers, &ok);
    T_ASSERT_TRUE(ok, "lossy mesh verified byte-exact despite drops");
    T_ASSERT_INT_EQ(got, transfers, "all 12 received under loss");

    mesh_teardown();
    return true;
}

int main(void)
{
    TEST_SUITE("ngcft mesh / many peers, crossed parallel transfers");
    RUN_TEST(test_bidirectional_crossed);
    RUN_TEST(test_multi_peer_mesh);
    RUN_TEST(test_mesh_with_loss);
    SUITE_END();

    return test_summary("ngcft mesh");
}
