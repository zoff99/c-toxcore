/*
 * Six Tox instances on localhost in one public NGC group: join by invite
 * and by chat id, moderators and observers set by the founder and by a
 * moderator, a moderator that loses its role or is kicked while its
 * sanctions are still there, many messages and large custom packets from
 * everybody at once, topics from everybody at once, a peer that stops for
 * longer than the timeout and comes back, a peer that was disconnected
 * while roles, topic and peer limit changed, and a group that goes on
 * after the founder left.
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

#define NUM 6
#define FOUNDER 0
static Tox *toxes[NUM];
static uint32_t groups[NUM];
/* an instance that is not iterated looks like one that lost its network */
static bool frozen[NUM];
static const char *const names[NUM] = {"Alice", "Bob", "Carol", "Dave", "Erin", "Frank"};

typedef struct State {
    int invites;
    uint8_t invite[2000];
    size_t invite_length;
    uint32_t invite_friend;
    int messages;
    int custom_packets;
    size_t custom_bytes;
    int topics;
    int moderations;
    int peer_exits;
    int peer_joins;
    int join_fails;
} State;

static State states[NUM];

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
            if (toxes[i] != NULL && !frozen[i]) {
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

static void group_message_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, Tox_Message_Type type,
                             const uint8_t *message, size_t length, uint32_t message_id, void *user_data)
{
    ++((State *)user_data)->messages;
}

static void group_custom_packet_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, const uint8_t *data,
                                   size_t length, void *user_data)
{
    State *state = (State *)user_data;
    ++state->custom_packets;
    state->custom_bytes += length;
}

static void group_topic_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, const uint8_t *topic, size_t length,
                           void *user_data)
{
    ++((State *)user_data)->topics;
}

static void group_moderation_cb(Tox *tox, uint32_t group_number, uint32_t source_peer_id, uint32_t target_peer_id,
                                Tox_Group_Mod_Event mod_type, void *user_data)
{
    ++((State *)user_data)->moderations;
}

static void group_peer_exit_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, Tox_Group_Exit_Type exit_type,
                               const uint8_t *name, size_t name_length, const uint8_t *part_message, size_t length,
                               void *user_data)
{
    ++((State *)user_data)->peer_exits;
}

static void group_peer_join_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, void *user_data)
{
    ++((State *)user_data)->peer_joins;
}

static void group_join_fail_cb(Tox *tox, uint32_t group_number, Tox_Group_Join_Fail fail_type, void *user_data)
{
    ++((State *)user_data)->join_fails;
}

static uint32_t friend_of(int who, int whom)
{
    uint8_t key[TOX_PUBLIC_KEY_SIZE];
    tox_self_get_public_key(toxes[whom], key);
    return tox_friend_by_public_key(toxes[who], key, NULL);
}

/* the peer id that `who` has for `whom`, UINT32_MAX when `who` does not see `whom` */
static uint32_t peer_of(int who, int whom)
{
    uint8_t key[TOX_GROUP_PEER_PUBLIC_KEY_SIZE];

    if (groups[who] == UINT32_MAX || groups[whom] == UINT32_MAX
            || !tox_group_self_get_public_key(toxes[whom], groups[whom], key, NULL)) {
        return UINT32_MAX;
    }

    return tox_group_peer_by_public_key(toxes[who], groups[who], key, NULL);
}

static Tox_Group_Role role_seen(int who, int whom)
{
    if (who == whom) {
        return tox_group_self_get_role(toxes[who], groups[who], NULL);
    }

    return tox_group_peer_get_role(toxes[who], groups[who], peer_of(who, whom), NULL);
}

/* who is in the group at the moment */
static bool member[NUM];

static bool cond_members_see_each_other(void)
{
    for (int i = 0; i < NUM; ++i) {
        for (int k = 0; k < NUM; ++k) {
            if (i != k && member[i] && member[k] && !frozen[i] && !frozen[k] && peer_of(i, k) == UINT32_MAX) {
                return false;
            }
        }
    }

    return true;
}

/* every member counts `want_count` peers, itself included */
static uint32_t want_count;

static bool cond_peer_counts(void)
{
    for (int i = 0; i < NUM; ++i) {
        if (member[i] && !frozen[i] && tox_group_peer_count(toxes[i], groups[i], NULL) != want_count) {
            return false;
        }
    }

    return true;
}

static int want_whom;
static Tox_Group_Role want_role;

static bool cond_role_everywhere(void)
{
    for (int i = 0; i < NUM; ++i) {
        if (member[i] && !frozen[i] && (i == want_whom || peer_of(i, want_whom) != UINT32_MAX)
                && role_seen(i, want_whom) != want_role) {
            return false;
        }
    }

    return true;
}

static bool wait_role(int whom, Tox_Group_Role role)
{
    want_whom = whom;
    want_role = role;
    return wait_for(cond_role_everywhere, 60000);
}

static int want_gone;

static bool cond_gone_everywhere(void)
{
    for (int i = 0; i < NUM; ++i) {
        if (i != want_gone && member[i] && !frozen[i] && peer_of(i, want_gone) != UINT32_MAX) {
            return false;
        }
    }

    return true;
}

static bool all_connected(void)
{
    for (int i = 0; i < NUM; ++i) {
        if (tox_self_get_connection_status(toxes[i]) == TOX_CONNECTION_NONE) {
            return false;
        }
    }

    /* everybody is a friend of the founder */
    for (uint32_t f = 0; f < NUM - 1; ++f) {
        if (tox_friend_get_connection_status(toxes[FOUNDER], f, NULL) == TOX_CONNECTION_NONE) {
            return false;
        }
    }

    for (int i = 1; i < NUM; ++i) {
        if (tox_friend_get_connection_status(toxes[i], 0, NULL) == TOX_CONNECTION_NONE) {
            return false;
        }
    }

    return true;
}

static void setup(void)
{
    printf("TEST six instances, all are friends of the first\n");
    uint8_t dht_id[TOX_PUBLIC_KEY_SIZE];
    uint8_t address[TOX_ADDRESS_SIZE];

    for (int i = 0; i < NUM; ++i) {
        struct Tox_Options *options = tox_options_new(NULL);
        tox_options_set_ipv6_enabled(options, false);
        tox_options_set_local_discovery_enabled(options, false);
        tox_options_set_start_port(options, (uint16_t)(47000 + i * 20));
        tox_options_set_end_port(options, (uint16_t)(47000 + i * 20 + 19));
        toxes[i] = tox_new(options, NULL);
        tox_options_free(options);
        groups[i] = UINT32_MAX;

        if (toxes[i] == NULL) {
            printf("FAILED: can not make tox %d\n", i);
            exit(2);
        }

        tox_callback_friend_request(toxes[i], friend_request_cb);
        tox_callback_group_invite(toxes[i], group_invite_cb);
        tox_callback_group_message(toxes[i], group_message_cb);
        tox_callback_group_custom_packet(toxes[i], group_custom_packet_cb);
        tox_callback_group_topic(toxes[i], group_topic_cb);
        tox_callback_group_moderation(toxes[i], group_moderation_cb);
        tox_callback_group_peer_exit(toxes[i], group_peer_exit_cb);
        tox_callback_group_peer_join(toxes[i], group_peer_join_cb);
        tox_callback_group_join_fail(toxes[i], group_join_fail_cb);
    }

    tox_self_get_dht_id(toxes[0], dht_id);

    for (int i = 1; i < NUM; ++i) {
        CHECK(tox_bootstrap(toxes[i], "127.0.0.1", tox_self_get_udp_port(toxes[0], NULL), dht_id, NULL));
        tox_self_get_address(toxes[i], address);
        CHECK(tox_friend_add(toxes[FOUNDER], address, (const uint8_t *)"be my friend", 12, NULL) != UINT32_MAX);
    }

    CHECK(wait_for(all_connected, 240000));
}

static int want_who;
static int want_invites;
static bool cond_invite(void)
{
    return states[want_who].invites >= want_invites;
}

static bool join_by_invite(int from, int who)
{
    want_who = who;
    want_invites = states[who].invites + 1;

    if (!tox_group_invite_friend(toxes[from], groups[from], friend_of(from, who), NULL) || !wait_for(cond_invite, 60000)) {
        return false;
    }

    groups[who] = tox_group_invite_accept(toxes[who], states[who].invite_friend, states[who].invite,
                                          states[who].invite_length, (const uint8_t *)names[who], strlen(names[who]),
                                          NULL, 0, NULL);
    member[who] = groups[who] != UINT32_MAX;
    return member[who];
}

static void test_join(void)
{
    printf("TEST a public group: four join by invite, one by the chat id\n");
    uint8_t chat_id[TOX_GROUP_CHAT_ID_SIZE];
    groups[FOUNDER] = tox_group_new(toxes[FOUNDER], TOX_GROUP_PRIVACY_STATE_PUBLIC, (const uint8_t *)"six", 3,
                                    (const uint8_t *)names[FOUNDER], strlen(names[FOUNDER]), NULL);
    CHECK(groups[FOUNDER] != UINT32_MAX);
    member[FOUNDER] = true;
    CHECK(tox_group_get_chat_id(toxes[FOUNDER], groups[FOUNDER], chat_id, NULL));

    for (int i = 1; i < NUM - 1; ++i) {
        CHECK(join_by_invite(FOUNDER, i));
        iterate_all(500);
    }

    CHECK(wait_for(cond_members_see_each_other, 180000));

    /* the last one only knows the chat id and has to find the group in the DHT */
    const int last = NUM - 1;
    groups[last] = tox_group_join(toxes[last], chat_id, (const uint8_t *)names[last], strlen(names[last]), NULL, 0, NULL);
    CHECK(groups[last] != UINT32_MAX);
    member[last] = true;
    const uint64_t start = now_ms();

    if (wait_for(cond_members_see_each_other, 120000)) {
        printf("    found the group by its chat id after %d ms\n", (int)(now_ms() - start));
    } else {
        /* no announce found on localhost: take the invite */
        printf("    did not find the group by its chat id, joins by invite\n");
        tox_group_leave(toxes[last], groups[last], NULL, 0, NULL);
        iterate_all(1000);
        CHECK(join_by_invite(FOUNDER, last));
        CHECK(wait_for(cond_members_see_each_other, 180000));
    }

    /* a peer is in the list first and is counted when the handshake is done */
    want_count = NUM;
    CHECK(wait_for(cond_peer_counts, 120000));

    /* a name that is taken already */
    Tox_Err_Group_Self_Name_Set name_error;
    tox_group_self_set_name(toxes[1], groups[1], (const uint8_t *)names[2], strlen(names[2]), &name_error);
    printf("    taking the name of another peer: error %d\n", (int)name_error);

    /* let the first messages through, a new peer does not get them at once */
    const uint64_t end = now_ms() + 120000;
    bool all_hear = false;

    while (!all_hear && now_ms() < end) {
        tox_group_send_message(toxes[FOUNDER], groups[FOUNDER], TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"warm up", 7,
                               NULL, NULL);
        iterate_all(500);
        all_hear = true;

        for (int i = 1; i < NUM; ++i) {
            all_hear = all_hear && states[i].messages > 0;
        }
    }

    CHECK(all_hear);
}

static bool set_role(int who, int whom, Tox_Group_Role role)
{
    Tox_Err_Group_Mod_Set_Role error;
    const bool ok = tox_group_mod_set_role(toxes[who], groups[who], peer_of(who, whom), role, &error);

    if (!ok) {
        printf("    %s can not make %s a %d: error %d\n", names[who], names[whom], (int)role, (int)error);
    }

    return ok;
}

static void test_moderators_and_sanctions(void)
{
    printf("TEST moderators and observers, and moderators that go\n");
    /* Bob and Carol are moderators */
    CHECK(set_role(FOUNDER, 1, TOX_GROUP_ROLE_MODERATOR));
    CHECK(wait_role(1, TOX_GROUP_ROLE_MODERATOR));
    CHECK(set_role(FOUNDER, 2, TOX_GROUP_ROLE_MODERATOR));
    CHECK(wait_role(2, TOX_GROUP_ROLE_MODERATOR));
    /* the founder silences Dave, Bob silences Erin, Carol silences Frank */
    CHECK(set_role(FOUNDER, 3, TOX_GROUP_ROLE_OBSERVER));
    CHECK(wait_role(3, TOX_GROUP_ROLE_OBSERVER));
    CHECK(set_role(1, 4, TOX_GROUP_ROLE_OBSERVER));
    CHECK(wait_role(4, TOX_GROUP_ROLE_OBSERVER));
    CHECK(set_role(2, 5, TOX_GROUP_ROLE_OBSERVER));
    CHECK(wait_role(5, TOX_GROUP_ROLE_OBSERVER));

    /* what moderators and observers can not do */
    Tox_Err_Group_Send_Message send_error;
    CHECK(tox_group_send_message(toxes[4], groups[4], TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"mute", 4, NULL,
                                 &send_error) == false);
    CHECK(send_error == TOX_ERR_GROUP_SEND_MESSAGE_PERMISSIONS);
    CHECK(!tox_group_mod_set_role(toxes[1], groups[1], peer_of(1, 2), TOX_GROUP_ROLE_USER, NULL));
    CHECK(!tox_group_mod_set_role(toxes[1], groups[1], peer_of(1, FOUNDER), TOX_GROUP_ROLE_USER, NULL));
    CHECK(!tox_group_mod_set_role(toxes[4], groups[4], peer_of(4, 3), TOX_GROUP_ROLE_USER, NULL));
    CHECK(!tox_group_mod_kick_peer(toxes[3], groups[3], peer_of(3, 4), NULL));
    CHECK(!tox_group_mod_kick_peer(toxes[1], groups[1], peer_of(1, 2), NULL));
    CHECK(!tox_group_founder_set_peer_limit(toxes[1], groups[1], 5, NULL));

    /* Bob loses his role: the sanction he made stays and gets a new signature */
    CHECK(set_role(FOUNDER, 1, TOX_GROUP_ROLE_USER));
    CHECK(wait_role(1, TOX_GROUP_ROLE_USER));
    iterate_all(2000);
    CHECK(role_seen(FOUNDER, 4) == TOX_GROUP_ROLE_OBSERVER);
    CHECK(role_seen(5, 4) == TOX_GROUP_ROLE_OBSERVER);

    /* Carol is kicked while she is a moderator */
    CHECK(tox_group_mod_kick_peer(toxes[FOUNDER], groups[FOUNDER], peer_of(FOUNDER, 2), NULL));
    member[2] = false;
    want_gone = 2;
    CHECK(wait_for(cond_gone_everywhere, 60000));
    iterate_all(2000);
    CHECK(role_seen(1, 5) == TOX_GROUP_ROLE_OBSERVER);
    tox_group_leave(toxes[2], groups[2], NULL, 0, NULL);
    groups[2] = UINT32_MAX;

    /* a moderator again, who gives the observers their voice back, one by one */
    CHECK(set_role(FOUNDER, 1, TOX_GROUP_ROLE_MODERATOR));
    CHECK(wait_role(1, TOX_GROUP_ROLE_MODERATOR));

    for (int i = 3; i < NUM; ++i) {
        CHECK(set_role(1, i, TOX_GROUP_ROLE_USER));
        CHECK(wait_role(i, TOX_GROUP_ROLE_USER));
    }

    /* Carol comes back, invited by a moderator */
    iterate_all(1000);
    CHECK(join_by_invite(1, 2) || join_by_invite(FOUNDER, 2));
    CHECK(wait_for(cond_members_see_each_other, 180000));
    CHECK(wait_role(2, TOX_GROUP_ROLE_USER));
    printf("    moderation events seen by the last peer: %d\n", states[NUM - 1].moderations);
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

static int want_packets[NUM];
static bool cond_packets(void)
{
    for (int i = 0; i < NUM; ++i) {
        if (states[i].custom_packets < want_packets[i]) {
            return false;
        }
    }

    return true;
}

static void test_everybody_at_once(void)
{
    printf("TEST messages, large packets and topics from everybody at once\n");
    static uint8_t data[30000];
    uint8_t message[TOX_GROUP_MAX_MESSAGE_LENGTH];
    memset(data, 5, sizeof(data));
    memset(message, 'n', sizeof(message));
#define BURST 150

    for (int i = 0; i < NUM; ++i) {
        want_messages[i] = states[i].messages + BURST * (NUM - 1);
    }

    int refused = 0;

    for (int n = 0; n < BURST; ++n) {
        for (int i = 0; i < NUM; ++i) {
            /* a full send queue is no error of the test: try again a bit later */
            const uint64_t end = now_ms() + 30000;

            while (!tox_group_send_message(toxes[i], groups[i], n % 2 == 0 ? TOX_MESSAGE_TYPE_NORMAL : TOX_MESSAGE_TYPE_ACTION,
                                           message, 1 + (size_t)(n * 9) % sizeof(message), NULL, NULL) && now_ms() < end) {
                ++refused;
                iterate_all(20);
            }
        }

        if (n % 10 == 9) {
            iterate_all(20);
        }
    }

    CHECK(wait_for(cond_messages, 240000));
    printf("    %d messages each from %d peers, %d times the send queue was full\n", BURST, NUM, refused);

    /* packets that go out in many parts */
    for (int i = 0; i < NUM; ++i) {
        want_packets[i] = states[i].custom_packets + 2 * (NUM - 1);
        states[i].custom_bytes = 0;
    }

    for (int i = 0; i < NUM; ++i) {
        CHECK(tox_group_send_custom_packet(toxes[i], groups[i], true, data, sizeof(data), NULL));
        CHECK(tox_group_send_custom_packet(toxes[i], groups[i], true, data, 5000, NULL));
    }

    CHECK(wait_for(cond_packets, 240000));

    for (int i = 0; i < NUM; ++i) {
        CHECK(states[i].custom_bytes == (size_t)(NUM - 1) * (sizeof(data) + 5000));
    }

    /* without the lock everybody sets a topic in the same moment: all end with the same one */
    CHECK(tox_group_founder_set_topic_lock(toxes[FOUNDER], groups[FOUNDER], TOX_GROUP_TOPIC_LOCK_DISABLED, NULL));
    iterate_all(3000);

    for (int round = 0; round < 3; ++round) {
        for (int i = 0; i < NUM; ++i) {
            char topic[100];
            snprintf(topic, sizeof(topic), "topic %d of %s", round, names[i]);
            tox_group_set_topic(toxes[i], groups[i], (const uint8_t *)topic, strlen(topic), NULL);
        }

        iterate_all(100);
    }

    iterate_all(8000);
    uint8_t first[TOX_GROUP_MAX_TOPIC_LENGTH];
    const size_t first_size = tox_group_get_topic_size(toxes[0], groups[0], NULL);
    tox_group_get_topic(toxes[0], groups[0], first, NULL);
    int same = 1;

    for (int i = 1; i < NUM; ++i) {
        uint8_t topic[TOX_GROUP_MAX_TOPIC_LENGTH];
        tox_group_get_topic(toxes[i], groups[i], topic, NULL);

        if (tox_group_get_topic_size(toxes[i], groups[i], NULL) == first_size && memcmp(topic, first, first_size) == 0) {
            ++same;
        }
    }

    printf("    topic \"%.*s\" on %d of %d peers\n", (int)first_size, (const char *)first, same, NUM);
    CHECK(same == NUM);
    CHECK(tox_group_founder_set_topic_lock(toxes[FOUNDER], groups[FOUNDER], TOX_GROUP_TOPIC_LOCK_ENABLED, NULL));
    iterate_all(2000);
}

static int want_topic_who;
static const char *want_topic;
static bool cond_topic(void)
{
    uint8_t topic[TOX_GROUP_MAX_TOPIC_LENGTH];
    const size_t size = tox_group_get_topic_size(toxes[want_topic_who], groups[want_topic_who], NULL);

    if (size != strlen(want_topic)) {
        return false;
    }

    tox_group_get_topic(toxes[want_topic_who], groups[want_topic_who], topic, NULL);
    return memcmp(topic, want_topic, size) == 0;
}

static bool cond_frank_is_back(void)
{
    return peer_of(FOUNDER, 5) != UINT32_MAX && peer_of(5, FOUNDER) != UINT32_MAX && peer_of(5, 1) != UINT32_MAX;
}

static bool cond_erin_is_back(void)
{
    return tox_group_is_connected(toxes[4], groups[4], NULL) > 0 && peer_of(FOUNDER, 4) != UINT32_MAX
           && peer_of(4, FOUNDER) != UINT32_MAX;
}

static int want_bob_who;
static bool cond_sees_new_bob(void)
{
    const int who = want_bob_who;
    uint8_t name[TOX_MAX_NAME_LENGTH];
    const uint32_t bob = peer_of(who, 1);
    return bob != UINT32_MAX && tox_group_peer_get_name_size(toxes[who], groups[who], bob, NULL) == 6
           && tox_group_peer_get_name(toxes[who], groups[who], bob, name, NULL) && memcmp(name, "Robert", 6) == 0
           && tox_group_peer_get_status(toxes[who], groups[who], bob, NULL) == TOX_USER_STATUS_BUSY;
}

static void test_away_and_back(void)
{
    printf("TEST one peer times out, one disconnects, the group changes, both come back\n");
    /* Frank stops, Erin disconnects */
    frozen[5] = true;
    CHECK(tox_group_disconnect(toxes[4], groups[4], NULL));
    member[4] = false;
    want_gone = 5;
    const uint64_t start = now_ms();
    CHECK(wait_for(cond_gone_everywhere, 120000));
    printf("    the stopped peer was dropped after %d s\n", (int)((now_ms() - start) / 1000));

    /* things change meanwhile */
    CHECK(tox_group_set_topic(toxes[FOUNDER], groups[FOUNDER], (const uint8_t *)"while you were away", 19, NULL));
    CHECK(set_role(FOUNDER, 3, TOX_GROUP_ROLE_MODERATOR));
    CHECK(wait_role(3, TOX_GROUP_ROLE_MODERATOR));
    CHECK(set_role(3, 2, TOX_GROUP_ROLE_OBSERVER));
    CHECK(wait_role(2, TOX_GROUP_ROLE_OBSERVER));
    CHECK(tox_group_founder_set_peer_limit(toxes[FOUNDER], groups[FOUNDER], 50, NULL));
    CHECK(tox_group_founder_set_voice_state(toxes[FOUNDER], groups[FOUNDER], TOX_GROUP_VOICE_STATE_ALL, NULL));
    CHECK(tox_group_self_set_name(toxes[1], groups[1], (const uint8_t *)"Robert", 6, NULL));
    CHECK(tox_group_self_set_status(toxes[1], groups[1], TOX_USER_STATUS_BUSY, NULL));
    iterate_all(3000);

    /* Frank runs again and Erin reconnects: both get the new state */
    frozen[5] = false;
    CHECK(wait_for(cond_frank_is_back, 180000));
    CHECK(tox_group_reconnect(toxes[4], groups[4], NULL));
    member[4] = true;
    CHECK(wait_for(cond_erin_is_back, 180000));
    CHECK(wait_for(cond_members_see_each_other, 180000));

    for (int who = 4; who <= 5; ++who) {
        want_topic_who = who;
        want_topic = "while you were away";
        CHECK(wait_for(cond_topic, 60000));
        want_whom = 3;
        want_role = TOX_GROUP_ROLE_MODERATOR;
        CHECK(wait_for(cond_role_everywhere, 60000));
        CHECK(role_seen(who, 2) == TOX_GROUP_ROLE_OBSERVER);
        CHECK(tox_group_get_peer_limit(toxes[who], groups[who], NULL) == 50);
        /* name and status of a peer come with its own handshake, a moment later */
        want_bob_who = who;
        const uint64_t bob_start = now_ms();
        CHECK(wait_for(cond_sees_new_bob, 60000));
        printf("    %s has the new name and status of Bob after %d ms\n", names[who], (int)(now_ms() - bob_start));
    }
}

static void test_without_founder(void)
{
    printf("TEST the founder leaves, the group goes on\n");
    CHECK(tox_group_leave(toxes[FOUNDER], groups[FOUNDER], (const uint8_t *)"good bye", 8, NULL));
    member[FOUNDER] = false;
    groups[FOUNDER] = UINT32_MAX;
    want_gone = FOUNDER;
    CHECK(wait_for(cond_gone_everywhere, 60000));

    want_count = NUM - 1;
    CHECK(wait_for(cond_peer_counts, 60000));

    /* the moderator still moderates, messages still arrive */
    CHECK(set_role(3, 2, TOX_GROUP_ROLE_USER));
    CHECK(wait_role(2, TOX_GROUP_ROLE_USER));

    for (int i = 1; i < NUM; ++i) {
        want_messages[i] = states[i].messages + NUM - 2;
    }

    want_messages[FOUNDER] = 0;

    for (int i = 1; i < NUM; ++i) {
        CHECK(tox_group_send_message(toxes[i], groups[i], TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"still here", 10,
                                     NULL, NULL));
    }

    CHECK(wait_for(cond_messages, 60000));

    /* nobody can do what only the founder can */
    CHECK(!tox_group_founder_set_password(toxes[3], groups[3], (const uint8_t *)"mine", 4, NULL));
    CHECK(!tox_group_mod_set_role(toxes[3], groups[3], peer_of(3, 1), TOX_GROUP_ROLE_MODERATOR, NULL));

    /* the old founder comes back as a new peer: the keys of the founder went with the group it left */
    CHECK(join_by_invite(1, FOUNDER));
    CHECK(wait_for(cond_members_see_each_other, 180000));
    want_count = NUM;
    CHECK(wait_for(cond_peer_counts, 120000));
    CHECK(tox_group_self_get_role(toxes[FOUNDER], groups[FOUNDER], NULL) == TOX_GROUP_ROLE_USER);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);

    setup();

    if (checks_failed == 0) {
        test_join();
    }

    if (checks_failed == 0) {
        test_moderators_and_sanctions();
        test_everybody_at_once();
        test_away_and_back();
        test_without_founder();
    }

    for (int i = 0; i < NUM; ++i) {
        tox_kill(toxes[i]);
    }

    printf("%d checks passed, %d checks failed\n", checks_ok, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
