/*
 * ngcft_custom_test.h - the common part of all ngcft custom tests (04xxx).
 *
 * It starts 2 or 3 real Tox clients in this process. They find each other with
 * LAN discovery and are friends. Then they join NGC groups. Each client has an
 * NGCFT and keeps its files in memory.
 *
 * Exit code 0 = passed, all others = failed. The log goes to stdout.
 */
#ifndef NGCFT_CUSTOM_TEST_H
#define NGCFT_CUSTOM_TEST_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <tox/tox.h>
#include <tox/ngcft.h>

#define MAX_CLIENTS 3
#define MAX_FILES 2000
#define MAX_SIZE 100000000
#define PING_PACKET 0x01         /* not a packet of ngcft */

/* One transfer, as a client sees it. */
typedef struct File
{
    uint8_t ids[4][32];          /* group_id, sender_key, receiver_key, file_id */
    uint8_t *bytes;
    uint64_t size;
    bool can_read;
    char filename[256];
    uint64_t written;
    int offers;
    int requests;
    int writes;
    int ended;
    NGCFT_End_Reason reason;
} File;

typedef struct Client
{
    int number;                  /* 1, 2, 3 */
    Tox *tox;
    NGCFT *ft;
    bool is_stopped;             /* this client does nothing, like a sleeping phone */
    bool accept;                 /* what to answer to an offer */
    bool join_invites;
    uint32_t last_group;         /* the group that it has joined last */
    int joined;                  /* how many groups it has joined */
    int pings;                   /* how many pings it has received */
    File files[MAX_FILES];
    int file_count;
} Client;

/* The 4 IDs of a transfer. */
typedef struct Ids
{
    Client *from;
    Client *to;
    uint8_t ids[4][32];
} Ids;

static Client g_clients[MAX_CLIENTS];
static int g_client_count = 0;
static uint64_t g_start_time = 0;

/* ---------------- small helpers ---------------- */

static uint64_t now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

#define LOG(...) \
    do \
    { \
        printf("[%7.2fs] ", (double)(now_ms() - g_start_time) / 1000.0); \
        printf(__VA_ARGS__); \
        printf("\n"); \
        fflush(stdout); \
    } while (0)

/* Stop the whole test if something is wrong. */
#define CHECK(condition, text) \
    do \
    { \
        if (!(condition)) \
        { \
            LOG("FAILED in line %d: %s", __LINE__, text); \
            exit(1); \
        } \
        LOG("ok: %s", text); \
    } while (0)

static uint8_t file_byte(uint32_t seed, uint64_t position)
{
    return (uint8_t)(((position * 2654435761u) >> 11) ^ (position * 7 + seed * 13 + 11));
}

/* ---------------- files ---------------- */

static File *find_file(Client *client, const uint8_t *group_id, const uint8_t *sender_key,
                       const uint8_t *receiver_key, const uint8_t *file_id)
{
    const uint8_t *ids[4] = { group_id, sender_key, receiver_key, file_id };

    for (int i = 0; i < client->file_count; i++)
    {
        bool is_same = true;

        for (int k = 0; k < 4; k++)
        {
            is_same = is_same && memcmp(client->files[i].ids[k], ids[k], 32) == 0;
        }

        if (is_same)
        {
            return &client->files[i];
        }
    }

    if (client->file_count >= MAX_FILES)
    {
        LOG("FAILED: too many files");
        exit(1);
    }

    File *file = &client->files[client->file_count];
    client->file_count++;
    memset(file, 0, sizeof(File));

    for (int k = 0; k < 4; k++)
    {
        memcpy(file->ids[k], ids[k], 32);
    }

    return file;
}

static File *from_file(const Ids *t)
{
    return find_file(t->from, t->ids[0], t->ids[1], t->ids[2], t->ids[3]);
}

static File *to_file(const Ids *t)
{
    return find_file(t->to, t->ids[0], t->ids[1], t->ids[2], t->ids[3]);
}

/* ---------------- callbacks of ngcft ---------------- */

static void on_offer(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                     const uint8_t *receiver_key, const uint8_t *file_id, uint32_t kind,
                     uint64_t file_size, const uint8_t *filename, size_t filename_length,
                     void *user_data)
{
    Client *client = (Client *)user_data;
    File *file = find_file(client, group_id, sender_key, receiver_key, file_id);
    (void)tox;
    file->offers++;

    if (file_size > MAX_SIZE)
    {
        /* The peer can write any number here. Always check it. */
        ngcft_answer(client->ft, group_id, sender_key, receiver_key, file_id, false);
        return;
    }

    LOG("[%d] on_offer: kind %u, %llu bytes, name '%s'", client->number, kind,
        (unsigned long long)file_size, (const char *)filename);
    file->size = file_size;
    file->written = 0;
    memcpy(file->filename, filename, filename_length + 1);
    free(file->bytes);
    file->bytes = (uint8_t *)calloc(1, (size_t)file_size + 1);

    if (file->bytes == NULL
        || !ngcft_answer(client->ft, group_id, sender_key, receiver_key, file_id, client->accept))
    {
        LOG("FAILED: can not answer the offer");
        exit(1);
    }
}

static bool on_request(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                       const uint8_t *receiver_key, const uint8_t *file_id, void *user_data)
{
    Client *client = (Client *)user_data;
    File *file = find_file(client, group_id, sender_key, receiver_key, file_id);
    (void)tox;
    LOG("[%d] on_request: I have this file: %s", client->number, file->can_read ? "yes" : "no");
    file->requests++;

    if (!file->can_read)
    {
        return false;
    }

    return ngcft_offer(client->ft, group_id, sender_key, receiver_key, file_id, 0, file->size,
                       (const uint8_t *)file->filename, strlen(file->filename));
}

static bool on_read(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                    const uint8_t *receiver_key, const uint8_t *file_id, uint64_t position,
                    uint8_t *data, size_t length, void *user_data)
{
    Client *client = (Client *)user_data;
    const File *file = find_file(client, group_id, sender_key, receiver_key, file_id);
    (void)tox;

    if (!file->can_read || position + length > file->size)
    {
        return false;
    }

    memcpy(data, file->bytes + position, length);
    return true;
}

static bool on_write(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                     const uint8_t *receiver_key, const uint8_t *file_id, uint64_t position,
                     const uint8_t *data, size_t length, void *user_data)
{
    Client *client = (Client *)user_data;
    File *file = find_file(client, group_id, sender_key, receiver_key, file_id);
    (void)tox;

    if (position + length > file->size || (position != file->written && position != 0))
    {
        LOG("FAILED: on_write with a wrong position");
        exit(1);
    }

    memcpy(file->bytes + position, data, length);
    file->written = position + length;
    file->writes++;
    return true;
}

static void on_ended(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                     const uint8_t *receiver_key, const uint8_t *file_id, NGCFT_End_Reason reason,
                     void *user_data)
{
    Client *client = (Client *)user_data;
    File *file = find_file(client, group_id, sender_key, receiver_key, file_id);
    (void)tox;
    file->ended++;
    file->reason = reason;

    if (file->size > 0 || reason != NGCFT_END_REASON_NOT_WANTED)
    {
        LOG("[%d] on_ended: reason %d", client->number, (int)reason);
    }
}

/* ---------------- callbacks of Tox ---------------- */

static void on_group_invite(Tox *tox, uint32_t friend_number, const uint8_t *invite_data,
                            size_t length, const uint8_t *group_name, size_t group_name_length,
                            void *user_data)
{
    Client *client = (Client *)user_data;
    (void)group_name;
    (void)group_name_length;

    if (!client->join_invites)
    {
        return;
    }

    Tox_Err_Group_Invite_Accept error;
    uint32_t group = tox_group_invite_accept(tox, friend_number, invite_data, length,
                     (const uint8_t *)"peer", 4, NULL, 0, &error);
    LOG("[%d] joins group %u, error %d", client->number, group, (int)error);

    if (error == TOX_ERR_GROUP_INVITE_ACCEPT_OK)
    {
        client->last_group = group;
        client->joined++;
    }
}

static void on_private_packet(Tox *tox, uint32_t group_number, uint32_t peer_id,
                              const uint8_t *data, size_t length, void *user_data)
{
    Client *client = (Client *)user_data;

    if (length > 0 && data[0] == PING_PACKET)
    {
        client->pings++;
    }

    ngcft_feed(tox, group_number, peer_id, data, length, client->ft);
}

/* ---------------- clients ---------------- */

static void start_ngcft(Client *client)
{
    client->ft = ngcft_new();

    if (client->ft == NULL)
    {
        LOG("FAILED: ngcft_new");
        exit(1);
    }

    ngcft_set_on_offer_cb(client->ft, on_offer, client);
    ngcft_set_on_request_cb(client->ft, on_request, client);
    ngcft_set_on_read_cb(client->ft, on_read, client);
    ngcft_set_on_write_cb(client->ft, on_write, client);
    ngcft_set_on_ended_cb(client->ft, on_ended, client);
}

/* savedata can be NULL. */
static void start_tox(Client *client, const uint8_t *savedata, size_t length)
{
    struct Tox_Options options;
    tox_options_default(&options);
    options.ipv6_enabled = false;
    options.local_discovery_enabled = true;
    options.hole_punching_enabled = false;
    options.udp_enabled = true;
    options.tcp_port = 0;

    if (savedata != NULL)
    {
        options.savedata_type = TOX_SAVEDATA_TYPE_TOX_SAVE;
        options.savedata_data = savedata;
        options.savedata_length = length;
    }

    Tox_Err_New error;
    client->tox = tox_new(&options, &error);

    if (client->tox == NULL)
    {
        LOG("FAILED: tox_new, error %d", (int)error);
        exit(1);
    }

    tox_callback_group_invite(client->tox, on_group_invite);
    tox_callback_group_custom_private_packet(client->tox, on_private_packet);
}

/* One round of the main loop of all clients. */
static void run_once(void)
{
    for (int i = 0; i < g_client_count; i++)
    {
        Client *client = &g_clients[i];

        if (client->tox != NULL && !client->is_stopped)
        {
            tox_iterate(client->tox, client);
            ngcft_iterate(client->ft, client->tox);
        }
    }

    usleep(10000);
}

static void run_for(uint64_t ms)
{
    uint64_t end = now_ms() + ms;

    while (now_ms() < end)
    {
        run_once();
    }
}

/* Run until the condition is true. The test fails if it takes too long. */
#define WAIT_FOR(condition, seconds, text) \
    do \
    { \
        uint64_t end_time = now_ms() + (uint64_t)(seconds) * 1000; \
        while (!(condition) && now_ms() < end_time) \
        { \
            run_once(); \
        } \
        CHECK(condition, text); \
    } while (0)

static bool all_friends_online(void)
{
    for (int i = 0; i < g_client_count; i++)
    {
        for (uint32_t friend_number = 0; friend_number + 1 < (uint32_t)g_client_count;
                friend_number++)
        {
            Tox_Err_Friend_Query error;

            if (tox_friend_get_connection_status(g_clients[i].tox, friend_number, &error)
                    == TOX_CONNECTION_NONE)
            {
                return false;
            }
        }
    }

    return true;
}

/* Start the clients. Returns false if they do not find each other. */
static bool try_to_start_clients(int count)
{
    g_client_count = count;

    for (int i = 0; i < count; i++)
    {
        Client *client = &g_clients[i];
        memset(client, 0, sizeof(Client));
        client->number = i + 1;
        client->accept = true;
        client->join_invites = true;
        start_tox(client, NULL, 0);
        start_ngcft(client);
    }

    for (int i = 0; i < count; i++)
    {
        for (int k = 0; k < count; k++)
        {
            if (i != k)
            {
                uint8_t key[TOX_PUBLIC_KEY_SIZE];
                Tox_Err_Friend_Add error;
                tox_self_get_public_key(g_clients[k].tox, key);
                tox_friend_add_norequest(g_clients[i].tox, key, &error);
            }
        }
    }

    uint64_t end = now_ms() + 40000;

    while (!all_friends_online() && now_ms() < end)
    {
        run_once();
    }

    return all_friends_online();
}

/* Start the clients and wait until all are online. Sometimes Tox does not
 * connect. This is not what we want to test, so try it again. */
static void start_clients(int count)
{
    g_start_time = now_ms();
    bool is_online = try_to_start_clients(count);

    for (int i = 0; i < 4 && !is_online; i++)
    {
        LOG("Tox does not connect, start again");

        for (int k = 0; k < count; k++)
        {
            ngcft_kill(g_clients[k].ft);
            tox_kill(g_clients[k].tox);
        }

        is_online = try_to_start_clients(count);
    }

    CHECK(is_online, "all clients are online");
}

static void stop_clients(void)
{
    for (int i = 0; i < g_client_count; i++)
    {
        Client *client = &g_clients[i];
        ngcft_kill(client->ft);

        if (client->tox != NULL)
        {
            tox_kill(client->tox);
        }

        for (int k = 0; k < client->file_count; k++)
        {
            free(client->files[k].bytes);
        }
    }

    LOG("PASSED");
}

/* ---------------- groups ---------------- */

static void get_group_id(const Client *client, uint32_t group, uint8_t *group_id)
{
    Tox_Err_Group_State_Queries error;

    if (!tox_group_get_chat_id(client->tox, group, group_id, &error))
    {
        LOG("FAILED: tox_group_get_chat_id, error %d", (int)error);
        exit(1);
    }
}

static void get_own_key(const Client *client, uint32_t group, uint8_t *key)
{
    Tox_Err_Group_Self_Query error;

    if (!tox_group_self_get_public_key(client->tox, group, key, &error))
    {
        LOG("FAILED: tox_group_self_get_public_key, error %d", (int)error);
        exit(1);
    }
}

/* Is this client connected with the other one in this group? */
static bool sees_peer(const Client *client, uint32_t group, const uint8_t *peer_key)
{
    Tox_Err_Group_Peer_Query error;
    uint32_t peer_id = tox_group_peer_by_public_key(client->tox, group, peer_key, &error);

    if (error != TOX_ERR_GROUP_PEER_QUERY_OK)
    {
        return false;
    }

    return tox_group_peer_get_connection_status(client->tox, group, peer_id, &error)
           != TOX_CONNECTION_NONE;
}

/* Client 1 makes a new group. */
static uint32_t make_group(Client *client)
{
    Tox_Err_Group_New error;
    uint32_t group = tox_group_new(client->tox, TOX_GROUP_PRIVACY_STATE_PUBLIC,
                                   (const uint8_t *)"group", 5, (const uint8_t *)"peer", 4,
                                   &error);

    if (error != TOX_ERR_GROUP_NEW_OK)
    {
        LOG("FAILED: tox_group_new, error %d", (int)error);
        exit(1);
    }

    return group;
}

static void send_ping(const Client *client, uint32_t group, const uint8_t *peer_key)
{
    Tox_Err_Group_Peer_Query error;
    Tox_Err_Group_Send_Custom_Private_Packet send_error;
    uint8_t ping = PING_PACKET;
    uint32_t peer_id = tox_group_peer_by_public_key(client->tox, group, peer_key, &error);

    if (error == TOX_ERR_GROUP_PEER_QUERY_OK)
    {
        tox_group_send_custom_private_packet(client->tox, group, peer_id, true, &ping, 1,
                                             &send_error);
    }
}

/* Can both really send packets to each other? The connection status of Tox is
 * not enough: sometimes it says "connected", but nothing arrives. */
static bool is_connected(Client *client, uint32_t group, Client *other, uint32_t other_group)
{
    uint8_t key[32];
    uint8_t other_key[32];
    get_own_key(client, group, key);
    get_own_key(other, other_group, other_key);
    client->pings = 0;
    other->pings = 0;

    for (int second = 0; second < 15; second++)
    {
        send_ping(client, group, other_key);
        send_ping(other, other_group, key);
        run_for(1000);

        if (client->pings > 0 && other->pings > 0)
        {
            return sees_peer(client, group, other_key) && sees_peer(other, other_group, key);
        }
    }

    return false;
}

static void leave_group(Client *client, uint32_t group)
{
    Tox_Err_Group_Leave error;
    tox_group_leave(client->tox, group, NULL, 0, &error);
    run_for(1000);
}

/* The client invites the other one and waits until both are connected. Returns
 * the group number of the other one. */
static uint32_t invite(Client *client, uint32_t group, Client *other)
{
    uint8_t key[TOX_PUBLIC_KEY_SIZE];
    Tox_Err_Friend_By_Public_Key friend_error;
    Tox_Err_Group_Invite_Friend error;
    tox_self_get_public_key(other->tox, key);
    uint32_t friend_number = tox_friend_by_public_key(client->tox, key, &friend_error);

    for (int i = 0; i < 6; i++)
    {
        int joined = other->joined;
        tox_group_invite_friend(client->tox, group, friend_number, &error);
        WAIT_FOR(other->joined > joined, 30, "the invite has arrived");

        if (is_connected(client, group, other, other->last_group))
        {
            LOG("ok: both are connected in the group");
            return other->last_group;
        }

        LOG("the group does not connect, leave it and join again");
        leave_group(other, other->last_group);
    }

    LOG("FAILED: Tox can not connect the group. This is not a problem of ngcft.");
    exit(1);
}

/* ---------------- transfers ---------------- */

static Ids make_ids(Client *from, uint32_t from_group, Client *to, uint32_t to_group,
                    uint8_t file_id)
{
    Ids t;
    t.from = from;
    t.to = to;
    get_group_id(from, from_group, t.ids[0]);
    get_own_key(from, from_group, t.ids[1]);
    get_own_key(to, to_group, t.ids[2]);
    memset(t.ids[3], file_id, 32);
    return t;
}

/* The sender has this file now. */
static void make_file(const Ids *t, uint32_t seed, uint64_t size, const char *filename)
{
    File *file = from_file(t);
    free(file->bytes);
    file->bytes = (uint8_t *)malloc((size_t)size + 1);

    if (file->bytes == NULL)
    {
        LOG("FAILED: no memory");
        exit(1);
    }

    file->size = size;
    file->can_read = true;
    snprintf(file->filename, sizeof(file->filename), "%s", filename);

    for (uint64_t i = 0; i < size; i++)
    {
        file->bytes[i] = file_byte(seed, i);
    }
}

static bool offer(const Ids *t)
{
    const File *file = from_file(t);
    return ngcft_offer(t->from->ft, t->ids[0], t->ids[1], t->ids[2], t->ids[3], 1, file->size,
                       (const uint8_t *)file->filename, strlen(file->filename));
}

static bool request(const Ids *t)
{
    return ngcft_request(t->to->ft, t->ids[0], t->ids[1], t->ids[2], t->ids[3]);
}

static bool stop(Client *client, const Ids *t)
{
    return ngcft_stop(client->ft, t->ids[0], t->ids[1], t->ids[2], t->ids[3]);
}

static bool both_ended(const Ids *t)
{
    return from_file(t)->ended > 0 && to_file(t)->ended > 0;
}

static bool is_complete(const Ids *t)
{
    const File *from = from_file(t);
    const File *to = to_file(t);
    return from->ended == 1 && to->ended == 1 && from->reason == NGCFT_END_REASON_COMPLETE
           && to->reason == NGCFT_END_REASON_COMPLETE && from->size == to->size
           && to->written == to->size && memcmp(from->bytes, to->bytes, (size_t)from->size) == 0
           && strcmp(from->filename, to->filename) == 0;
}

#endif
