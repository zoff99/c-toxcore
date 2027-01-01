/*
 * Two Tox instances on localhost: A reacts with an emoji to messageV2
 * texts of B. Also a relay (ToxProxy) case: A packs a reaction into a
 * sync message for B.
 *
 * HINT: reactions are only sent when c-toxcore is built with
 *       TOX_CAPABILITIES_ACTIVE, like in the apps. Without it, this only
 *       tests that nothing is sent.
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
#include <tox/toxutil.h>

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

#define A 0
#define B 1
#define NUM 2
static Tox *toxes[NUM];

/* what B has received */
static int reactions = 0;
static uint8_t last_raw[TOX_MAX_FILETRANSFER_SIZE_MSGV2];
static size_t last_raw_length = 0;
static int corrections = 0;
static int syncs = 0;
static uint8_t last_sync[TOX_MAX_FILETRANSFER_SIZE_MSGV2];
static size_t last_sync_length = 0;
/* what A has received */
static int receipts = 0;
static uint8_t last_receipt_id[TOX_PUBLIC_KEY_SIZE];

/* thumbs up */
static const char *const EMOJI = "\xf0\x9f\x91\x8d";
#define EMOJI_LENGTH 4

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
            tox_iterate(toxes[i], NULL);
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

static uint32_t friend_of(int from, int to)
{
    uint8_t public_key[TOX_PUBLIC_KEY_SIZE];
    tox_self_get_public_key(toxes[to], public_key);
    return tox_friend_by_public_key(toxes[from], public_key, NULL);
}

/* ---- callbacks ---- */

static void reaction_cb(Tox *tox, uint32_t friend_number, const uint8_t *message, size_t length)
{
    CHECK(tox == toxes[B]);
    ++reactions;
    memcpy(last_raw, message, length);
    last_raw_length = length;

    uint8_t msgid[TOX_PUBLIC_KEY_SIZE];
    tox_messagev2_get_message_id(message, msgid);
    CHECK(tox_util_friend_send_msg_receipt_v2(tox, friend_number, msgid, 1700000099));
}

static void correct_message_cb(Tox *tox, uint32_t friend_number, const uint8_t *message, size_t length)
{
    ++corrections;
}

static void sync_message_cb(Tox *tox, uint32_t friend_number, const uint8_t *message, size_t length)
{
    ++syncs;
    memcpy(last_sync, message, length);
    last_sync_length = length;
}

static void read_receipt_cb(Tox *tox, uint32_t friend_number, uint32_t ts_sec, const uint8_t *msgid)
{
    ++receipts;
    memcpy(last_receipt_id, msgid, TOX_PUBLIC_KEY_SIZE);
}

/* ---- setup ---- */

static void start_tox(int number)
{
    struct Tox_Options *options = tox_options_new(NULL);
    tox_options_set_ipv6_enabled(options, false);
    tox_options_set_local_discovery_enabled(options, false);
    tox_options_set_start_port(options, 42090);
    tox_options_set_end_port(options, 42109);
    toxes[number] = tox_utils_new(options, NULL);
    tox_options_free(options);

    if (toxes[number] == NULL) {
        printf("FAILED could not start Tox\n");
        exit(1);
    }

    tox_callback_friend_connection_status(toxes[number], tox_utils_friend_connection_status_cb);
    tox_callback_friend_lossless_packet(toxes[number], tox_utils_friend_lossless_packet_cb);
    tox_callback_file_recv_control(toxes[number], tox_utils_file_recv_control_cb);
    tox_callback_file_chunk_request(toxes[number], tox_utils_file_chunk_request_cb);
    tox_callback_file_recv(toxes[number], tox_utils_file_recv_cb);
    tox_callback_file_recv_chunk(toxes[number], tox_utils_file_recv_chunk_cb);
}

static bool cond_all_online(void)
{
    return tox_friend_get_connection_status(toxes[A], friend_of(A, B), NULL) != TOX_CONNECTION_NONE
           && tox_friend_get_connection_status(toxes[B], friend_of(B, A), NULL) != TOX_CONNECTION_NONE;
}

static void setup(void)
{
    for (int i = 0; i < NUM; ++i) {
        start_tox(i);
    }

    tox_utils_callback_friend_reaction_v2(toxes[B], reaction_cb);
    tox_utils_callback_friend_correct_message_v2(toxes[B], correct_message_cb);
    tox_utils_callback_friend_sync_message_v2(toxes[B], sync_message_cb);
    tox_utils_callback_friend_read_receipt_message_v2(toxes[A], read_receipt_cb);

    uint8_t dht_id[TOX_PUBLIC_KEY_SIZE];
    tox_self_get_dht_id(toxes[A], dht_id);

    uint8_t public_key[TOX_PUBLIC_KEY_SIZE];
    tox_self_get_public_key(toxes[B], public_key);
    tox_friend_add_norequest(toxes[A], public_key, NULL);
    tox_self_get_public_key(toxes[A], public_key);
    tox_friend_add_norequest(toxes[B], public_key, NULL);
    tox_bootstrap(toxes[B], "127.0.0.1", tox_self_get_udp_port(toxes[A], NULL), dht_id, NULL);

    if (!wait_for(cond_all_online, 180000)) {
        printf("FAILED the friends did not come online\n");
        exit(1);
    }
}

/* ---- tests ---- */

static int wanted_reactions = 0;
static int wanted_receipts = 0;
static int wanted_syncs = 0;

static bool cond_reaction_and_receipt(void)
{
    return reactions == wanted_reactions && receipts == wanted_receipts;
}

static bool cond_sync(void)
{
    return syncs == wanted_syncs;
}

static uint32_t reaction_size(uint32_t emoji_length)
{
    return tox_messagev2_size(1 + emoji_length, TOX_FILE_KIND_MESSAGEV2_ALTER, TOX_MESSAGEV2_ALTER_TYPE_REACTION);
}

static void check_reaction(const uint8_t *raw, size_t raw_length, const uint8_t *alter_id,
                           TOX_MESSAGEV2_REACTION_ACTION wanted_action, const uint8_t *wanted_emoji, uint32_t wanted_length)
{
    uint8_t id[TOX_PUBLIC_KEY_SIZE];
    CHECK(tox_messagev2_get_message_alter_id(raw, id));
    CHECK(memcmp(id, alter_id, sizeof(id)) == 0);
    CHECK(tox_messagev2_get_alter_type(raw) == TOX_MESSAGEV2_ALTER_TYPE_REACTION);
    CHECK(tox_messagev2_get_ts_sec(raw) == 1700000001);
    CHECK(tox_messagev2_get_ts_ms(raw) == 789);

    TOX_MESSAGEV2_REACTION_ACTION action;
    uint8_t emoji[TOX_MESSAGEV2_MAX_REACTION_LENGTH];
    uint32_t emoji_length = 99;
    CHECK(tox_messagev2_get_reaction(raw, raw_length, &action, emoji, &emoji_length));
    CHECK(action == wanted_action);
    CHECK(emoji_length == wanted_length);
    CHECK(wanted_length == 0 || memcmp(emoji, wanted_emoji, wanted_length) == 0);
}

static void test_wrong_arguments(void)
{
    const uint8_t *emoji = (const uint8_t *)EMOJI;
    uint8_t long_emoji[TOX_MESSAGEV2_MAX_REACTION_LENGTH + 1];
    uint8_t raw[200];
    uint8_t id[TOX_PUBLIC_KEY_SIZE] = {1};
    uint8_t msgid[TOX_PUBLIC_KEY_SIZE];
    memset(long_emoji, 'x', sizeof(long_emoji));

    const TOX_MESSAGEV2_REACTION_ACTION set = TOX_MESSAGEV2_REACTION_ACTION_SET;
    const TOX_MESSAGEV2_REACTION_ACTION remove_it = TOX_MESSAGEV2_REACTION_ACTION_REMOVE;
    CHECK(!tox_messagev2_reaction_wrap(set, emoji, 0, id, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_reaction_wrap(set, NULL, EMOJI_LENGTH, id, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_reaction_wrap(set, long_emoji, sizeof(long_emoji), id, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_reaction_wrap(remove_it, emoji, EMOJI_LENGTH, id, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_reaction_wrap((TOX_MESSAGEV2_REACTION_ACTION)0, emoji, EMOJI_LENGTH, id, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_reaction_wrap((TOX_MESSAGEV2_REACTION_ACTION)257, emoji, EMOJI_LENGTH, id, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_reaction_wrap(set, emoji, EMOJI_LENGTH, NULL, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_reaction_wrap(set, emoji, EMOJI_LENGTH, id, 1, 1, NULL, msgid));
    CHECK(!tox_messagev2_reaction_wrap(set, emoji, EMOJI_LENGTH, id, 1, 1, raw, NULL));

    /* read a good one with wrong arguments, and then broken ones */
    TOX_MESSAGEV2_REACTION_ACTION action;
    uint8_t out[TOX_MESSAGEV2_MAX_REACTION_LENGTH];
    uint32_t length;
    const uint32_t size = reaction_size(EMOJI_LENGTH);
    const uint32_t no_emoji_size = reaction_size(0);
    CHECK(tox_messagev2_reaction_wrap(set, emoji, EMOJI_LENGTH, id, 1, 1, raw, msgid));
    CHECK(tox_messagev2_get_reaction(raw, size, &action, out, &length));
    CHECK(!tox_messagev2_get_reaction(NULL, size, &action, out, &length));
    CHECK(!tox_messagev2_get_reaction(raw, size, NULL, out, &length));
    CHECK(!tox_messagev2_get_reaction(raw, size, &action, NULL, &length));
    CHECK(!tox_messagev2_get_reaction(raw, size, &action, out, NULL));
    CHECK(!tox_messagev2_get_reaction(raw, 0, &action, out, &length));
    CHECK(!tox_messagev2_get_reaction(raw, no_emoji_size - 1, &action, out, &length));
    CHECK(!tox_messagev2_get_reaction(raw, no_emoji_size, &action, out, &length));
    CHECK(!tox_messagev2_get_reaction(raw, reaction_size(TOX_MESSAGEV2_MAX_REACTION_LENGTH) + 1, &action, out, &length));
    raw[no_emoji_size - 1] = TOX_MESSAGEV2_REACTION_ACTION_REMOVE;
    CHECK(!tox_messagev2_get_reaction(raw, size, &action, out, &length));
    raw[no_emoji_size - 1] = 3;
    CHECK(!tox_messagev2_get_reaction(raw, size, &action, out, &length));

    /* a correction is not a reaction */
    CHECK(tox_messagev2_correct_wrap(1 + EMOJI_LENGTH, (const uint8_t *)"\x01" "text", id, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_get_reaction(raw, size, &action, out, &length));
    CHECK(!tox_util_friend_send_reaction_v2(toxes[A], friend_of(A, B), false, raw, size));
    CHECK(!tox_util_friend_send_reaction_v2(toxes[A], friend_of(A, B), true, raw, size));

    CHECK(tox_messagev2_reaction_wrap(set, emoji, EMOJI_LENGTH, id, 1, 1, raw, msgid));
    CHECK(!tox_util_friend_send_reaction_v2(toxes[A], friend_of(A, B), false, NULL, size));
    CHECK(!tox_util_friend_send_reaction_v2(toxes[A], friend_of(A, B), false, raw, no_emoji_size));
    CHECK(!tox_util_friend_send_reaction_v2(toxes[A], 12345, false, raw, size));
    CHECK(!tox_util_friend_send_reaction_v2(toxes[A], 12345, true, raw, size));
}

/* A sends a reaction, directly and through a relay */
static void test_reaction(TOX_MESSAGEV2_REACTION_ACTION action, const uint8_t *emoji, uint32_t emoji_length)
{
    uint8_t alter_id[TOX_PUBLIC_KEY_SIZE];
    uint8_t msgid[TOX_PUBLIC_KEY_SIZE];
    memset(alter_id, 100 + (int)emoji_length, sizeof(alter_id));

    /* HINT: exactly the needed size, so ASAN can find a wrong size */
    const uint32_t raw_length = reaction_size(emoji_length);
    uint8_t *raw = (uint8_t *)calloc(1, raw_length);
    CHECK(tox_messagev2_reaction_wrap(action, emoji, emoji_length, alter_id, 1700000001, 789, raw, msgid));

    /* HINT: 2 times, as after a lost receipt. The 2nd time like to a relay, B can also save corrections */
    for (int i = 0; i < 2; ++i) {
        ++wanted_reactions;
        ++wanted_receipts;
        CHECK(tox_util_friend_send_reaction_v2(toxes[A], friend_of(A, B), i == 1, raw, raw_length));
        CHECK(wait_for(cond_reaction_and_receipt, 20000));
        CHECK(last_raw_length == raw_length);
        CHECK(memcmp(last_raw, raw, raw_length) == 0);
        CHECK(memcmp(last_receipt_id, msgid, sizeof(msgid)) == 0);
        check_reaction(last_raw, last_raw_length, alter_id, action, emoji, emoji_length);
    }

    /* the relay gives it to B in a sync message */
    uint8_t sync_msgid[TOX_PUBLIC_KEY_SIZE];
    uint8_t sender[TOX_PUBLIC_KEY_SIZE] = {7};
    const uint32_t sync_length = tox_messagev2_size(raw_length, TOX_FILE_KIND_MESSAGEV2_SYNC, 0);
    uint8_t *sync = (uint8_t *)calloc(1, sync_length);
    CHECK(tox_messagev2_sync_wrap(raw_length, sender, TOX_FILE_KIND_MESSAGEV2_ALTER, raw, 1, 1, sync, sync_msgid));
    ++wanted_syncs;
    CHECK(tox_util_friend_send_sync_message_v2(toxes[A], friend_of(A, B), sync, sync_length, NULL));
    CHECK(wait_for(cond_sync, 20000));
    CHECK(last_sync_length == sync_length);
    CHECK(tox_messagev2_get_sync_message_type(last_sync) == TOX_FILE_KIND_MESSAGEV2_ALTER);
    const uint32_t sync_header = sync_length - raw_length;
    check_reaction(last_sync + sync_header, last_sync_length - sync_header, alter_id, action, emoji, emoji_length);

    free(sync);
    free(raw);
}

/* B must ignore these, and never use them as a correction */
static void test_bad_messages_are_ignored(void)
{
    const uint32_t alter_type_position = TOX_PUBLIC_KEY_SIZE + 4 + 2;
    const uint32_t action_position = reaction_size(0) - 1;
    const int reactions_before = reactions;
    uint8_t raw[200] = {1};

    /* an alter type from the future */
    raw[alter_type_position] = 3;
    CHECK(tox_messagev2_get_alter_type(raw) == 3);
    /* HINT: this function does not look at the alter type, so it can send broken reactions */
    CHECK(tox_util_friend_send_correct_message_v2(toxes[A], friend_of(A, B), raw, 100));

    /* an unknown action */
    raw[alter_type_position] = TOX_MESSAGEV2_ALTER_TYPE_REACTION;
    raw[action_position] = 7;
    CHECK(tox_util_friend_send_correct_message_v2(toxes[A], friend_of(A, B), raw, reaction_size(EMOJI_LENGTH)));

    /* too much data for an emoji */
    raw[action_position] = TOX_MESSAGEV2_REACTION_ACTION_SET;
    CHECK(tox_util_friend_send_correct_message_v2(toxes[A], friend_of(A, B), raw, sizeof(raw)));

    iterate_all(3000);
    CHECK(reactions == reactions_before);
    CHECK(corrections == 0);
}

/* an old client does not have the capability, so nobody sends a reaction to it */
static void test_friend_without_the_capability(void)
{
    uint8_t raw[200];
    uint8_t id[TOX_PUBLIC_KEY_SIZE] = {1};
    uint8_t msgid[TOX_PUBLIC_KEY_SIZE];
    CHECK(tox_messagev2_reaction_wrap(TOX_MESSAGEV2_REACTION_ACTION_SET, (const uint8_t *)EMOJI, EMOJI_LENGTH, id, 1, 1,
                                      raw, msgid));
    CHECK(!tox_util_friend_send_reaction_v2(toxes[A], friend_of(A, B), false, raw, reaction_size(EMOJI_LENGTH)));
    iterate_all(1000);
    CHECK(reactions == 0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);

    setup();
    test_wrong_arguments();

    if (tox_util_friend_can_reaction_v2(toxes[A], friend_of(A, B))) {
        uint8_t longest[TOX_MESSAGEV2_MAX_REACTION_LENGTH];
        memset(longest, 'x', sizeof(longest));
        test_reaction(TOX_MESSAGEV2_REACTION_ACTION_SET, (const uint8_t *)EMOJI, EMOJI_LENGTH);
        test_reaction(TOX_MESSAGEV2_REACTION_ACTION_SET, (const uint8_t *)"x", 1);
        test_reaction(TOX_MESSAGEV2_REACTION_ACTION_SET, longest, sizeof(longest));
        test_reaction(TOX_MESSAGEV2_REACTION_ACTION_REMOVE, NULL, 0);
        test_bad_messages_are_ignored();
    } else {
        printf("the friend can not use reactions, they are not sent\n");
        test_friend_without_the_capability();
    }

    for (int i = 0; i < NUM; ++i) {
        tox_utils_kill(toxes[i]);
    }

    printf("%d checks passed, %d checks failed\n", checks_ok, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
