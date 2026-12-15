/*
 * tox_mocks.c - a small fake of Tox for the unit tests of ngcft.
 *
 * There are up to MOCK_MAX_NODES Tox instances and MOCK_MAX_GROUPS groups.
 * The time is fake too, so a test can let 5 minutes pass at once. Everything
 * is deterministic: the same test always does the same.
 *
 * It behaves like the real Tox in the points that are difficult:
 *  - group numbers and peer ids can be given to somebody else later
 *  - when a peer loses its network, it still looks connected for 58 seconds
 *  - lossless packets that were sent in this time are lost, if the peer does
 *    not come back in time
 */
#include "tox_mocks.h"

#include <pthread.h>
#include <sodium.h>
#include <stdlib.h>
#include <string.h>

#define MOCK_MAX_NUMBER 64                /* highest group number and peer id */
#define MOCK_PEER_TIMEOUT 58000           /* ms, like GC_CONFIRMED_PEER_TIMEOUT */

struct Tox
{
    int index;
    bool is_online;                       /* does it have a network? */
    bool is_frozen;                       /* the system has stopped the app */
    uint64_t offline_since;

    mock_packet_cb *callback;
    void *callback_data;

    /* For each group: is it a member, and which numbers does it use? */
    bool is_member[MOCK_MAX_GROUPS];
    uint8_t key[MOCK_MAX_GROUPS][32];
    Tox_Group_Role role[MOCK_MAX_GROUPS];
    uint32_t group_number[MOCK_MAX_GROUPS];
    uint32_t peer_id[MOCK_MAX_GROUPS][MOCK_MAX_NODES];
};

typedef struct Mock_Packet
{
    struct Mock_Packet *next;
    uint64_t time;                        /* when it arrives */
    int from;
    int to;
    int group;
    bool is_lossless;
    bool is_waiting;                      /* lossless, and the receiver is offline */
    size_t length;
    uint8_t data[1400];
} Mock_Packet;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static Tox *g_nodes[MOCK_MAX_NODES];
static Mock_Packet *g_packets;
static uint64_t g_time = 1000000;
static uint64_t g_random = 88172645463325252ULL;
static uint32_t g_loss;                   /* lost lossy packets, in percent */
static uint64_t g_delay;                  /* ms */
static uint64_t g_jitter;                 /* ms, only for lossy packets */
static bool g_fail_sends;
static uint32_t g_sent[256];
static mock_spy_cb *g_spy;

/* ---------------- control functions for the tests ---------------- */

uint64_t ngcft_test_clock_ms(void)
{
    pthread_mutex_lock(&g_lock);
    uint64_t time = g_time;
    pthread_mutex_unlock(&g_lock);
    return time;
}

static uint32_t random_locked(uint32_t limit)
{
    g_random ^= g_random << 13;
    g_random ^= g_random >> 7;
    g_random ^= g_random << 17;
    return (uint32_t)((g_random >> 16) % limit);
}

uint32_t mock_random(uint32_t limit)
{
    pthread_mutex_lock(&g_lock);
    uint32_t value = random_locked(limit);
    pthread_mutex_unlock(&g_lock);
    return value;
}

void mock_seed(uint64_t seed)
{
    g_random = seed * 2654435761ULL + 88172645463325252ULL;
}

void mock_net(uint32_t loss_percent, uint64_t delay_ms, uint64_t jitter_ms)
{
    g_loss = loss_percent;
    g_delay = delay_ms;
    g_jitter = jitter_ms;
}

void mock_fail_sends(bool fail)
{
    g_fail_sends = fail;
}

uint32_t mock_sent(uint8_t packet_id)
{
    return g_sent[packet_id];
}

void mock_set_spy(mock_spy_cb *spy)
{
    g_spy = spy;
}

void mock_group_id(int group, uint8_t *group_id)
{
    memset(group_id, 0x10 + group, 32);
    group_id[31] = 0x99;
}

void mock_new_key(Tox *tox, int group)
{
    static uint8_t counter = 0;
    counter++;
    memset(tox->key[group], 0x40 + tox->index, 32);
    tox->key[group][0] = counter;
    tox->key[group][31] = (uint8_t)group;
}

void mock_join(Tox *tox, int group)
{
    tox->is_member[group] = true;
    tox->role[group] = TOX_GROUP_ROLE_USER;
    mock_new_key(tox, group);
}

void mock_rejoin(Tox *tox, int group)
{
    tox->is_member[group] = true;
}

void mock_leave(Tox *tox, int group)
{
    tox->is_member[group] = false;
}

void mock_set_role(Tox *tox, int group, Tox_Group_Role role)
{
    tox->role[group] = role;
}

void mock_key(const Tox *tox, int group, uint8_t *key)
{
    memcpy(key, tox->key[group], 32);
}

void mock_set_group_number(Tox *tox, int group, uint32_t number)
{
    tox->group_number[group] = number;
}

void mock_set_peer_id(Tox *tox, int group, const Tox *peer, uint32_t peer_id)
{
    tox->peer_id[group][peer->index] = peer_id;
}

uint32_t mock_get_peer_id(const Tox *tox, int group, const Tox *peer)
{
    return tox->peer_id[group][peer->index];
}

/* Lossless packets to and from a peer that was offline for too long are gone. */
static void drop_packets_locked(int node)
{
    Mock_Packet **place = &g_packets;

    while (*place != NULL)
    {
        Mock_Packet *packet = *place;

        if (packet->from == node || packet->to == node)
        {
            *place = packet->next;
            free(packet);
        }
        else
        {
            place = &packet->next;
        }
    }
}

static bool is_reachable(const Tox *tox)
{
    return tox->is_online && !tox->is_frozen;
}

static void set_reachable(Tox *tox, bool online, bool frozen)
{
    pthread_mutex_lock(&g_lock);
    bool before = is_reachable(tox);
    tox->is_online = online;
    tox->is_frozen = frozen;
    bool after = is_reachable(tox);

    if (before && !after)
    {
        tox->offline_since = g_time;
    }

    if (!before && after && g_time - tox->offline_since > MOCK_PEER_TIMEOUT)
    {
        drop_packets_locked(tox->index);
    }

    pthread_mutex_unlock(&g_lock);
}

void mock_set_online(Tox *tox, bool online)
{
    set_reachable(tox, online, tox->is_frozen);
}

void mock_set_frozen(Tox *tox, bool frozen)
{
    set_reachable(tox, tox->is_online, frozen);
}

bool mock_is_frozen(const Tox *tox)
{
    return tox->is_frozen;
}

/* The app was restarted: Tox makes a new connection, waiting packets are lost. */
void mock_restart(Tox *tox)
{
    pthread_mutex_lock(&g_lock);
    drop_packets_locked(tox->index);
    pthread_mutex_unlock(&g_lock);
}

Tox *mock_tox_new(void)
{
    Tox *tox = (Tox *)calloc(1, sizeof(Tox));

    if (tox == NULL || sodium_init() < 0)
    {
        abort();
    }

    tox->index = 0;

    while (g_nodes[tox->index] != NULL)
    {
        tox->index++;
    }

    g_nodes[tox->index] = tox;
    tox->is_online = true;

    for (int group = 0; group < MOCK_MAX_GROUPS; group++)
    {
        tox->group_number[group] = (uint32_t)group;

        for (int node = 0; node < MOCK_MAX_NODES; node++)
        {
            tox->peer_id[group][node] = (uint32_t)(node + 1);
        }
    }

    mock_join(tox, 0);
    return tox;
}

void mock_tox_kill(Tox *tox)
{
    mock_restart(tox);
    g_nodes[tox->index] = NULL;
    free(tox);
}

void mock_set_callback(Tox *tox, mock_packet_cb *callback, void *user_data)
{
    tox->callback = callback;
    tox->callback_data = user_data;
}

/* Take out the next packet that has arrived, in the order of the time. */
static Mock_Packet *next_packet_locked(void)
{
    Mock_Packet **best = NULL;

    for (Mock_Packet **place = &g_packets; *place != NULL; place = &(*place)->next)
    {
        Mock_Packet *packet = *place;
        const Tox *to = g_nodes[packet->to];
        const Tox *from = g_nodes[packet->from];

        if (packet->time > g_time)
        {
            continue;
        }

        if (!is_reachable(to) || !is_reachable(from))
        {
            packet->is_waiting = true;
            continue;
        }

        if (best == NULL || packet->time < (*best)->time)
        {
            best = place;
        }
    }

    if (best == NULL)
    {
        return NULL;
    }

    Mock_Packet *packet = *best;
    *best = packet->next;
    return packet;
}

void mock_deliver(void)
{
    while (true)
    {
        pthread_mutex_lock(&g_lock);
        Mock_Packet *packet = next_packet_locked();

        if (packet == NULL)
        {
            pthread_mutex_unlock(&g_lock);
            return;
        }

        Tox *to = g_nodes[packet->to];
        bool is_lost = packet->is_waiting && !packet->is_lossless;
        uint32_t group_number = to->group_number[packet->group];
        uint32_t peer_id = to->peer_id[packet->group][packet->from];
        bool is_member = to->is_member[packet->group]
                         && g_nodes[packet->from]->is_member[packet->group];
        mock_packet_cb *callback = to->callback;
        void *user_data = to->callback_data;
        pthread_mutex_unlock(&g_lock);

        if (!is_lost && is_member && callback != NULL)
        {
            callback(to, group_number, peer_id, packet->data, packet->length, user_data);
        }

        free(packet);
    }
}

void mock_advance(uint64_t ms)
{
    pthread_mutex_lock(&g_lock);
    g_time += ms;
    pthread_mutex_unlock(&g_lock);
}

/* ---------------- the functions of Tox that ngcft uses ---------------- */

static int find_group_locked(const Tox *tox, uint32_t group_number)
{
    for (int group = 0; group < MOCK_MAX_GROUPS; group++)
    {
        if (tox->is_member[group] && tox->group_number[group] == group_number)
        {
            return group;
        }
    }

    return -1;
}

static int find_peer_locked(const Tox *tox, int group, uint32_t peer_id)
{
    for (int node = 0; node < MOCK_MAX_NODES; node++)
    {
        if (node != tox->index && g_nodes[node] != NULL && g_nodes[node]->is_member[group]
            && tox->peer_id[group][node] == peer_id)
        {
            return node;
        }
    }

    return -1;
}

uint32_t tox_group_by_chat_id(const Tox *tox, const uint8_t *chat_id,
                              Tox_Err_Group_State_Queries *error)
{
    pthread_mutex_lock(&g_lock);
    *error = TOX_ERR_GROUP_STATE_QUERIES_GROUP_NOT_FOUND;
    uint32_t number = UINT32_MAX;

    for (int group = 0; group < MOCK_MAX_GROUPS; group++)
    {
        uint8_t id[32];
        mock_group_id(group, id);

        if (tox->is_member[group] && memcmp(id, chat_id, 32) == 0)
        {
            *error = TOX_ERR_GROUP_STATE_QUERIES_OK;
            number = tox->group_number[group];
        }
    }

    pthread_mutex_unlock(&g_lock);
    return number;
}

bool tox_group_get_chat_id(const Tox *tox, uint32_t group_number, uint8_t *chat_id,
                           Tox_Err_Group_State_Queries *error)
{
    pthread_mutex_lock(&g_lock);
    int group = find_group_locked(tox, group_number);
    pthread_mutex_unlock(&g_lock);

    if (group < 0)
    {
        *error = TOX_ERR_GROUP_STATE_QUERIES_GROUP_NOT_FOUND;
        return false;
    }

    *error = TOX_ERR_GROUP_STATE_QUERIES_OK;
    mock_group_id(group, chat_id);
    return true;
}

bool tox_group_self_get_public_key(const Tox *tox, uint32_t group_number, uint8_t *public_key,
                                   Tox_Err_Group_Self_Query *error)
{
    pthread_mutex_lock(&g_lock);
    int group = find_group_locked(tox, group_number);
    *error = TOX_ERR_GROUP_SELF_QUERY_GROUP_NOT_FOUND;

    if (group >= 0)
    {
        *error = TOX_ERR_GROUP_SELF_QUERY_OK;
        memcpy(public_key, tox->key[group], 32);
    }

    pthread_mutex_unlock(&g_lock);
    return group >= 0;
}

Tox_Group_Role tox_group_self_get_role(const Tox *tox, uint32_t group_number,
                                       Tox_Err_Group_Self_Query *error)
{
    pthread_mutex_lock(&g_lock);
    int group = find_group_locked(tox, group_number);
    Tox_Group_Role role = TOX_GROUP_ROLE_USER;
    *error = TOX_ERR_GROUP_SELF_QUERY_GROUP_NOT_FOUND;

    if (group >= 0)
    {
        *error = TOX_ERR_GROUP_SELF_QUERY_OK;
        role = tox->role[group];
    }

    pthread_mutex_unlock(&g_lock);
    return role;
}

uint32_t tox_group_peer_by_public_key(const Tox *tox, uint32_t group_number,
                                      const uint8_t *public_key, Tox_Err_Group_Peer_Query *error)
{
    pthread_mutex_lock(&g_lock);
    int group = find_group_locked(tox, group_number);
    uint32_t peer_id = UINT32_MAX;
    *error = TOX_ERR_GROUP_PEER_QUERY_PEER_NOT_FOUND;

    for (int node = 0; group >= 0 && node < MOCK_MAX_NODES; node++)
    {
        if (node != tox->index && g_nodes[node] != NULL && g_nodes[node]->is_member[group]
            && memcmp(g_nodes[node]->key[group], public_key, 32) == 0)
        {
            *error = TOX_ERR_GROUP_PEER_QUERY_OK;
            peer_id = tox->peer_id[group][node];
        }
    }

    pthread_mutex_unlock(&g_lock);
    return peer_id;
}

/* Returns the node, or -1. Sets the error. */
static int query_peer_locked(const Tox *tox, uint32_t group_number, uint32_t peer_id, int *group,
                             Tox_Err_Group_Peer_Query *error)
{
    *group = find_group_locked(tox, group_number);
    int node = -1;

    if (*group >= 0)
    {
        node = find_peer_locked(tox, *group, peer_id);
    }

    *error = node >= 0 ? TOX_ERR_GROUP_PEER_QUERY_OK : TOX_ERR_GROUP_PEER_QUERY_PEER_NOT_FOUND;
    return node;
}

bool tox_group_peer_get_public_key(const Tox *tox, uint32_t group_number, uint32_t peer_id,
                                   uint8_t *public_key, Tox_Err_Group_Peer_Query *error)
{
    pthread_mutex_lock(&g_lock);
    int group;
    int node = query_peer_locked(tox, group_number, peer_id, &group, error);

    if (node >= 0)
    {
        memcpy(public_key, g_nodes[node]->key[group], 32);
    }

    pthread_mutex_unlock(&g_lock);
    return node >= 0;
}

Tox_Group_Role tox_group_peer_get_role(const Tox *tox, uint32_t group_number, uint32_t peer_id,
                                       Tox_Err_Group_Peer_Query *error)
{
    pthread_mutex_lock(&g_lock);
    int group;
    int node = query_peer_locked(tox, group_number, peer_id, &group, error);
    Tox_Group_Role role = TOX_GROUP_ROLE_USER;

    if (node >= 0)
    {
        role = g_nodes[node]->role[group];
    }

    pthread_mutex_unlock(&g_lock);
    return role;
}

/* After 58 seconds without packets, Tox notices that a peer is gone. */
static bool looks_offline_locked(const Tox *tox)
{
    return !is_reachable(tox) && g_time - tox->offline_since > MOCK_PEER_TIMEOUT;
}

Tox_Connection tox_group_peer_get_connection_status(const Tox *tox, uint32_t group_number,
        uint32_t peer_id, Tox_Err_Group_Peer_Query *error)
{
    pthread_mutex_lock(&g_lock);
    int group;
    int node = query_peer_locked(tox, group_number, peer_id, &group, error);
    Tox_Connection connection = TOX_CONNECTION_NONE;

    if (node >= 0 && !looks_offline_locked(g_nodes[node]) && !looks_offline_locked(tox))
    {
        connection = TOX_CONNECTION_UDP;
    }

    pthread_mutex_unlock(&g_lock);
    return connection;
}

bool tox_group_send_custom_private_packet(const Tox *tox, uint32_t group_number, uint32_t peer_id,
        bool lossless, const uint8_t *data, size_t length,
        Tox_Err_Group_Send_Custom_Private_Packet *error)
{
    size_t max_length = lossless ? TOX_MAX_CUSTOM_PACKET_SIZE : 1372;
    pthread_mutex_lock(&g_lock);
    int group = find_group_locked(tox, group_number);
    int node = group >= 0 ? find_peer_locked(tox, group, peer_id) : -1;

    if (node < 0 || length == 0 || length > max_length || g_fail_sends
        || tox->role[group] == TOX_GROUP_ROLE_OBSERVER)
    {
        *error = TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_FAIL_SEND;
        pthread_mutex_unlock(&g_lock);
        return false;
    }

    *error = TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_OK;
    g_sent[data[0]]++;
    mock_spy_cb *spy = g_spy;
    bool is_lost = !lossless && random_locked(100) < g_loss;

    if (!is_lost)
    {
        Mock_Packet *packet = (Mock_Packet *)calloc(1, sizeof(Mock_Packet));

        if (packet == NULL)
        {
            abort();
        }

        packet->time = g_time + g_delay;

        if (!lossless && g_jitter > 0)
        {
            packet->time += random_locked((uint32_t)g_jitter);
        }

        packet->from = tox->index;
        packet->to = node;
        packet->group = group;
        packet->is_lossless = lossless;
        packet->length = length;
        memcpy(packet->data, data, length);

        Mock_Packet **place = &g_packets;

        while (*place != NULL)
        {
            place = &(*place)->next;
        }

        *place = packet;
    }

    pthread_mutex_unlock(&g_lock);

    if (spy != NULL)
    {
        spy(tox, data, length, lossless);
    }

    return true;
}

bool tox_hash(uint8_t *hash, const uint8_t *data, size_t length)
{
    return crypto_hash_sha256(hash, data, length) == 0;
}
