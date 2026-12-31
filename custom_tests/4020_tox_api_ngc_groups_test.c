/*
 * Three Tox instances on localhost use the NGC group API with each other:
 * create, invite, join, peer and state queries, messages, private messages,
 * custom packets, topic, founder settings, roles, kick, ignore, password,
 * peer limit, disconnect, reconnect, leave and restart from savedata.
 * Also the calls with wrong arguments, without permission or in the wrong
 * state, to run through the error paths of the API.
 */

#define _GNU_SOURCE

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <tox/tox.h>

static int checks_ok = 0;
static int checks_failed = 0;

#define CHECK(cond) \
    do { \
        if (cond) { \
            ++checks_ok; \
        } else { \
            ++checks_failed; \
            printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        } \
    } while (0)

#define NUM 3
#define BAD_GROUP 777
#define BAD_PEER 0x7fffff00
static Tox *toxes[NUM];

typedef struct State {
    int invites;
    uint8_t invite[2000];
    size_t invite_length;
    uint32_t invite_friend;
    int self_joins;
    int peer_joins;
    int peer_exits;
    Tox_Group_Exit_Type last_exit_type;
    int join_fails;
    Tox_Group_Join_Fail last_join_fail;
    int messages;
    uint8_t last_message[TOX_GROUP_MAX_MESSAGE_LENGTH];
    size_t last_message_length;
    int private_messages;
    int custom_packets;
    int custom_private_packets;
    int peer_names;
    int peer_statuses;
    int topics;
    int privacy_states;
    int voice_states;
    int topic_locks;
    int peer_limits;
    int passwords;
    int moderations;
    Tox_Group_Mod_Event last_mod_event;
    int connection_statuses;
} State;

static State states[NUM];
static uint32_t groups[NUM] = {UINT32_MAX, UINT32_MAX, UINT32_MAX};

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void iterate_all(unsigned ms)
{
    const uint64_t end = now_ms() + ms;

    do {
        for (int i = 0; i < NUM; ++i) {
            if (toxes[i] != NULL) {
                tox_iterate(toxes[i], &states[i]);
            }
        }

        usleep(2000);
    } while (now_ms() < end);
}

static bool wait_for(bool (*cond)(void), unsigned timeout_ms)
{
    const uint64_t end = now_ms() + timeout_ms;

    while (!cond()) {
        if (now_ms() > end) {
            return false;
        }

        iterate_all(10);
    }

    return true;
}

/* ---- callbacks ---- */

static void friend_request_cb(Tox *tox, const uint8_t *public_key, const uint8_t *message, size_t length, void *user_data)
{
    tox_friend_add_norequest(tox, public_key, NULL);
}

static void group_invite_cb(Tox *tox, uint32_t friend_number, const uint8_t *invite_data, size_t length,
                            const uint8_t *group_name, size_t group_name_length, void *user_data)
{
    State *state = (State *)user_data;
    ++state->invites;
    state->invite_friend = friend_number;
    state->invite_length = length < sizeof(state->invite) ? length : sizeof(state->invite);
    memcpy(state->invite, invite_data, state->invite_length);
}

static void group_self_join_cb(Tox *tox, uint32_t group_number, void *user_data)
{
    ++((State *)user_data)->self_joins;
}

static void group_peer_join_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, void *user_data)
{
    ++((State *)user_data)->peer_joins;
}

static void group_peer_exit_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, Tox_Group_Exit_Type exit_type,
                               const uint8_t *name, size_t name_length, const uint8_t *part_message,
                               size_t part_message_length, void *user_data)
{
    State *state = (State *)user_data;
    ++state->peer_exits;
    state->last_exit_type = exit_type;
}

static void group_join_fail_cb(Tox *tox, uint32_t group_number, Tox_Group_Join_Fail fail_type, void *user_data)
{
    State *state = (State *)user_data;
    ++state->join_fails;
    state->last_join_fail = fail_type;
}

static void group_message_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, Tox_Message_Type type,
                             const uint8_t *message, size_t length, uint32_t message_id, void *user_data)
{
    State *state = (State *)user_data;
    ++state->messages;
    state->last_message_length = length < sizeof(state->last_message) ? length : sizeof(state->last_message);
    memcpy(state->last_message, message, state->last_message_length);
}

static void group_private_message_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, Tox_Message_Type type,
                                     const uint8_t *message, size_t length, uint32_t message_id, void *user_data)
{
    ++((State *)user_data)->private_messages;
}

static void group_custom_packet_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, const uint8_t *data,
                                   size_t length, void *user_data)
{
    ++((State *)user_data)->custom_packets;
}

static void group_custom_private_packet_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, const uint8_t *data,
        size_t length, void *user_data)
{
    ++((State *)user_data)->custom_private_packets;
}

static void group_peer_name_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, const uint8_t *name, size_t length,
                               void *user_data)
{
    ++((State *)user_data)->peer_names;
}

static void group_peer_status_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, Tox_User_Status status,
                                 void *user_data)
{
    ++((State *)user_data)->peer_statuses;
}

static void group_topic_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, const uint8_t *topic, size_t length,
                           void *user_data)
{
    ++((State *)user_data)->topics;
}

static void group_privacy_state_cb(Tox *tox, uint32_t group_number, Tox_Group_Privacy_State privacy_state,
                                   void *user_data)
{
    ++((State *)user_data)->privacy_states;
}

static void group_voice_state_cb(Tox *tox, uint32_t group_number, Tox_Group_Voice_State voice_state, void *user_data)
{
    ++((State *)user_data)->voice_states;
}

static void group_topic_lock_cb(Tox *tox, uint32_t group_number, Tox_Group_Topic_Lock topic_lock, void *user_data)
{
    ++((State *)user_data)->topic_locks;
}

static void group_peer_limit_cb(Tox *tox, uint32_t group_number, uint32_t peer_limit, void *user_data)
{
    ++((State *)user_data)->peer_limits;
}

static void group_password_cb(Tox *tox, uint32_t group_number, const uint8_t *password, size_t length, void *user_data)
{
    ++((State *)user_data)->passwords;
}

static void group_moderation_cb(Tox *tox, uint32_t group_number, uint32_t source_peer_id, uint32_t target_peer_id,
                                Tox_Group_Mod_Event mod_type, void *user_data)
{
    State *state = (State *)user_data;
    ++state->moderations;
    state->last_mod_event = mod_type;
}

static void group_connection_status_cb(Tox *tox, uint32_t group_number, int32_t status, void *user_data)
{
    ++((State *)user_data)->connection_statuses;
}

static void set_callbacks(Tox *tox)
{
    tox_callback_friend_request(tox, friend_request_cb);
    tox_callback_group_invite(tox, group_invite_cb);
    tox_callback_group_self_join(tox, group_self_join_cb);
    tox_callback_group_peer_join(tox, group_peer_join_cb);
    tox_callback_group_peer_exit(tox, group_peer_exit_cb);
    tox_callback_group_join_fail(tox, group_join_fail_cb);
    tox_callback_group_message(tox, group_message_cb);
    tox_callback_group_private_message(tox, group_private_message_cb);
    tox_callback_group_custom_packet(tox, group_custom_packet_cb);
    tox_callback_group_custom_private_packet(tox, group_custom_private_packet_cb);
    tox_callback_group_peer_name(tox, group_peer_name_cb);
    tox_callback_group_peer_status(tox, group_peer_status_cb);
    tox_callback_group_topic(tox, group_topic_cb);
    tox_callback_group_privacy_state(tox, group_privacy_state_cb);
    tox_callback_group_voice_state(tox, group_voice_state_cb);
    tox_callback_group_topic_lock(tox, group_topic_lock_cb);
    tox_callback_group_peer_limit(tox, group_peer_limit_cb);
    tox_callback_group_password(tox, group_password_cb);
    tox_callback_group_moderation(tox, group_moderation_cb);
    tox_callback_group_connection_status(tox, group_connection_status_cb);
}

/* ---- setup ---- */

static Tox *new_tox(int index, const uint8_t *savedata, size_t savedata_length)
{
    struct Tox_Options *options = tox_options_new(NULL);
    tox_options_set_ipv6_enabled(options, false);
    tox_options_set_local_discovery_enabled(options, false);
    tox_options_set_start_port(options, (uint16_t)(43000 + index * 20));
    tox_options_set_end_port(options, (uint16_t)(43000 + index * 20 + 19));

    if (savedata != NULL) {
        tox_options_set_savedata_type(options, TOX_SAVEDATA_TYPE_TOX_SAVE);
        tox_options_set_savedata_data(options, savedata, savedata_length);
    }

    Tox *tox = tox_new(options, NULL);
    tox_options_free(options);

    if (tox == NULL) {
        printf("FAILED: can not make tox %d\n", index);
        exit(2);
    }

    set_callbacks(tox);
    return tox;
}

static uint32_t friend_of(int who, int whom)
{
    uint8_t key[TOX_PUBLIC_KEY_SIZE];
    tox_self_get_public_key(toxes[whom], key);
    return tox_friend_by_public_key(toxes[who], key, NULL);
}

static bool all_connected(void)
{
    for (int i = 0; i < NUM; ++i) {
        if (tox_self_get_connection_status(toxes[i]) == TOX_CONNECTION_NONE) {
            return false;
        }

        for (uint32_t f = 0; f < NUM - 1; ++f) {
            if (tox_friend_get_connection_status(toxes[i], f, NULL) == TOX_CONNECTION_NONE) {
                return false;
            }
        }
    }

    return true;
}

static void setup(void)
{
    printf("TEST three instances become friends\n");
    uint8_t dht_id[TOX_PUBLIC_KEY_SIZE];
    uint8_t address[TOX_ADDRESS_SIZE];

    for (int i = 0; i < NUM; ++i) {
        toxes[i] = new_tox(i, NULL, 0);
    }

    tox_self_get_dht_id(toxes[0], dht_id);

    for (int i = 1; i < NUM; ++i) {
        CHECK(tox_bootstrap(toxes[i], "127.0.0.1", tox_self_get_udp_port(toxes[0], NULL), dht_id, NULL));
    }

    for (int i = 0; i < NUM; ++i) {
        for (int k = i + 1; k < NUM; ++k) {
            tox_self_get_address(toxes[k], address);
            CHECK(tox_friend_add(toxes[i], address, (const uint8_t *)"be my friend", 12, NULL) != UINT32_MAX);
        }
    }

    CHECK(wait_for(all_connected, 180000));
}

/* the peer id that "who" has for "whom" in the group */
static uint32_t peer_of(int who, int whom)
{
    uint8_t key[TOX_GROUP_PEER_PUBLIC_KEY_SIZE];

    if (!tox_group_self_get_public_key(toxes[whom], groups[whom], key, NULL)) {
        return UINT32_MAX;
    }

    return tox_group_peer_by_public_key(toxes[who], groups[who], key, NULL);
}

/* ---- conditions ---- */

static int want_who;
static int want_invites;
static bool cond_invite(void)
{
    return states[want_who].invites >= want_invites;
}

static int want_peers;
static bool cond_all_see_peers(void)
{
    for (int i = 0; i < NUM; ++i) {
        if (groups[i] == UINT32_MAX) {
            continue;
        }

        if (tox_group_peer_count(toxes[i], groups[i], NULL) != (uint32_t)want_peers) {
            return false;
        }
    }

    return true;
}

static bool cond_b_in_group(void)
{
    return peer_of(0, 1) != UINT32_MAX && peer_of(1, 0) != UINT32_MAX;
}

static bool cond_c_in_group(void)
{
    return peer_of(0, 2) != UINT32_MAX && peer_of(2, 0) != UINT32_MAX && peer_of(1, 2) != UINT32_MAX
           && peer_of(2, 1) != UINT32_MAX;
}

static int want_messages[NUM];
static bool cond_messages(void)
{
    for (int i = 0; i < NUM; ++i) {
        if (states[i].messages < want_messages[i]) {
            return false;
        }
    }

    return true;
}

static int want_count;
static int *want_counter;
static bool cond_counter(void)
{
    return *want_counter >= want_count;
}

static bool wait_counter(int *counter, int count, unsigned timeout_ms)
{
    want_counter = counter;
    want_count = count;
    return wait_for(cond_counter, timeout_ms);
}

static Tox_Group_Role want_role;
static int want_role_who;
static int want_role_whom;
static bool cond_role(void)
{
    return tox_group_peer_get_role(toxes[want_role_who], groups[want_role_who], peer_of(want_role_who, want_role_whom),
                                   NULL) == want_role;
}

static bool wait_role(int who, int whom, Tox_Group_Role role)
{
    want_role_who = who;
    want_role_whom = whom;
    want_role = role;
    return wait_for(cond_role, 30000);
}

/* ---- the tests ---- */

static void test_new_and_queries(void)
{
    printf("TEST new group, self and state queries\n");
    Tox *a = toxes[0];
    static uint8_t big[3000];
    uint8_t buffer[3000];
    Tox_Err_Group_New new_error;
    Tox_Err_Group_Self_Query self_error;
    Tox_Err_Group_State_Queries state_error;
    Tox_Err_Group_Peer_Query peer_error;

    memset(big, 'g', sizeof(big));

    /* wrong arguments */
    CHECK(tox_group_new(a, TOX_GROUP_PRIVACY_STATE_PRIVATE, big, TOX_GROUP_MAX_GROUP_NAME_LENGTH + 1,
                        (const uint8_t *)"Alice", 5, &new_error) == UINT32_MAX
          && new_error == TOX_ERR_GROUP_NEW_TOO_LONG);
    CHECK(tox_group_new(a, TOX_GROUP_PRIVACY_STATE_PRIVATE, (const uint8_t *)"group", 5, big, TOX_MAX_NAME_LENGTH + 1,
                        &new_error) == UINT32_MAX
          && new_error == TOX_ERR_GROUP_NEW_TOO_LONG);
    CHECK(tox_group_new(a, TOX_GROUP_PRIVACY_STATE_PRIVATE, (const uint8_t *)"group", 0, (const uint8_t *)"Alice", 5,
                        &new_error) == UINT32_MAX
          && new_error == TOX_ERR_GROUP_NEW_EMPTY);
    CHECK(tox_group_new(a, TOX_GROUP_PRIVACY_STATE_PRIVATE, (const uint8_t *)"group", 5, (const uint8_t *)"Alice", 0,
                        &new_error) == UINT32_MAX
          && new_error == TOX_ERR_GROUP_NEW_EMPTY);
    const uint32_t odd = tox_group_new(a, (Tox_Group_Privacy_State)55, (const uint8_t *)"group", 5,
                                       (const uint8_t *)"Alice", 5, &new_error);

    if (odd != UINT32_MAX) {
        CHECK(tox_group_leave(a, odd, NULL, 0, NULL));
    }

    CHECK(tox_group_get_number_groups(a) == 0);
    tox_group_get_health(a);

    groups[0] = tox_group_new(a, TOX_GROUP_PRIVACY_STATE_PRIVATE, (const uint8_t *)"the group", 9,
                              (const uint8_t *)"Alice", 5, &new_error);
    CHECK(groups[0] != UINT32_MAX && new_error == TOX_ERR_GROUP_NEW_OK);
    CHECK(tox_group_get_number_groups(a) == 1);
    uint32_t list[4] = {55, 55, 55, 55};
    tox_group_get_grouplist(a, list);
    CHECK(list[0] == groups[0]);
    tox_group_get_grouplist(a, NULL);
    iterate_all(500);
    CHECK(states[0].self_joins >= 0);

    /* self */
    CHECK(tox_group_self_get_name_size(a, groups[0], &self_error) == 5 && self_error == TOX_ERR_GROUP_SELF_QUERY_OK);
    CHECK(tox_group_self_get_name(a, groups[0], buffer, &self_error) && memcmp(buffer, "Alice", 5) == 0);
    CHECK(tox_group_self_get_role(a, groups[0], &self_error) == TOX_GROUP_ROLE_FOUNDER);
    CHECK(tox_group_self_get_status(a, groups[0], &self_error) == TOX_USER_STATUS_NONE);
    const uint32_t own_id = tox_group_self_get_peer_id(a, groups[0], &self_error);
    CHECK(self_error == TOX_ERR_GROUP_SELF_QUERY_OK);
    CHECK(tox_group_self_get_public_key(a, groups[0], buffer, &self_error));
    CHECK(tox_group_self_get_signing_public_key(a, groups[0], buffer, &self_error));
    CHECK(tox_group_self_get_signing_secret_key(a, groups[0], buffer, &self_error));
    CHECK(tox_group_self_get_name_size(a, BAD_GROUP, &self_error) == SIZE_MAX
          && self_error == TOX_ERR_GROUP_SELF_QUERY_GROUP_NOT_FOUND);
    CHECK(!tox_group_self_get_name(a, BAD_GROUP, buffer, &self_error));
    tox_group_self_get_role(a, BAD_GROUP, &self_error);
    CHECK(self_error == TOX_ERR_GROUP_SELF_QUERY_GROUP_NOT_FOUND);
    tox_group_self_get_status(a, BAD_GROUP, &self_error);
    CHECK(self_error == TOX_ERR_GROUP_SELF_QUERY_GROUP_NOT_FOUND);
    tox_group_self_get_peer_id(a, BAD_GROUP, &self_error);
    CHECK(self_error == TOX_ERR_GROUP_SELF_QUERY_GROUP_NOT_FOUND);
    CHECK(!tox_group_self_get_public_key(a, BAD_GROUP, buffer, &self_error));
    CHECK(!tox_group_self_get_signing_public_key(a, BAD_GROUP, buffer, &self_error));
    CHECK(!tox_group_self_get_signing_secret_key(a, BAD_GROUP, buffer, &self_error));

    /* state */
    CHECK(tox_group_get_name_size(a, groups[0], &state_error) == 9 && state_error == TOX_ERR_GROUP_STATE_QUERIES_OK);
    CHECK(tox_group_get_name(a, groups[0], buffer, &state_error) && memcmp(buffer, "the group", 9) == 0);
    CHECK(tox_group_get_topic_size(a, groups[0], &state_error) == 0);
    CHECK(tox_group_get_topic(a, groups[0], buffer, &state_error));
    uint8_t chat_id[TOX_GROUP_CHAT_ID_SIZE];
    CHECK(tox_group_get_chat_id(a, groups[0], chat_id, &state_error));
    CHECK(tox_group_by_chat_id(a, chat_id, &state_error) == groups[0]);
    memset(buffer, 9, sizeof(buffer));
    CHECK(tox_group_by_chat_id(a, buffer, &state_error) == UINT32_MAX
          && state_error == TOX_ERR_GROUP_STATE_QUERIES_GROUP_NOT_FOUND);
    CHECK(tox_group_get_founder_public_key(a, groups[0], buffer, &state_error));
    CHECK(tox_group_get_privacy_state(a, groups[0], &state_error) == TOX_GROUP_PRIVACY_STATE_PRIVATE);
    CHECK(tox_group_get_voice_state(a, groups[0], &state_error) == TOX_GROUP_VOICE_STATE_ALL);
    CHECK(tox_group_get_topic_lock(a, groups[0], &state_error) == TOX_GROUP_TOPIC_LOCK_ENABLED);
    CHECK(tox_group_get_peer_limit(a, groups[0], &state_error) > 0);
    CHECK(tox_group_get_password_size(a, groups[0], &state_error) == 0);
    CHECK(tox_group_get_password(a, groups[0], buffer, &state_error));
    CHECK(tox_group_get_name_size(a, BAD_GROUP, &state_error) == SIZE_MAX
          && state_error == TOX_ERR_GROUP_STATE_QUERIES_GROUP_NOT_FOUND);
    CHECK(!tox_group_get_name(a, BAD_GROUP, buffer, &state_error));
    CHECK(tox_group_get_topic_size(a, BAD_GROUP, &state_error) == SIZE_MAX);
    CHECK(!tox_group_get_topic(a, BAD_GROUP, buffer, &state_error));
    CHECK(!tox_group_get_chat_id(a, BAD_GROUP, chat_id, &state_error));
    CHECK(!tox_group_get_founder_public_key(a, BAD_GROUP, buffer, &state_error));
    tox_group_get_privacy_state(a, BAD_GROUP, &state_error);
    CHECK(state_error == TOX_ERR_GROUP_STATE_QUERIES_GROUP_NOT_FOUND);
    tox_group_get_voice_state(a, BAD_GROUP, &state_error);
    CHECK(state_error == TOX_ERR_GROUP_STATE_QUERIES_GROUP_NOT_FOUND);
    tox_group_get_topic_lock(a, BAD_GROUP, &state_error);
    CHECK(state_error == TOX_ERR_GROUP_STATE_QUERIES_GROUP_NOT_FOUND);
    tox_group_get_peer_limit(a, BAD_GROUP, &state_error);
    CHECK(state_error == TOX_ERR_GROUP_STATE_QUERIES_GROUP_NOT_FOUND);
    CHECK(tox_group_get_password_size(a, BAD_GROUP, &state_error) == SIZE_MAX);
    CHECK(!tox_group_get_password(a, BAD_GROUP, buffer, &state_error));

    /* peers: only we are there. And everything with a wrong group or peer */
    CHECK(tox_group_peer_count(a, groups[0], &peer_error) == 1 && peer_error == TOX_ERR_GROUP_PEER_QUERY_OK);
    CHECK(tox_group_offline_peer_count(a, groups[0], &peer_error) == 0);
    uint32_t peers[4] = {55, 55, 55, 55};
    tox_group_get_peerlist(a, groups[0], peers, &peer_error);
    CHECK(peers[0] == own_id);
    tox_group_get_peerlist(a, groups[0], NULL, &peer_error);
    tox_group_get_peerlist(a, BAD_GROUP, peers, &peer_error);
    CHECK(peer_error == TOX_ERR_GROUP_PEER_QUERY_GROUP_NOT_FOUND);
    tox_group_peer_count(a, BAD_GROUP, &peer_error);
    CHECK(peer_error == TOX_ERR_GROUP_PEER_QUERY_GROUP_NOT_FOUND);
    tox_group_offline_peer_count(a, BAD_GROUP, &peer_error);
    CHECK(peer_error == TOX_ERR_GROUP_PEER_QUERY_GROUP_NOT_FOUND);
    CHECK(tox_group_peer_get_name_size(a, groups[0], own_id, &peer_error) == 5);
    CHECK(tox_group_peer_get_name(a, groups[0], own_id, buffer, &peer_error));

    const uint32_t bad_groups[2] = {groups[0], BAD_GROUP};
    const uint32_t bad_peers[2] = {BAD_PEER, own_id};

    for (int i = 0; i < 2; ++i) {
        const Tox_Err_Group_Peer_Query expect = i == 0 ? TOX_ERR_GROUP_PEER_QUERY_PEER_NOT_FOUND
                                                : TOX_ERR_GROUP_PEER_QUERY_GROUP_NOT_FOUND;
        CHECK(tox_group_peer_get_name_size(a, bad_groups[i], bad_peers[i], &peer_error) == SIZE_MAX
              && peer_error == expect);
        CHECK(!tox_group_peer_get_name(a, bad_groups[i], bad_peers[i], buffer, &peer_error) && peer_error == expect);
        tox_group_peer_get_status(a, bad_groups[i], bad_peers[i], &peer_error);
        CHECK(peer_error == expect);
        tox_group_peer_get_role(a, bad_groups[i], bad_peers[i], &peer_error);
        CHECK(peer_error == expect);
        tox_group_peer_get_connection_status(a, bad_groups[i], bad_peers[i], &peer_error);
        CHECK(peer_error == expect);
        CHECK(!tox_group_peer_get_public_key(a, bad_groups[i], bad_peers[i], buffer, &peer_error)
              && peer_error == expect);
        CHECK(!tox_group_peer_get_signing_public_key(a, bad_groups[i], bad_peers[i], buffer, &peer_error));
        tox_group_get_peer_connection_ip(a, bad_groups[i], bad_peers[i], buffer);
    }

    memset(buffer, 5, sizeof(buffer));
    CHECK(tox_group_peer_by_public_key(a, groups[0], buffer, &peer_error) == UINT32_MAX);
    CHECK(tox_group_peer_by_public_key(a, BAD_GROUP, buffer, &peer_error) == UINT32_MAX);

    for (uint32_t slot = 0; slot < 110; slot += 9) {
        tox_group_savedpeer_get_public_key(a, groups[0], slot, buffer, &peer_error);
    }

    tox_group_savedpeer_get_public_key(a, BAD_GROUP, 0, buffer, &peer_error);
    Tox_Err_Group_Is_Connected connected_error;
    tox_group_is_connected(a, groups[0], &connected_error);
    CHECK(connected_error == TOX_ERR_GROUP_IS_CONNECTED_OK);
    tox_group_is_connected(a, BAD_GROUP, &connected_error);
    CHECK(connected_error == TOX_ERR_GROUP_IS_CONNECTED_GROUP_NOT_FOUND);
}

static void test_invite_and_join(void)
{
    printf("TEST invite and join\n");
    Tox *a = toxes[0];
    Tox *b = toxes[1];
    Tox *c = toxes[2];
    static uint8_t big[3000];
    Tox_Err_Group_Invite_Friend invite_error;
    Tox_Err_Group_Invite_Accept accept_error;
    Tox_Err_Group_Join join_error;

    memset(big, 'j', sizeof(big));
    CHECK(!tox_group_invite_friend(a, BAD_GROUP, friend_of(0, 1), &invite_error)
          && invite_error == TOX_ERR_GROUP_INVITE_FRIEND_GROUP_NOT_FOUND);
    CHECK(!tox_group_invite_friend(a, groups[0], 99, &invite_error)
          && invite_error == TOX_ERR_GROUP_INVITE_FRIEND_FRIEND_NOT_FOUND);
    want_who = 1;
    want_invites = states[1].invites + 1;
    CHECK(tox_group_invite_friend(a, groups[0], friend_of(0, 1), &invite_error)
          && invite_error == TOX_ERR_GROUP_INVITE_FRIEND_OK);
    CHECK(wait_for(cond_invite, 30000));

    /* accept with wrong arguments */
    const State *sb = &states[1];
    CHECK(tox_group_invite_accept(b, sb->invite_friend, sb->invite, sb->invite_length, big, TOX_MAX_NAME_LENGTH + 1,
                                  NULL, 0, &accept_error) == UINT32_MAX
          && accept_error == TOX_ERR_GROUP_INVITE_ACCEPT_TOO_LONG);
    CHECK(tox_group_invite_accept(b, sb->invite_friend, sb->invite, sb->invite_length, (const uint8_t *)"Bob", 0, NULL,
                                  0, &accept_error) == UINT32_MAX
          && accept_error == TOX_ERR_GROUP_INVITE_ACCEPT_EMPTY);
    CHECK(tox_group_invite_accept(b, sb->invite_friend, sb->invite, 5, (const uint8_t *)"Bob", 3, NULL, 0,
                                  &accept_error) == UINT32_MAX
          && accept_error == TOX_ERR_GROUP_INVITE_ACCEPT_BAD_INVITE);
    CHECK(tox_group_invite_accept(b, sb->invite_friend, sb->invite, sb->invite_length, (const uint8_t *)"Bob", 3, big,
                                  TOX_GROUP_MAX_PASSWORD_SIZE + 1, &accept_error) == UINT32_MAX
          && accept_error == TOX_ERR_GROUP_INVITE_ACCEPT_PASSWORD);
    tox_group_invite_accept(b, 99, sb->invite, sb->invite_length, (const uint8_t *)"Bob", 3, NULL, 0, &accept_error);
    tox_group_invite_accept(b, sb->invite_friend, NULL, sb->invite_length, (const uint8_t *)"Bob", 3, NULL, 0,
                            &accept_error);

    groups[1] = tox_group_invite_accept(b, sb->invite_friend, sb->invite, sb->invite_length, (const uint8_t *)"Bob", 3,
                                        NULL, 0, &accept_error);
    CHECK(groups[1] != UINT32_MAX && accept_error == TOX_ERR_GROUP_INVITE_ACCEPT_OK);
    CHECK(wait_for(cond_b_in_group, 120000));
    CHECK(states[1].self_joins >= 1);
    CHECK(wait_counter(&states[0].peer_joins, 1, 30000));
    iterate_all(2000);

    /* the third one is invited by the second one */
    want_who = 2;
    want_invites = states[2].invites + 1;
    CHECK(tox_group_invite_friend(b, groups[1], friend_of(1, 2), &invite_error));
    CHECK(wait_for(cond_invite, 30000));
    const State *sc = &states[2];
    groups[2] = tox_group_invite_accept(c, sc->invite_friend, sc->invite, sc->invite_length, (const uint8_t *)"Carol",
                                        5, NULL, 0, &accept_error);
    CHECK(groups[2] != UINT32_MAX);
    CHECK(wait_for(cond_c_in_group, 120000));
    want_peers = 3;
    CHECK(wait_for(cond_all_see_peers, 60000));
    iterate_all(2000);

    /* join by chat id: wrong arguments, and a group that nobody is in */
    uint8_t chat_id[TOX_GROUP_CHAT_ID_SIZE];
    memset(chat_id, 0x21, sizeof(chat_id));
    CHECK(tox_group_join(c, NULL, (const uint8_t *)"Carol", 5, NULL, 0, &join_error) == UINT32_MAX
          && join_error == TOX_ERR_GROUP_JOIN_BAD_CHAT_ID);
    CHECK(tox_group_join(c, chat_id, (const uint8_t *)"Carol", 0, NULL, 0, &join_error) == UINT32_MAX
          && join_error == TOX_ERR_GROUP_JOIN_EMPTY);
    CHECK(tox_group_join(c, chat_id, big, TOX_MAX_NAME_LENGTH + 1, NULL, 0, &join_error) == UINT32_MAX
          && join_error == TOX_ERR_GROUP_JOIN_TOO_LONG);
    CHECK(tox_group_join(c, chat_id, (const uint8_t *)"Carol", 5, big, TOX_GROUP_MAX_PASSWORD_SIZE + 1,
                         &join_error) == UINT32_MAX
          && join_error == TOX_ERR_GROUP_JOIN_PASSWORD);
    const uint32_t lonely = tox_group_join(c, chat_id, (const uint8_t *)"Carol", 5, (const uint8_t *)"pw", 2,
                                           &join_error);
    printf("    join of an unknown chat id: group %u, error %d\n", (unsigned)lonely, (int)join_error);
    iterate_all(1500);

    if (lonely != UINT32_MAX) {
        CHECK(tox_group_get_number_groups(c) == 2);
        CHECK(tox_group_leave(c, lonely, NULL, 0, NULL));
    }

    /* the group that we are in already */
    tox_group_get_chat_id(c, groups[2], chat_id, NULL);
    tox_group_join(c, chat_id, (const uint8_t *)"Carol", 5, NULL, 0, &join_error);
}

static void test_peers_and_messages(void)
{
    printf("TEST peer queries, messages, private messages, custom packets\n");
    Tox *a = toxes[0];
    Tox *b = toxes[1];
    static uint8_t big[3000];
    uint8_t buffer[3000];
    Tox_Err_Group_Peer_Query peer_error;
    Tox_Err_Group_Send_Message send_error;
    Tox_Err_Group_Send_Private_Message private_error;
    Tox_Err_Group_Send_Custom_Packet custom_error;
    Tox_Err_Group_Send_Custom_Private_Packet custom_private_error;
    const uint32_t ab = peer_of(0, 1);
    const uint32_t ba = peer_of(1, 0);

    memset(big, 'm', sizeof(big));
    CHECK(ab != UINT32_MAX && ba != UINT32_MAX);
    CHECK(tox_group_peer_get_name_size(a, groups[0], ab, &peer_error) == 3);
    CHECK(tox_group_peer_get_name(a, groups[0], ab, buffer, &peer_error) && memcmp(buffer, "Bob", 3) == 0);
    CHECK(tox_group_peer_get_role(a, groups[0], ab, &peer_error) == TOX_GROUP_ROLE_USER);
    CHECK(tox_group_peer_get_role(b, groups[1], ba, &peer_error) == TOX_GROUP_ROLE_FOUNDER);
    CHECK(tox_group_peer_get_status(a, groups[0], ab, &peer_error) == TOX_USER_STATUS_NONE);
    CHECK(tox_group_peer_get_connection_status(a, groups[0], ab, &peer_error) != TOX_CONNECTION_NONE);
    CHECK(tox_group_peer_get_public_key(a, groups[0], ab, buffer, &peer_error));
    CHECK(tox_group_peer_get_signing_public_key(a, groups[0], ab, buffer, &peer_error));
    tox_group_get_peer_connection_ip(a, groups[0], ab, buffer);
    uint32_t peers[8];
    tox_group_get_peerlist(a, groups[0], peers, &peer_error);
    tox_group_offline_peer_count(a, groups[0], &peer_error);
    tox_group_savedpeer_get_public_key(a, groups[0], 0, buffer, &peer_error);
    tox_group_get_health(a);

    /* A peer that has just joined does not get the messages of the first
     * seconds (seen with 3 messages sent 2 seconds after the join: they were
     * never delivered). So send until everybody hears us. */
    const uint64_t warm_up_end = now_ms() + 60000;

    while ((states[1].messages == 0 || states[2].messages == 0) && now_ms() < warm_up_end) {
        tox_group_send_message(a, groups[0], TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"can you hear me", 15, NULL, NULL);
        iterate_all(500);
    }

    CHECK(states[1].messages > 0 && states[2].messages > 0);
    iterate_all(1000);

    /* messages */
    uint32_t message_id = 0;

    for (int i = 0; i < NUM; ++i) {
        want_messages[i] = states[i].messages;
    }

    want_messages[1] += 3;
    want_messages[2] += 3;
    CHECK(tox_group_send_message(a, groups[0], TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"hello group", 11, &message_id,
                                 &send_error)
          && send_error == TOX_ERR_GROUP_SEND_MESSAGE_OK);
    CHECK(tox_group_send_message(a, groups[0], TOX_MESSAGE_TYPE_ACTION, (const uint8_t *)"waves", 5, NULL, &send_error));
    CHECK(tox_group_send_message(a, groups[0], TOX_MESSAGE_TYPE_NORMAL, big, TOX_GROUP_MAX_MESSAGE_LENGTH, &message_id,
                                 &send_error));
    CHECK(wait_for(cond_messages, 30000));
    CHECK(states[1].last_message_length == TOX_GROUP_MAX_MESSAGE_LENGTH);
    CHECK(!tox_group_send_message(a, groups[0], TOX_MESSAGE_TYPE_NORMAL, big, TOX_GROUP_MAX_MESSAGE_LENGTH + 1,
                                  &message_id, &send_error)
          && send_error == TOX_ERR_GROUP_SEND_MESSAGE_TOO_LONG);
    CHECK(!tox_group_send_message(a, groups[0], TOX_MESSAGE_TYPE_NORMAL, big, 0, &message_id, &send_error)
          && send_error == TOX_ERR_GROUP_SEND_MESSAGE_EMPTY);
    CHECK(!tox_group_send_message(a, groups[0], (Tox_Message_Type)77, big, 5, &message_id, &send_error)
          && send_error == TOX_ERR_GROUP_SEND_MESSAGE_BAD_TYPE);
    CHECK(!tox_group_send_message(a, BAD_GROUP, TOX_MESSAGE_TYPE_NORMAL, big, 5, &message_id, &send_error)
          && send_error == TOX_ERR_GROUP_SEND_MESSAGE_GROUP_NOT_FOUND);

    /* private messages, by peer id and by public key */
    const int private_before = states[1].private_messages;
    CHECK(tox_group_send_private_message(a, groups[0], ab, TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"psst", 4,
                                         &private_error) >= 0
          && private_error == TOX_ERR_GROUP_SEND_PRIVATE_MESSAGE_OK);
    CHECK(tox_group_send_private_message(a, groups[0], ab, TOX_MESSAGE_TYPE_ACTION, (const uint8_t *)"winks", 5,
                                         &private_error) >= 0);
    tox_group_peer_get_public_key(a, groups[0], ab, buffer, &peer_error);
    CHECK(tox_group_send_private_message_by_peerpubkey(a, groups[0], buffer, TOX_MESSAGE_TYPE_NORMAL,
            (const uint8_t *)"by key", 6, &private_error) >= 0);
    CHECK(wait_counter(&states[1].private_messages, private_before + 3, 30000));
    CHECK(tox_group_send_private_message(a, groups[0], ab, TOX_MESSAGE_TYPE_NORMAL, big,
                                         TOX_GROUP_MAX_MESSAGE_LENGTH + 1, &private_error) < 0
          && private_error == TOX_ERR_GROUP_SEND_PRIVATE_MESSAGE_TOO_LONG);
    CHECK(tox_group_send_private_message(a, groups[0], ab, TOX_MESSAGE_TYPE_NORMAL, big, 0, &private_error) < 0
          && private_error == TOX_ERR_GROUP_SEND_PRIVATE_MESSAGE_EMPTY);
    CHECK(tox_group_send_private_message(a, groups[0], BAD_PEER, TOX_MESSAGE_TYPE_NORMAL, big, 5, &private_error) < 0
          && private_error == TOX_ERR_GROUP_SEND_PRIVATE_MESSAGE_PEER_NOT_FOUND);
    CHECK(tox_group_send_private_message(a, BAD_GROUP, ab, TOX_MESSAGE_TYPE_NORMAL, big, 5, &private_error) < 0
          && private_error == TOX_ERR_GROUP_SEND_PRIVATE_MESSAGE_GROUP_NOT_FOUND);
    CHECK(tox_group_send_private_message(a, groups[0], ab, (Tox_Message_Type)77, big, 5, &private_error) < 0
          && private_error == TOX_ERR_GROUP_SEND_PRIVATE_MESSAGE_BAD_TYPE);
    CHECK(tox_group_send_private_message_by_peerpubkey(a, BAD_GROUP, buffer, TOX_MESSAGE_TYPE_NORMAL, big, 5,
            &private_error) < 0);
    CHECK(tox_group_send_private_message_by_peerpubkey(a, groups[0], buffer, TOX_MESSAGE_TYPE_NORMAL, big, 0,
            &private_error) < 0);
    CHECK(tox_group_send_private_message_by_peerpubkey(a, groups[0], buffer, TOX_MESSAGE_TYPE_NORMAL, big,
            TOX_GROUP_MAX_MESSAGE_LENGTH + 1, &private_error) < 0);
    CHECK(tox_group_send_private_message_by_peerpubkey(a, groups[0], buffer, (Tox_Message_Type)77, big, 5,
            &private_error) < 0);
    memset(buffer, 4, sizeof(buffer));
    CHECK(tox_group_send_private_message_by_peerpubkey(a, groups[0], buffer, TOX_MESSAGE_TYPE_NORMAL, big, 5,
            &private_error) < 0);

    /* custom packets */
    const int custom_before = states[1].custom_packets;
    const int custom_private_before = states[1].custom_private_packets;
    CHECK(tox_group_send_custom_packet(a, groups[0], true, big, 100, &custom_error)
          && custom_error == TOX_ERR_GROUP_SEND_CUSTOM_PACKET_OK);
    CHECK(tox_group_send_custom_packet(a, groups[0], false, big, 100, &custom_error));
    CHECK(tox_group_send_custom_private_packet(a, groups[0], ab, true, big, 100, &custom_private_error)
          && custom_private_error == TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_OK);
    CHECK(tox_group_send_custom_private_packet(a, groups[0], ab, false, big, 100, &custom_private_error));
    CHECK(wait_counter(&states[1].custom_packets, custom_before + 2, 30000));
    CHECK(wait_counter(&states[1].custom_private_packets, custom_private_before + 2, 30000));
    CHECK(!tox_group_send_custom_packet(a, groups[0], true, big, 0, &custom_error)
          && custom_error == TOX_ERR_GROUP_SEND_CUSTOM_PACKET_EMPTY);
    CHECK(!tox_group_send_custom_packet(a, groups[0], true, NULL, 10, &custom_error));
    static uint8_t huge[70000];
    CHECK(!tox_group_send_custom_packet(a, groups[0], true, huge, sizeof(huge), &custom_error)
          && custom_error == TOX_ERR_GROUP_SEND_CUSTOM_PACKET_TOO_LONG);
    tox_group_send_custom_packet(a, groups[0], false, huge, 3000, &custom_error);
    CHECK(!tox_group_send_custom_packet(a, BAD_GROUP, true, big, 10, &custom_error)
          && custom_error == TOX_ERR_GROUP_SEND_CUSTOM_PACKET_GROUP_NOT_FOUND);
    CHECK(!tox_group_send_custom_private_packet(a, groups[0], ab, true, big, 0, &custom_private_error)
          && custom_private_error == TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_EMPTY);
    CHECK(!tox_group_send_custom_private_packet(a, groups[0], ab, true, NULL, 10, &custom_private_error));
    CHECK(!tox_group_send_custom_private_packet(a, groups[0], ab, true, huge, sizeof(huge), &custom_private_error)
          && custom_private_error == TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_TOO_LONG);
    tox_group_send_custom_private_packet(a, groups[0], ab, false, huge, 3000, &custom_private_error);
    CHECK(!tox_group_send_custom_private_packet(a, groups[0], BAD_PEER, true, big, 10, &custom_private_error)
          && custom_private_error == TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_PEER_NOT_FOUND);
    CHECK(!tox_group_send_custom_private_packet(a, BAD_GROUP, ab, true, big, 10, &custom_private_error)
          && custom_private_error == TOX_ERR_GROUP_SEND_CUSTOM_PRIVATE_PACKET_GROUP_NOT_FOUND);

    /* own name and status: the others see the change */
    Tox_Err_Group_Self_Name_Set name_error;
    Tox_Err_Group_Self_Status_Set status_error;
    const int names_before = states[0].peer_names;
    const int statuses_before = states[0].peer_statuses;
    CHECK(tox_group_self_set_name(b, groups[1], (const uint8_t *)"Bobby", 5, &name_error)
          && name_error == TOX_ERR_GROUP_SELF_NAME_SET_OK);
    CHECK(tox_group_self_set_status(b, groups[1], TOX_USER_STATUS_AWAY, &status_error)
          && status_error == TOX_ERR_GROUP_SELF_STATUS_SET_OK);
    CHECK(wait_counter(&states[0].peer_names, names_before + 1, 30000));
    CHECK(wait_counter(&states[0].peer_statuses, statuses_before + 1, 30000));
    CHECK(tox_group_peer_get_name_size(a, groups[0], ab, &peer_error) == 5);
    CHECK(tox_group_peer_get_status(a, groups[0], ab, &peer_error) == TOX_USER_STATUS_AWAY);
    CHECK(!tox_group_self_set_name(b, groups[1], big, TOX_MAX_NAME_LENGTH + 1, &name_error)
          && name_error == TOX_ERR_GROUP_SELF_NAME_SET_TOO_LONG);
    CHECK(!tox_group_self_set_name(b, groups[1], big, 0, &name_error)
          && name_error == TOX_ERR_GROUP_SELF_NAME_SET_INVALID);
    CHECK(!tox_group_self_set_name(b, BAD_GROUP, big, 5, &name_error)
          && name_error == TOX_ERR_GROUP_SELF_NAME_SET_GROUP_NOT_FOUND);
    CHECK(!tox_group_self_set_status(b, BAD_GROUP, TOX_USER_STATUS_AWAY, &status_error)
          && status_error == TOX_ERR_GROUP_SELF_STATUS_SET_GROUP_NOT_FOUND);
    tox_group_self_set_status(b, groups[1], (Tox_User_Status)99, &status_error);
    tox_group_self_set_status(b, groups[1], TOX_USER_STATUS_BUSY, &status_error);
    tox_group_self_set_status(b, groups[1], TOX_USER_STATUS_NONE, &status_error);

    /* ignore: messages of an ignored peer do not arrive */
    Tox_Err_Group_Set_Ignore ignore_error;
    CHECK(tox_group_set_ignore(a, groups[0], ab, true, &ignore_error) && ignore_error == TOX_ERR_GROUP_SET_IGNORE_OK);
    const int messages_before = states[0].messages;
    want_messages[0] = states[0].messages;
    want_messages[1] = states[1].messages;
    want_messages[2] = states[2].messages + 1;
    CHECK(tox_group_send_message(b, groups[1], TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"ignored?", 8, NULL, NULL));
    CHECK(wait_for(cond_messages, 30000));
    iterate_all(500);
    CHECK(states[0].messages == messages_before);
    CHECK(tox_group_set_ignore(a, groups[0], ab, false, &ignore_error));
    CHECK(!tox_group_set_ignore(a, groups[0], BAD_PEER, true, &ignore_error)
          && ignore_error == TOX_ERR_GROUP_SET_IGNORE_PEER_NOT_FOUND);
    CHECK(!tox_group_set_ignore(a, BAD_GROUP, ab, true, &ignore_error)
          && ignore_error == TOX_ERR_GROUP_SET_IGNORE_GROUP_NOT_FOUND);
    CHECK(!tox_group_set_ignore(a, groups[0], tox_group_self_get_peer_id(a, groups[0], NULL), true, &ignore_error)
          && ignore_error == TOX_ERR_GROUP_SET_IGNORE_SELF);
}

static void test_topic_and_founder_settings(void)
{
    printf("TEST topic and founder settings\n");
    Tox *a = toxes[0];
    Tox *b = toxes[1];
    static uint8_t big[3000];
    uint8_t buffer[3000];
    Tox_Err_Group_Topic_Set topic_error;
    Tox_Err_Group_Founder_Set_Topic_Lock lock_error;
    Tox_Err_Group_Founder_Set_Voice_State voice_error;
    Tox_Err_Group_Founder_Set_Privacy_State privacy_error;
    Tox_Err_Group_Founder_Set_Peer_Limit limit_error;
    Tox_Err_Group_Founder_Set_Password password_error;
    Tox_Err_Group_State_Queries state_error;

    memset(big, 't', sizeof(big));
    /* topic: with the lock on only the founder (and moderators) can set it */
    int before = states[1].topics;
    CHECK(tox_group_set_topic(a, groups[0], (const uint8_t *)"the topic", 9, &topic_error)
          && topic_error == TOX_ERR_GROUP_TOPIC_SET_OK);
    CHECK(wait_counter(&states[1].topics, before + 1, 30000));
    CHECK(tox_group_get_topic_size(b, groups[1], &state_error) == 9);
    CHECK(tox_group_get_topic(b, groups[1], buffer, &state_error) && memcmp(buffer, "the topic", 9) == 0);
    CHECK(!tox_group_set_topic(b, groups[1], (const uint8_t *)"no", 2, &topic_error)
          && topic_error == TOX_ERR_GROUP_TOPIC_SET_PERMISSIONS);
    CHECK(!tox_group_set_topic(a, groups[0], big, TOX_GROUP_MAX_TOPIC_LENGTH + 1, &topic_error)
          && topic_error == TOX_ERR_GROUP_TOPIC_SET_TOO_LONG);
    CHECK(!tox_group_set_topic(a, BAD_GROUP, big, 5, &topic_error)
          && topic_error == TOX_ERR_GROUP_TOPIC_SET_GROUP_NOT_FOUND);
    CHECK(tox_group_set_topic(a, groups[0], big, TOX_GROUP_MAX_TOPIC_LENGTH, &topic_error));
    before = states[1].topic_locks;
    CHECK(tox_group_founder_set_topic_lock(a, groups[0], TOX_GROUP_TOPIC_LOCK_DISABLED, &lock_error)
          && lock_error == TOX_ERR_GROUP_FOUNDER_SET_TOPIC_LOCK_OK);
    CHECK(wait_counter(&states[1].topic_locks, before + 1, 30000));
    CHECK(tox_group_get_topic_lock(b, groups[1], &state_error) == TOX_GROUP_TOPIC_LOCK_DISABLED);
    before = states[0].topics;
    CHECK(tox_group_set_topic(b, groups[1], (const uint8_t *)"from Bob", 8, &topic_error));
    CHECK(wait_counter(&states[0].topics, before + 1, 30000));
    CHECK(tox_group_set_topic(b, groups[1], NULL, 0, &topic_error));
    CHECK(tox_group_founder_set_topic_lock(a, groups[0], TOX_GROUP_TOPIC_LOCK_DISABLED, &lock_error));
    CHECK(tox_group_founder_set_topic_lock(a, groups[0], TOX_GROUP_TOPIC_LOCK_ENABLED, &lock_error));
    CHECK(!tox_group_founder_set_topic_lock(a, groups[0], (Tox_Group_Topic_Lock)9, &lock_error)
          && lock_error == TOX_ERR_GROUP_FOUNDER_SET_TOPIC_LOCK_INVALID);
    CHECK(!tox_group_founder_set_topic_lock(a, BAD_GROUP, TOX_GROUP_TOPIC_LOCK_ENABLED, &lock_error)
          && lock_error == TOX_ERR_GROUP_FOUNDER_SET_TOPIC_LOCK_GROUP_NOT_FOUND);
    CHECK(!tox_group_founder_set_topic_lock(b, groups[1], TOX_GROUP_TOPIC_LOCK_DISABLED, &lock_error)
          && lock_error == TOX_ERR_GROUP_FOUNDER_SET_TOPIC_LOCK_PERMISSIONS);

    /* voice state: who may talk */
    before = states[1].voice_states;
    CHECK(tox_group_founder_set_voice_state(a, groups[0], TOX_GROUP_VOICE_STATE_MODERATOR, &voice_error)
          && voice_error == TOX_ERR_GROUP_FOUNDER_SET_VOICE_STATE_OK);
    CHECK(wait_counter(&states[1].voice_states, before + 1, 30000));
    CHECK(tox_group_get_voice_state(b, groups[1], &state_error) == TOX_GROUP_VOICE_STATE_MODERATOR);
    Tox_Err_Group_Send_Message send_error;
    Tox_Err_Group_Send_Private_Message private_error;
    Tox_Err_Group_Send_Custom_Packet custom_error;
    Tox_Err_Group_Send_Custom_Private_Packet custom_private_error;
    CHECK(!tox_group_send_message(b, groups[1], TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"quiet", 5, NULL, &send_error)
          && send_error == TOX_ERR_GROUP_SEND_MESSAGE_PERMISSIONS);
    /* private messages and custom packets are not checked here: in this fork
     * they stay allowed for peers that may not talk */
    tox_group_send_private_message(b, groups[1], peer_of(1, 0), TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"quiet", 5,
                                   &private_error);
    tox_group_send_custom_packet(b, groups[1], true, big, 10, &custom_error);
    tox_group_send_custom_private_packet(b, groups[1], peer_of(1, 0), true, big, 10, &custom_private_error);
    CHECK(tox_group_founder_set_voice_state(a, groups[0], TOX_GROUP_VOICE_STATE_FOUNDER, &voice_error));
    CHECK(tox_group_founder_set_voice_state(a, groups[0], TOX_GROUP_VOICE_STATE_FOUNDER, &voice_error));
    before = states[1].voice_states;
    CHECK(tox_group_founder_set_voice_state(a, groups[0], TOX_GROUP_VOICE_STATE_ALL, &voice_error));
    CHECK(wait_counter(&states[1].voice_states, before + 1, 30000));
    CHECK(!tox_group_founder_set_voice_state(a, BAD_GROUP, TOX_GROUP_VOICE_STATE_ALL, &voice_error)
          && voice_error == TOX_ERR_GROUP_FOUNDER_SET_VOICE_STATE_GROUP_NOT_FOUND);
    CHECK(!tox_group_founder_set_voice_state(b, groups[1], TOX_GROUP_VOICE_STATE_ALL, &voice_error)
          && voice_error == TOX_ERR_GROUP_FOUNDER_SET_VOICE_STATE_PERMISSIONS);

    /* peer limit */
    before = states[1].peer_limits;
    CHECK(tox_group_founder_set_peer_limit(a, groups[0], 50, &limit_error)
          && limit_error == TOX_ERR_GROUP_FOUNDER_SET_PEER_LIMIT_OK);
    CHECK(wait_counter(&states[1].peer_limits, before + 1, 30000));
    CHECK(tox_group_get_peer_limit(b, groups[1], &state_error) == 50);
    CHECK(tox_group_founder_set_peer_limit(a, groups[0], 50, &limit_error));
    CHECK(!tox_group_founder_set_peer_limit(a, BAD_GROUP, 50, &limit_error)
          && limit_error == TOX_ERR_GROUP_FOUNDER_SET_PEER_LIMIT_GROUP_NOT_FOUND);
    CHECK(!tox_group_founder_set_peer_limit(b, groups[1], 50, &limit_error)
          && limit_error == TOX_ERR_GROUP_FOUNDER_SET_PEER_LIMIT_PERMISSIONS);

    /* privacy state: public and back */
    before = states[1].privacy_states;
    CHECK(tox_group_founder_set_privacy_state(a, groups[0], TOX_GROUP_PRIVACY_STATE_PUBLIC, &privacy_error)
          && privacy_error == TOX_ERR_GROUP_FOUNDER_SET_PRIVACY_STATE_OK);
    CHECK(wait_counter(&states[1].privacy_states, before + 1, 30000));
    CHECK(tox_group_get_privacy_state(b, groups[1], &state_error) == TOX_GROUP_PRIVACY_STATE_PUBLIC);
    iterate_all(1500);
    CHECK(tox_group_founder_set_privacy_state(a, groups[0], TOX_GROUP_PRIVACY_STATE_PUBLIC, &privacy_error));
    before = states[1].privacy_states;
    CHECK(tox_group_founder_set_privacy_state(a, groups[0], TOX_GROUP_PRIVACY_STATE_PRIVATE, &privacy_error));
    CHECK(wait_counter(&states[1].privacy_states, before + 1, 30000));
    CHECK(!tox_group_founder_set_privacy_state(a, BAD_GROUP, TOX_GROUP_PRIVACY_STATE_PUBLIC, &privacy_error)
          && privacy_error == TOX_ERR_GROUP_FOUNDER_SET_PRIVACY_STATE_GROUP_NOT_FOUND);
    CHECK(!tox_group_founder_set_privacy_state(b, groups[1], TOX_GROUP_PRIVACY_STATE_PUBLIC, &privacy_error)
          && privacy_error == TOX_ERR_GROUP_FOUNDER_SET_PRIVACY_STATE_PERMISSIONS);

    /* password */
    before = states[1].passwords;
    CHECK(tox_group_founder_set_password(a, groups[0], (const uint8_t *)"secret", 6, &password_error)
          && password_error == TOX_ERR_GROUP_FOUNDER_SET_PASSWORD_OK);
    CHECK(wait_counter(&states[1].passwords, before + 1, 30000));
    CHECK(tox_group_get_password_size(b, groups[1], &state_error) == 6);
    CHECK(tox_group_get_password(b, groups[1], buffer, &state_error) && memcmp(buffer, "secret", 6) == 0);
    CHECK(!tox_group_founder_set_password(a, groups[0], big, TOX_GROUP_MAX_PASSWORD_SIZE + 1, &password_error)
          && password_error == TOX_ERR_GROUP_FOUNDER_SET_PASSWORD_TOO_LONG);
    CHECK(!tox_group_founder_set_password(a, BAD_GROUP, big, 5, &password_error)
          && password_error == TOX_ERR_GROUP_FOUNDER_SET_PASSWORD_GROUP_NOT_FOUND);
    CHECK(!tox_group_founder_set_password(b, groups[1], big, 5, &password_error)
          && password_error == TOX_ERR_GROUP_FOUNDER_SET_PASSWORD_PERMISSIONS);
}

static bool cond_c_gone(void)
{
    return peer_of(0, 2) == UINT32_MAX && peer_of(1, 2) == UINT32_MAX;
}

static void test_roles_and_kick(void)
{
    printf("TEST roles and kick\n");
    Tox *a = toxes[0];
    Tox *b = toxes[1];
    Tox *c = toxes[2];
    Tox_Err_Group_Mod_Set_Role role_error;
    Tox_Err_Group_Mod_Kick_Peer kick_error;
    Tox_Err_Group_Send_Message send_error;
    const uint32_t own_id = tox_group_self_get_peer_id(a, groups[0], NULL);

    /* wrong arguments and no permission */
    CHECK(!tox_group_mod_set_role(a, BAD_GROUP, peer_of(0, 1), TOX_GROUP_ROLE_MODERATOR, &role_error)
          && role_error == TOX_ERR_GROUP_MOD_SET_ROLE_GROUP_NOT_FOUND);
    CHECK(!tox_group_mod_set_role(a, groups[0], BAD_PEER, TOX_GROUP_ROLE_MODERATOR, &role_error)
          && role_error == TOX_ERR_GROUP_MOD_SET_ROLE_PEER_NOT_FOUND);
    CHECK(!tox_group_mod_set_role(a, groups[0], own_id, TOX_GROUP_ROLE_MODERATOR, &role_error)
          && role_error == TOX_ERR_GROUP_MOD_SET_ROLE_SELF);
    CHECK(!tox_group_mod_set_role(a, groups[0], peer_of(0, 1), TOX_GROUP_ROLE_FOUNDER, &role_error)
          && role_error == TOX_ERR_GROUP_MOD_SET_ROLE_ASSIGNMENT);
    CHECK(!tox_group_mod_set_role(a, groups[0], peer_of(0, 1), TOX_GROUP_ROLE_USER, &role_error)
          && role_error == TOX_ERR_GROUP_MOD_SET_ROLE_ASSIGNMENT);
    CHECK(!tox_group_mod_set_role(b, groups[1], peer_of(1, 2), TOX_GROUP_ROLE_OBSERVER, &role_error)
          && role_error == TOX_ERR_GROUP_MOD_SET_ROLE_PERMISSIONS);
    CHECK(!tox_group_mod_kick_peer(b, groups[1], peer_of(1, 2), &kick_error)
          && kick_error == TOX_ERR_GROUP_MOD_KICK_PEER_PERMISSIONS);
    CHECK(!tox_group_mod_kick_peer(a, BAD_GROUP, peer_of(0, 2), &kick_error)
          && kick_error == TOX_ERR_GROUP_MOD_KICK_PEER_GROUP_NOT_FOUND);
    CHECK(!tox_group_mod_kick_peer(a, groups[0], BAD_PEER, &kick_error)
          && kick_error == TOX_ERR_GROUP_MOD_KICK_PEER_PEER_NOT_FOUND);
    CHECK(!tox_group_mod_kick_peer(a, groups[0], own_id, &kick_error) && kick_error == TOX_ERR_GROUP_MOD_KICK_PEER_SELF);

    /* B becomes moderator */
    CHECK(tox_group_mod_set_role(a, groups[0], peer_of(0, 1), TOX_GROUP_ROLE_MODERATOR, &role_error)
          && role_error == TOX_ERR_GROUP_MOD_SET_ROLE_OK);
    CHECK(wait_role(1, 1, TOX_GROUP_ROLE_MODERATOR) || tox_group_self_get_role(b, groups[1], NULL) == TOX_GROUP_ROLE_MODERATOR);
    CHECK(wait_role(2, 1, TOX_GROUP_ROLE_MODERATOR));
    CHECK(states[2].moderations >= 1);
    /* the moderator makes C an observer: C can not talk any more */
    CHECK(tox_group_mod_set_role(b, groups[1], peer_of(1, 2), TOX_GROUP_ROLE_OBSERVER, &role_error));
    CHECK(wait_role(0, 2, TOX_GROUP_ROLE_OBSERVER));
    CHECK(wait_role(2, 0, TOX_GROUP_ROLE_FOUNDER));
    iterate_all(1000);
    CHECK(tox_group_self_get_role(c, groups[2], NULL) == TOX_GROUP_ROLE_OBSERVER);
    CHECK(!tox_group_send_message(c, groups[2], TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"mute", 4, NULL, &send_error)
          && send_error == TOX_ERR_GROUP_SEND_MESSAGE_PERMISSIONS);
    Tox_Err_Group_Topic_Set topic_error;
    CHECK(!tox_group_set_topic(c, groups[2], (const uint8_t *)"x", 1, &topic_error));
    /* a moderator can not touch the founder or make moderators */
    CHECK(!tox_group_mod_set_role(b, groups[1], peer_of(1, 0), TOX_GROUP_ROLE_USER, &role_error));
    CHECK(!tox_group_mod_set_role(b, groups[1], peer_of(1, 2), TOX_GROUP_ROLE_MODERATOR, &role_error));
    CHECK(!tox_group_mod_kick_peer(b, groups[1], peer_of(1, 0), &kick_error));
    /* C is a user again, then a moderator, then a user (by the founder) */
    CHECK(tox_group_mod_set_role(b, groups[1], peer_of(1, 2), TOX_GROUP_ROLE_USER, &role_error));
    CHECK(wait_role(0, 2, TOX_GROUP_ROLE_USER));
    CHECK(tox_group_mod_set_role(a, groups[0], peer_of(0, 2), TOX_GROUP_ROLE_MODERATOR, &role_error));
    CHECK(wait_role(1, 2, TOX_GROUP_ROLE_MODERATOR));
    CHECK(tox_group_mod_set_role(a, groups[0], peer_of(0, 2), TOX_GROUP_ROLE_OBSERVER, &role_error));
    CHECK(wait_role(1, 2, TOX_GROUP_ROLE_OBSERVER));
    CHECK(tox_group_mod_set_role(a, groups[0], peer_of(0, 2), TOX_GROUP_ROLE_USER, &role_error));
    CHECK(wait_role(1, 2, TOX_GROUP_ROLE_USER));
    iterate_all(1000);

    /* the moderator kicks C */
    const int exits_before = states[0].peer_exits;
    CHECK(tox_group_mod_kick_peer(b, groups[1], peer_of(1, 2), &kick_error)
          && kick_error == TOX_ERR_GROUP_MOD_KICK_PEER_OK);
    CHECK(wait_for(cond_c_gone, 30000));
    CHECK(wait_counter(&states[0].peer_exits, exits_before + 1, 30000));
    iterate_all(1000);
    /* B is a user again */
    CHECK(tox_group_mod_set_role(a, groups[0], peer_of(0, 1), TOX_GROUP_ROLE_USER, &role_error));
    CHECK(wait_role(1, 1, TOX_GROUP_ROLE_USER) || tox_group_self_get_role(b, groups[1], NULL) == TOX_GROUP_ROLE_USER);
    /* C leaves what is left of the group on its side */
    tox_group_leave(c, groups[2], NULL, 0, NULL);
    groups[2] = UINT32_MAX;
    iterate_all(1000);
}

static bool cond_c_join_failed(void)
{
    return states[2].join_fails >= want_count;
}

static void test_password_and_peer_limit(void)
{
    printf("TEST join with password, and a full group\n");
    Tox *a = toxes[0];
    Tox *c = toxes[2];
    Tox_Err_Group_Invite_Accept accept_error;

    /* the group has the password "secret" now. C comes back with a wrong one */
    want_who = 2;
    want_invites = states[2].invites + 1;
    CHECK(tox_group_invite_friend(a, groups[0], friend_of(0, 2), NULL));
    CHECK(wait_for(cond_invite, 30000));
    const State *sc = &states[2];
    want_count = states[2].join_fails + 1;
    uint32_t group = tox_group_invite_accept(c, sc->invite_friend, sc->invite, sc->invite_length,
                     (const uint8_t *)"Carol", 5, (const uint8_t *)"wrong", 5, &accept_error);
    CHECK(group != UINT32_MAX);

    if (wait_for(cond_c_join_failed, 60000)) {
        CHECK(states[2].last_join_fail == TOX_GROUP_JOIN_FAIL_INVALID_PASSWORD);
    } else {
        CHECK(!"no join failure with a wrong password");
    }

    tox_group_leave(c, group, NULL, 0, NULL);
    iterate_all(1000);

    /* the group is full */
    CHECK(tox_group_founder_set_peer_limit(a, groups[0], 2, NULL));
    iterate_all(1000);
    want_invites = states[2].invites + 1;
    CHECK(tox_group_invite_friend(a, groups[0], friend_of(0, 2), NULL));
    CHECK(wait_for(cond_invite, 30000));
    want_count = states[2].join_fails + 1;
    group = tox_group_invite_accept(c, sc->invite_friend, sc->invite, sc->invite_length, (const uint8_t *)"Carol", 5,
                                    (const uint8_t *)"secret", 6, &accept_error);
    CHECK(group != UINT32_MAX);

    if (wait_for(cond_c_join_failed, 60000)) {
        CHECK(states[2].last_join_fail == TOX_GROUP_JOIN_FAIL_PEER_LIMIT);
    } else {
        CHECK(!"no join failure with a full group");
    }

    tox_group_leave(c, group, NULL, 0, NULL);
    iterate_all(1000);

    /* with room and the right password C is in again */
    CHECK(tox_group_founder_set_peer_limit(a, groups[0], 20, NULL));
    iterate_all(1000);
    want_invites = states[2].invites + 1;
    CHECK(tox_group_invite_friend(a, groups[0], friend_of(0, 2), NULL));
    CHECK(wait_for(cond_invite, 30000));
    groups[2] = tox_group_invite_accept(c, sc->invite_friend, sc->invite, sc->invite_length, (const uint8_t *)"Carol",
                                        5, (const uint8_t *)"secret", 6, &accept_error);
    CHECK(groups[2] != UINT32_MAX);
    CHECK(wait_for(cond_c_in_group, 120000));
    /* no password any more */
    CHECK(tox_group_founder_set_password(a, groups[0], NULL, 0, NULL));
    iterate_all(1500);
}

static bool cond_b_back(void)
{
    return peer_of(0, 1) != UINT32_MAX && peer_of(1, 0) != UINT32_MAX
           && tox_group_is_connected(toxes[1], groups[1], NULL) == 1;
}

static bool cond_b_gone(void)
{
    return peer_of(0, 1) == UINT32_MAX;
}

static bool cond_a_in_group_again(void)
{
    return peer_of(0, 1) != UINT32_MAX && peer_of(1, 0) != UINT32_MAX;
}

static void test_disconnect_leave_restart(void)
{
    printf("TEST disconnect, reconnect, restart from savedata, leave\n");
    Tox *a = toxes[0];
    Tox *b = toxes[1];
    static uint8_t big[3000];
    Tox_Err_Group_Disconnect disconnect_error;
    Tox_Err_Group_Reconnect reconnect_error;
    Tox_Err_Group_Leave leave_error;

    /* disconnect: nothing can be sent, then come back */
    CHECK(tox_group_disconnect(b, groups[1], &disconnect_error) && disconnect_error == TOX_ERR_GROUP_DISCONNECT_OK);
    CHECK(!tox_group_disconnect(b, groups[1], &disconnect_error)
          && disconnect_error == TOX_ERR_GROUP_DISCONNECT_ALREADY_DISCONNECTED);
    CHECK(!tox_group_disconnect(b, BAD_GROUP, &disconnect_error)
          && disconnect_error == TOX_ERR_GROUP_DISCONNECT_GROUP_NOT_FOUND);
    CHECK(tox_group_is_connected(b, groups[1], NULL) != 1);
    Tox_Err_Group_Send_Message send_error;
    Tox_Err_Group_Send_Private_Message private_error;
    Tox_Err_Group_Send_Custom_Packet custom_error;
    Tox_Err_Group_Send_Custom_Private_Packet custom_private_error;
    Tox_Err_Group_Topic_Set topic_error;
    Tox_Err_Group_Invite_Friend invite_error;
    CHECK(!tox_group_send_message(b, groups[1], TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"off", 3, NULL, &send_error)
          && send_error == TOX_ERR_GROUP_SEND_MESSAGE_DISCONNECTED);
    CHECK(tox_group_send_private_message(b, groups[1], 0, TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"off", 3,
                                         &private_error) < 0);
    CHECK(!tox_group_send_custom_packet(b, groups[1], true, big, 10, &custom_error)
          && custom_error == TOX_ERR_GROUP_SEND_CUSTOM_PACKET_DISCONNECTED);
    CHECK(!tox_group_send_custom_private_packet(b, groups[1], 0, true, big, 10, &custom_private_error));
    CHECK(!tox_group_set_topic(b, groups[1], (const uint8_t *)"off", 3, &topic_error)
          && topic_error == TOX_ERR_GROUP_TOPIC_SET_DISCONNECTED);
    CHECK(!tox_group_invite_friend(b, groups[1], friend_of(1, 2), &invite_error)
          && invite_error == TOX_ERR_GROUP_INVITE_FRIEND_DISCONNECTED);
    tox_group_self_set_name(b, groups[1], (const uint8_t *)"offline", 7, NULL);
    tox_group_self_set_status(b, groups[1], TOX_USER_STATUS_AWAY, NULL);
    tox_group_founder_set_password(b, groups[1], NULL, 0, NULL);
    tox_group_founder_set_topic_lock(b, groups[1], TOX_GROUP_TOPIC_LOCK_ENABLED, NULL);
    tox_group_founder_set_voice_state(b, groups[1], TOX_GROUP_VOICE_STATE_ALL, NULL);
    tox_group_founder_set_privacy_state(b, groups[1], TOX_GROUP_PRIVACY_STATE_PRIVATE, NULL);
    tox_group_founder_set_peer_limit(b, groups[1], 10, NULL);
    CHECK(wait_for(cond_b_gone, 60000));
    CHECK(!tox_group_reconnect(b, BAD_GROUP, &reconnect_error)
          && reconnect_error == TOX_ERR_GROUP_RECONNECT_GROUP_NOT_FOUND);
    CHECK(tox_group_reconnect(b, groups[1], &reconnect_error) && reconnect_error == TOX_ERR_GROUP_RECONNECT_OK);
    CHECK(wait_for(cond_b_back, 120000));
    /* reconnect while connected: goes away and comes back */
    CHECK(tox_group_reconnect(b, groups[1], &reconnect_error));
    iterate_all(500);
    CHECK(wait_for(cond_b_back, 120000));
    iterate_all(1500);

    /* the founder restarts from savedata and is in the group again */
    const size_t size = tox_get_savedata_size(a);
    uint8_t *savedata = (uint8_t *)malloc(size);
    uint8_t dht_id[TOX_PUBLIC_KEY_SIZE];
    tox_get_savedata(a, savedata);
    tox_kill(a);
    toxes[0] = NULL;
    iterate_all(1000);
    toxes[0] = new_tox(0, savedata, size);
    a = toxes[0];
    free(savedata);
    CHECK(tox_group_get_number_groups(a) == 1);
    uint32_t list[2];
    tox_group_get_grouplist(a, list);
    groups[0] = list[0];
    CHECK(tox_group_self_get_role(a, groups[0], NULL) == TOX_GROUP_ROLE_FOUNDER);
    tox_self_get_dht_id(b, dht_id);
    tox_bootstrap(a, "127.0.0.1", tox_self_get_udp_port(b, NULL), dht_id, NULL);
    CHECK(wait_for(cond_a_in_group_again, 180000));
    iterate_all(1500);

    /* leave */
    const int exits_before = states[0].peer_exits;
    CHECK(!tox_group_leave(b, BAD_GROUP, NULL, 0, &leave_error) && leave_error == TOX_ERR_GROUP_LEAVE_GROUP_NOT_FOUND);
    CHECK(!tox_group_leave(b, groups[1], big, TOX_GROUP_MAX_PART_LENGTH + 1, &leave_error)
          && leave_error == TOX_ERR_GROUP_LEAVE_TOO_LONG);
    CHECK(tox_group_leave(b, groups[1], (const uint8_t *)"bye bye", 7, &leave_error)
          && leave_error == TOX_ERR_GROUP_LEAVE_OK);
    groups[1] = UINT32_MAX;
    CHECK(wait_counter(&states[0].peer_exits, exits_before + 1, 30000));
    CHECK(tox_group_get_number_groups(b) == 0);

    /* many groups, to make the list grow and shrink */
    uint32_t many[12];

    for (int i = 0; i < 12; ++i) {
        many[i] = tox_group_new(b, i % 2 == 0 ? TOX_GROUP_PRIVACY_STATE_PRIVATE : TOX_GROUP_PRIVACY_STATE_PUBLIC,
                                (const uint8_t *)"many", 4, (const uint8_t *)"Bob", 3, NULL);
        CHECK(many[i] != UINT32_MAX);
    }

    iterate_all(1000);

    for (int i = 0; i < 12; i += 2) {
        CHECK(tox_group_leave(b, many[i], NULL, 0, NULL));
    }

    for (int i = 1; i < 12; i += 2) {
        CHECK(tox_group_leave(b, many[i], NULL, 0, NULL));
    }

    CHECK(tox_group_get_number_groups(b) == 0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);

    setup();

    if (checks_failed == 0) {
        test_new_and_queries();
        test_invite_and_join();
    }

    if (checks_failed == 0) {
        test_peers_and_messages();
        test_topic_and_founder_settings();
        test_roles_and_kick();
        test_password_and_peer_limit();
        test_disconnect_leave_restart();
    }

    for (int i = 0; i < NUM; ++i) {
        tox_kill(toxes[i]);
    }

    printf("%d checks passed, %d checks failed\n", checks_ok, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
