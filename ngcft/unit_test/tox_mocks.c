/*
 * tox_mocks.c - a tiny, deterministic mock of the four fork tox calls
 * that ngcft actually uses:
 *
 *   tox_group_send_custom_private_packet
 *   tox_group_get_chat_id
 *   tox_group_peer_get_public_key
 *   tox_group_peer_get_connection_status
 *
 * Modelled on ngc_ppeerlist/unit_test/tox_mocks.c: the tox functions are
 * weak so a test can override any of them, and a few mock_* controls let
 * tests shape the network (loss / reorder / duplicates / blackhole) and
 * the identities behind a slot (identity epoch, peer/group presence).
 *
 * Delivery is an explicit pump: sends enqueue packets, mock_pump() moves
 * them to the paired Tox and invokes its delivery callback (which the
 * test wires to ngcft_feed). No background thread, so tests are fast and
 * reproducible. All mock state is guarded by one mutex; delivery happens
 * WITHOUT that mutex so callbacks may re-enter the API.
 */
#include "../../toxcore/tox.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* The fork's custom-private-packet callback shape. */
typedef void mock_delivery_cb(Tox *tox, uint32_t group_number, uint32_t peer_id,
                              const uint8_t *data, size_t length, void *user_data);

struct Tox
{
    void *user_data;
    uint8_t pk[TOX_PUBLIC_KEY_SIZE];   /* this instance's stable identity */
    struct Tox *peer;                  /* the other end of the wire */
    mock_delivery_cb *delivery;        /* test wires this to ngcft_feed */
    void *delivery_ud;
};

typedef struct MockPacket
{
    struct Tox *dest;
    uint32_t group_number;
    uint32_t peer_id;
    uint8_t *data;
    size_t length;
    bool lossless;
    struct MockPacket *next;
} MockPacket;

static pthread_mutex_t g_mock_lock = PTHREAD_MUTEX_INITIALIZER;
static MockPacket *g_outbox_head = NULL;
static MockPacket *g_outbox_tail = NULL;

/* Network knobs (percentages 0..100). */
static int  g_loss_pct = 0;
static int  g_reorder_pct = 0;
static int  g_dup_pct = 0;
static bool g_blackhole = false;

/* Identity / presence knobs. */
static atomic_uint_fast8_t g_identity_epoch = 0;
static bool g_group_present = true;
static bool g_peer_present = true;
static Tox_Connection g_connection = TOX_CONNECTION_UDP;

/* Small deterministic PRNG so a given test run is reproducible. It has
 * its own lock because several threads may pump at once (threading test). */
static uint64_t g_rng = 0x123456789abcdefULL;
static pthread_mutex_t g_rng_lock = PTHREAD_MUTEX_INITIALIZER;

static int mock_rand100(void)
{
    pthread_mutex_lock(&g_rng_lock);
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    int r = (int)(g_rng % 100u);
    pthread_mutex_unlock(&g_rng_lock);
    return r;
}

/* ------------------------------------------------------------------ */
/* Control API used by the tests                                       */
/* ------------------------------------------------------------------ */

Tox *mock_tox_new(void *user_data)
{
    Tox *tox = (Tox *)calloc(1, sizeof(Tox));

    if (tox == NULL)
    {
        return NULL;
    }

    tox->user_data = user_data;

    static uint8_t counter = 0;
    counter++;

    for (int i = 0; i < TOX_PUBLIC_KEY_SIZE; i++)
    {
        tox->pk[i] = (uint8_t)(counter * 31u + (unsigned)i + 7u);
    }

    return tox;
}

void mock_tox_kill(Tox *tox)
{
    free(tox);
}

void mock_pair(Tox *a, Tox *b)
{
    a->peer = b;
    b->peer = a;
}

void mock_set_delivery(Tox *tox, mock_delivery_cb *cb, void *user_data)
{
    tox->delivery = cb;
    tox->delivery_ud = user_data;
}

void mock_net_blackhole(bool on)
{
    pthread_mutex_lock(&g_mock_lock);
    g_blackhole = on;
    pthread_mutex_unlock(&g_mock_lock);
}

void mock_net_loss(int pct)
{
    pthread_mutex_lock(&g_mock_lock);
    g_loss_pct = pct;
    pthread_mutex_unlock(&g_mock_lock);
}

void mock_net_reorder(int pct)
{
    pthread_mutex_lock(&g_mock_lock);
    g_reorder_pct = pct;
    pthread_mutex_unlock(&g_mock_lock);
}

void mock_net_dup(int pct)
{
    pthread_mutex_lock(&g_mock_lock);
    g_dup_pct = pct;
    pthread_mutex_unlock(&g_mock_lock);
}

void mock_set_identity_epoch(uint8_t epoch)
{
    atomic_store(&g_identity_epoch, epoch);
}

void mock_set_group_present(bool present)
{
    pthread_mutex_lock(&g_mock_lock);
    g_group_present = present;
    pthread_mutex_unlock(&g_mock_lock);
}

void mock_set_peer_present(bool present)
{
    pthread_mutex_lock(&g_mock_lock);
    g_peer_present = present;
    pthread_mutex_unlock(&g_mock_lock);
}

void mock_set_connection(Tox_Connection conn)
{
    pthread_mutex_lock(&g_mock_lock);
    g_connection = conn;
    pthread_mutex_unlock(&g_mock_lock);
}

/* Drop everything queued and reset all knobs to their defaults. */
void mock_reset(void)
{
    pthread_mutex_lock(&g_mock_lock);

    MockPacket *p = g_outbox_head;

    while (p != NULL)
    {
        MockPacket *next = p->next;
        free(p->data);
        free(p);
        p = next;
    }

    g_outbox_head = NULL;
    g_outbox_tail = NULL;
    g_loss_pct = 0;
    g_reorder_pct = 0;
    g_dup_pct = 0;
    g_blackhole = false;
    g_group_present = true;
    g_peer_present = true;
    g_connection = TOX_CONNECTION_UDP;
    g_rng = 0x123456789abcdefULL;
    pthread_mutex_unlock(&g_mock_lock);

    atomic_store(&g_identity_epoch, 0);
}

/* Deliver queued packets to their destination's callback. Returns the
 * number of packets actually delivered. Loss drops lossy packets, dup
 * repeats some, reorder swaps neighbours - all before delivery. */
int mock_pump(void)
{
    pthread_mutex_lock(&g_mock_lock);

    MockPacket *list = g_outbox_head;
    g_outbox_head = NULL;
    g_outbox_tail = NULL;

    bool blackhole = g_blackhole;
    int loss = g_loss_pct;
    int reorder = g_reorder_pct;
    int dup = g_dup_pct;

    pthread_mutex_unlock(&g_mock_lock);

    if (blackhole)
    {
        /* Swallow everything. */
        while (list != NULL)
        {
            MockPacket *next = list->next;
            free(list->data);
            free(list);
            list = next;
        }

        return 0;
    }

    /* Reorder: occasionally swap a packet with its neighbour. */
    if (reorder > 0)
    {
        MockPacket **pp = &list;

        while (*pp != NULL && (*pp)->next != NULL)
        {
            if (mock_rand100() < reorder)
            {
                MockPacket *a = *pp;
                MockPacket *b = a->next;
                a->next = b->next;
                b->next = a;
                *pp = b;
            }

            pp = &(*pp)->next;
        }
    }

    int delivered = 0;
    MockPacket *p = list;

    while (p != NULL)
    {
        MockPacket *next = p->next;

        bool drop = (!p->lossless && loss > 0 && mock_rand100() < loss);

        if (!drop && p->dest != NULL && p->dest->delivery != NULL)
        {
            int times = (dup > 0 && mock_rand100() < dup) ? 2 : 1;

            for (int t = 0; t < times; t++)
            {
                p->dest->delivery(p->dest, p->group_number, p->peer_id,
                                  p->data, p->length, p->dest->delivery_ud);
                delivered++;
            }
        }

        free(p->data);
        free(p);
        p = next;
    }

    return delivered;
}

/* ------------------------------------------------------------------ */
/* Weak mock implementations of the fork tox API                       */
/* ------------------------------------------------------------------ */

__attribute__((weak))
bool tox_group_send_custom_private_packet(const Tox *tox, uint32_t group_number,
        uint32_t peer_id, bool lossless, const uint8_t *data, size_t length,
        Tox_Err_Group_Send_Custom_Private_Packet *error)
{
    if (error != NULL)
    {
        *error = TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_OK;
    }

    if (tox == NULL || data == NULL)
    {
        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_FAIL_SEND;
        }

        return false;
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

    pthread_mutex_lock(&g_mock_lock);

    if (!g_group_present)
    {
        pthread_mutex_unlock(&g_mock_lock);

        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_GROUP_NOT_FOUND;
        }

        return false;
    }

    if (!g_peer_present)
    {
        pthread_mutex_unlock(&g_mock_lock);

        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_PEER_NOT_FOUND;
        }

        return false;
    }

    if (g_connection == TOX_CONNECTION_NONE)
    {
        pthread_mutex_unlock(&g_mock_lock);

        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_DISCONNECTED;
        }

        return false;
    }

    Tox *dest = tox->peer;

    if (dest == NULL)
    {
        pthread_mutex_unlock(&g_mock_lock);

        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_FAIL_SEND;
        }

        return false;
    }

    MockPacket *p = (MockPacket *)calloc(1, sizeof(MockPacket));

    if (p == NULL)
    {
        pthread_mutex_unlock(&g_mock_lock);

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
        pthread_mutex_unlock(&g_mock_lock);

        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_FAIL_SEND;
        }

        return false;
    }

    memcpy(p->data, data, length);
    p->length = length;
    p->dest = dest;
    p->group_number = group_number;
    p->peer_id = peer_id;
    p->lossless = lossless;
    p->next = NULL;

    if (g_outbox_tail != NULL)
    {
        g_outbox_tail->next = p;
    }
    else
    {
        g_outbox_head = p;
    }

    g_outbox_tail = p;

    pthread_mutex_unlock(&g_mock_lock);
    return true;
}

__attribute__((weak))
bool tox_group_get_chat_id(const Tox *tox, uint32_t group_number,
                           uint8_t *chat_id, Tox_Err_Group_State_Queries *error)
{
    (void)tox;

    pthread_mutex_lock(&g_mock_lock);
    bool present = g_group_present;
    pthread_mutex_unlock(&g_mock_lock);

    if (!present || chat_id == NULL)
    {
        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_STATE_QUERIES_GROUP_NOT_FOUND;
        }

        return false;
    }

    uint8_t epoch = (uint8_t)atomic_load(&g_identity_epoch);

    for (int i = 0; i < TOX_GROUP_CHAT_ID_SIZE; i++)
    {
        chat_id[i] = (uint8_t)((uint8_t)(group_number + (uint32_t)i + 1u) ^ epoch);
    }

    if (error != NULL)
    {
        *error = TOX_ERR_GROUP_STATE_QUERIES_OK;
    }

    return true;
}

__attribute__((weak))
bool tox_group_peer_get_public_key(const Tox *tox, uint32_t group_number,
                                   uint32_t peer_id, uint8_t *public_key,
                                   Tox_Err_Group_Peer_Query *error)
{
    (void)group_number;

    pthread_mutex_lock(&g_mock_lock);
    bool group_ok = g_group_present;
    bool peer_ok = g_peer_present;
    pthread_mutex_unlock(&g_mock_lock);

    if (!group_ok)
    {
        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_PEER_QUERY_GROUP_NOT_FOUND;
        }

        return false;
    }

    if (!peer_ok || peer_id != 1 || tox == NULL || tox->peer == NULL
            || public_key == NULL)
    {
        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_PEER_QUERY_PEER_NOT_FOUND;
        }

        return false;
    }

    uint8_t epoch = (uint8_t)atomic_load(&g_identity_epoch);

    for (int i = 0; i < TOX_PUBLIC_KEY_SIZE; i++)
    {
        public_key[i] = tox->peer->pk[i] ^ epoch;
    }

    if (error != NULL)
    {
        *error = TOX_ERR_GROUP_PEER_QUERY_OK;
    }

    return true;
}

__attribute__((weak))
Tox_Connection tox_group_peer_get_connection_status(const Tox *tox,
        uint32_t group_number, uint32_t peer_id, Tox_Err_Group_Peer_Query *error)
{
    (void)tox;
    (void)group_number;

    pthread_mutex_lock(&g_mock_lock);
    bool group_ok = g_group_present;
    bool peer_ok = g_peer_present;
    Tox_Connection conn = g_connection;
    pthread_mutex_unlock(&g_mock_lock);

    if (!group_ok)
    {
        if (error != NULL)
        {
            *error = TOX_ERR_GROUP_PEER_QUERY_GROUP_NOT_FOUND;
        }

        return TOX_CONNECTION_NONE;
    }

    if (!peer_ok || peer_id != 1)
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

    return conn;
}
