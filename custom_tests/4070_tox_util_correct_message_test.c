/*
 * Two Tox instances on localhost: A corrects (edits) messageV2 texts for
 * B. Also a relay (ToxProxy) case: A packs a correction into a sync
 * message for B.
 *
 * HINT: corrections are only sent when c-toxcore is built with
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
static int corrections = 0;
static uint8_t last_raw[TOX_MAX_FILETRANSFER_SIZE_MSGV2];
static size_t last_raw_length = 0;
static int syncs = 0;
static uint8_t last_sync[TOX_MAX_FILETRANSFER_SIZE_MSGV2];
static size_t last_sync_length = 0;
/* what A has received */
static int receipts = 0;
static uint8_t last_receipt_id[TOX_PUBLIC_KEY_SIZE];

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

static void correct_message_cb(Tox *tox, uint32_t friend_number, const uint8_t *message, size_t length)
{
    CHECK(tox == toxes[B]);
    ++corrections;
    memcpy(last_raw, message, length);
    last_raw_length = length;

    uint8_t msgid[TOX_PUBLIC_KEY_SIZE];
    tox_messagev2_get_message_id(message, msgid);
    CHECK(tox_util_friend_send_msg_receipt_v2(tox, friend_number, msgid, 1700000099));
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
    tox_options_set_start_port(options, 42070);
    tox_options_set_end_port(options, 42089);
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

static int wanted_corrections = 0;
static int wanted_receipts = 0;
static int wanted_syncs = 0;

static bool cond_correction_and_receipt(void)
{
    return corrections == wanted_corrections && receipts == wanted_receipts;
}

static bool cond_sync(void)
{
    return syncs == wanted_syncs;
}

static void check_correction(const uint8_t *raw, size_t raw_length, const uint8_t *alter_id, const char *text,
                             uint32_t text_length)
{
    uint8_t id[TOX_PUBLIC_KEY_SIZE];
    CHECK(tox_messagev2_get_message_alter_id(raw, id));
    CHECK(memcmp(id, alter_id, sizeof(id)) == 0);
    CHECK(tox_messagev2_get_alter_type(raw) == TOX_MESSAGEV2_ALTER_TYPE_CORRECT);
    CHECK(tox_messagev2_get_ts_sec(raw) == 1700000001);
    CHECK(tox_messagev2_get_ts_ms(raw) == 789);

    uint8_t received_text[TOX_MAX_FILETRANSFER_SIZE_MSGV2];
    uint32_t received_length = 0;
    CHECK(tox_messagev2_get_message_text(raw, raw_length, true, TOX_MESSAGEV2_ALTER_TYPE_CORRECT, received_text,
                                         &received_length));
    CHECK(received_length == text_length);
    CHECK(memcmp(received_text, text, text_length) == 0);
}

static void test_wrong_arguments(void)
{
    uint8_t raw[TOX_MAX_FILETRANSFER_SIZE_MSGV2];
    uint8_t id[TOX_PUBLIC_KEY_SIZE] = {1};
    uint8_t msgid[TOX_PUBLIC_KEY_SIZE];
    uint8_t text[TOX_MESSAGEV2_MAX_TEXT_LENGTH + 1];
    uint32_t length = 5;
    memset(text, 'x', sizeof(text));

    CHECK(!tox_messagev2_correct_wrap(0, text, id, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_correct_wrap(sizeof(text), text, id, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_correct_wrap(5, NULL, id, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_correct_wrap(5, text, NULL, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_correct_wrap(5, text, id, 1, 1, NULL, msgid));
    CHECK(!tox_messagev2_correct_wrap(5, text, id, 1, 1, raw, NULL));

    /* a correction without any text */
    memset(raw, 1, sizeof(raw));
    const uint32_t header_size = tox_messagev2_size(0, TOX_FILE_KIND_MESSAGEV2_ALTER, TOX_MESSAGEV2_ALTER_TYPE_CORRECT);
    CHECK(!tox_messagev2_get_message_text(raw, header_size, true, TOX_MESSAGEV2_ALTER_TYPE_CORRECT, text, &length));
    CHECK(length == 0);
    CHECK(!tox_util_friend_send_correct_message_v2(toxes[A], friend_of(A, B), NULL, header_size + 1));
    CHECK(!tox_util_friend_send_correct_message_v2(toxes[A], friend_of(A, B), raw, header_size));
    CHECK(!tox_util_friend_send_correct_message_v2(toxes[A], friend_of(A, B), raw,
            header_size + TOX_MESSAGEV2_MAX_TEXT_LENGTH + 1));
    CHECK(!tox_util_friend_send_correct_message_v2(toxes[A], 12345, raw, header_size + 1));
}

/* A sends a correction with this many bytes of text, directly and through a relay */
static void test_correction(uint32_t text_length)
{
    char text[TOX_MESSAGEV2_MAX_TEXT_LENGTH];
    uint8_t alter_id[TOX_PUBLIC_KEY_SIZE];
    uint8_t msgid[TOX_PUBLIC_KEY_SIZE];
    memset(text, 'a' + (int)(text_length % 26), sizeof(text));
    memset(alter_id, (int)(text_length % 256), sizeof(alter_id));

    const uint32_t raw_length = tox_messagev2_size(text_length, TOX_FILE_KIND_MESSAGEV2_ALTER,
                                TOX_MESSAGEV2_ALTER_TYPE_CORRECT);
    uint8_t *raw = (uint8_t *)calloc(1, raw_length);
    CHECK(tox_messagev2_correct_wrap(text_length, (const uint8_t *)text, alter_id, 1700000001, 789, raw, msgid));

    /* HINT: send it 2 times, as after a lost receipt. It must be the same message again */
    for (int i = 0; i < 2; ++i) {
        ++wanted_corrections;
        ++wanted_receipts;
        CHECK(tox_util_friend_send_correct_message_v2(toxes[A], friend_of(A, B), raw, raw_length));
        CHECK(wait_for(cond_correction_and_receipt, 20000));
        CHECK(last_raw_length == raw_length);
        CHECK(memcmp(last_raw, raw, raw_length) == 0);
        CHECK(memcmp(last_receipt_id, msgid, sizeof(msgid)) == 0);
        check_correction(last_raw, last_raw_length, alter_id, text, text_length);
    }

    /* the same through a relay */
    uint8_t sync_msgid[TOX_PUBLIC_KEY_SIZE];
    uint8_t sender[TOX_PUBLIC_KEY_SIZE] = {7};
    const uint32_t sync_length = tox_messagev2_size(raw_length, TOX_FILE_KIND_MESSAGEV2_SYNC, 0);
    CHECK(sync_length <= TOX_MAX_FILETRANSFER_SIZE_MSGV2);
    uint8_t *sync = (uint8_t *)calloc(1, sync_length);
    CHECK(tox_messagev2_sync_wrap(raw_length, sender, TOX_FILE_KIND_MESSAGEV2_ALTER, raw, 1, 1, sync, sync_msgid));
    ++wanted_syncs;
    CHECK(tox_util_friend_send_sync_message_v2(toxes[A], friend_of(A, B), sync, sync_length, NULL));
    CHECK(wait_for(cond_sync, 20000));
    CHECK(last_sync_length == sync_length);
    CHECK(tox_messagev2_get_sync_message_type(last_sync) == TOX_FILE_KIND_MESSAGEV2_ALTER);
    const uint32_t sync_header = sync_length - raw_length;
    check_correction(last_sync + sync_header, last_sync_length - sync_header, alter_id, text, text_length);

    free(sync);
    free(raw);
}

/* the "delete" kind of an alter message is not supported, B must ignore it */
static void test_delete_is_ignored(void)
{
    uint8_t raw[100] = {0};
    const int corrections_before = corrections;
    CHECK(tox_messagev2_get_alter_type(raw) == TOX_MESSAGEV2_ALTER_TYPE_DELETE);
    CHECK(tox_util_friend_send_correct_message_v2(toxes[A], friend_of(A, B), raw, sizeof(raw)));
    iterate_all(3000);
    CHECK(corrections == corrections_before);
}

/* an old client does not have the capability, so nobody sends a correction to it */
static void test_friend_without_the_capability(void)
{
    uint8_t raw[100] = {1};
    CHECK(!tox_util_friend_send_correct_message_v2(toxes[A], friend_of(A, B), raw, sizeof(raw)));
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);

    setup();
    test_wrong_arguments();

    if (tox_util_friend_can_correct_message_v2(toxes[A], friend_of(A, B))) {
        test_correction(1);
        test_correction(100);
        test_correction(TOX_MESSAGEV2_MAX_TEXT_LENGTH);
        test_delete_is_ignored();
    } else {
        printf("built without TOX_CAPABILITIES_ACTIVE, corrections are not sent\n");
        test_friend_without_the_capability();
    }

    for (int i = 0; i < NUM; ++i) {
        tox_utils_kill(toxes[i]);
    }

    printf("%d checks passed, %d checks failed\n", checks_ok, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
