/*
 * Two Tox instances with ToxAV on localhost call each other: H.264 and VP8
 * calls with audio and video in both directions, audio only, video only,
 * pause, mute, bit rate changes, all options, frames of changing size,
 * H.264 frames that are encoded already, calls that are rejected or
 * cancelled, both calling at the same time, audio conferences, and the NGC
 * audio functions. Also the calls with wrong arguments or in the wrong
 * state, to run through the error paths of the API.
 *
 * Everything runs in one thread: one loop iterates both tox and both toxav.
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
#include <tox/toxav.h>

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

#define NUM 2
static Tox *toxes[NUM];
static ToxAV *avs[NUM];

typedef struct State {
    int calls;
    bool call_audio;
    bool call_video;
    bool auto_answer;
    uint32_t answer_audio_bit_rate;
    uint32_t answer_video_bit_rate;
    int call_states;
    uint32_t last_call_state;
    int comms;
    int bit_rate_statuses;
    int audio_bit_rates;
    int video_bit_rates;
    int audio_frames;
    int video_frames;
    uint16_t last_width;
    uint16_t last_height;
    int h264_frames;
    int conference_invites;
    uint8_t cookie[600];
    size_t cookie_length;
    int group_audio;
} State;

static State states[NUM];
static bool want_h264_callbacks = false;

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
            tox_iterate(toxes[i], &states[i]);

            if (avs[i] != NULL) {
                toxav_iterate(avs[i]);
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

/* ---- callbacks ---- */

static void friend_request_cb(Tox *tox, const uint8_t *public_key, const uint8_t *message, size_t length, void *user_data)
{
    tox_friend_add_norequest(tox, public_key, NULL);
}

static void conference_invite_cb(Tox *tox, uint32_t friend_number, Tox_Conference_Type type, const uint8_t *cookie,
                                 size_t length, void *user_data)
{
    State *state = (State *)user_data;
    ++state->conference_invites;
    state->cookie_length = length < sizeof(state->cookie) ? length : sizeof(state->cookie);
    memcpy(state->cookie, cookie, state->cookie_length);
}

static void call_cb(ToxAV *av, uint32_t friend_number, bool audio_enabled, bool video_enabled, void *user_data)
{
    State *state = (State *)user_data;
    ++state->calls;
    state->call_audio = audio_enabled;
    state->call_video = video_enabled;

    if (state->auto_answer) {
        toxav_answer(av, friend_number, state->answer_audio_bit_rate, state->answer_video_bit_rate, NULL);
    }
}

static void call_state_cb(ToxAV *av, uint32_t friend_number, uint32_t call_state, void *user_data)
{
    State *state = (State *)user_data;
    ++state->call_states;
    state->last_call_state = call_state;
}

static void call_comm_cb(ToxAV *av, uint32_t friend_number, TOXAV_CALL_COMM_INFO comm_value, int64_t comm_number,
                         void *user_data)
{
    ++((State *)user_data)->comms;
}

static void bit_rate_status_cb(ToxAV *av, uint32_t friend_number, uint32_t audio_bit_rate, uint32_t video_bit_rate,
                               void *user_data)
{
    ++((State *)user_data)->bit_rate_statuses;
}

static void audio_bit_rate_cb(ToxAV *av, uint32_t friend_number, uint32_t audio_bit_rate, void *user_data)
{
    ++((State *)user_data)->audio_bit_rates;
}

static void video_bit_rate_cb(ToxAV *av, uint32_t friend_number, uint32_t video_bit_rate, void *user_data)
{
    ++((State *)user_data)->video_bit_rates;
}

static void audio_receive_frame_cb(ToxAV *av, uint32_t friend_number, const int16_t *pcm, size_t sample_count,
                                   uint8_t channels, uint32_t sampling_rate, void *user_data)
{
    volatile int16_t sum = 0;

    for (size_t i = 0; i < sample_count * channels; ++i) {
        sum ^= pcm[i];
    }

    ++((State *)user_data)->audio_frames;
}

static void audio_receive_frame_pts_cb(ToxAV *av, uint32_t friend_number, const int16_t *pcm, size_t sample_count,
                                       uint8_t channels, uint32_t sampling_rate, void *user_data, uint64_t pts)
{
    audio_receive_frame_cb(av, friend_number, pcm, sample_count, channels, sampling_rate, user_data);
}

static void video_receive_frame_cb(ToxAV *av, uint32_t friend_number, uint16_t width, uint16_t height,
                                   const uint8_t *y, const uint8_t *u, const uint8_t *v, int32_t ystride,
                                   int32_t ustride, int32_t vstride, void *user_data)
{
    State *state = (State *)user_data;
    volatile uint8_t sum = 0;
    const int32_t ys = ystride < 0 ? -ystride : ystride;
    const int32_t us = ustride < 0 ? -ustride : ustride;
    const int32_t vs = vstride < 0 ? -vstride : vstride;

    /* read all of the picture, to find a buffer that is too small */
    for (uint32_t row = 0; row < height; ++row) {
        sum ^= y[row * ys];
        sum ^= y[row * ys + width - 1];
    }

    for (uint32_t row = 0; row < (uint32_t)height / 2; ++row) {
        sum ^= u[row * us + width / 2 - 1];
        sum ^= v[row * vs + width / 2 - 1];
    }

    ++state->video_frames;
    state->last_width = width;
    state->last_height = height;
}

static void video_receive_frame_pts_cb(ToxAV *av, uint32_t friend_number, uint16_t width, uint16_t height,
                                       const uint8_t *y, const uint8_t *u, const uint8_t *v, int32_t ystride,
                                       int32_t ustride, int32_t vstride, void *user_data, uint64_t pts)
{
    video_receive_frame_cb(av, friend_number, width, height, y, u, v, ystride, ustride, vstride, user_data);
}

static void video_receive_frame_h264_cb(ToxAV *av, uint32_t friend_number, const uint8_t *buf,
                                        const uint32_t buf_size, void *user_data)
{
    volatile uint8_t sum = 0;

    for (uint32_t i = 0; i < buf_size; ++i) {
        sum ^= buf[i];
    }

    ++((State *)user_data)->h264_frames;
}

static void video_receive_frame_h264_pts_cb(ToxAV *av, uint32_t friend_number, const uint8_t *buf,
        const uint32_t buf_size, void *user_data, uint64_t pts)
{
    video_receive_frame_h264_cb(av, friend_number, buf, buf_size, user_data);
}

static void group_audio_cb(void *tox, uint32_t groupnumber, uint32_t peernumber, const int16_t *pcm,
                           unsigned int samples, uint8_t channels, uint32_t sample_rate, void *userdata)
{
    ++((State *)userdata)->group_audio;
}

/* which of the callbacks are set changes between the tests */
static void set_av_callbacks(int i, bool with_pts)
{
    State *state = &states[i];
    toxav_callback_call(avs[i], call_cb, state);
    toxav_callback_call_state(avs[i], call_state_cb, state);
    toxav_callback_call_comm(avs[i], call_comm_cb, state);
    toxav_callback_bit_rate_status(avs[i], bit_rate_status_cb, state);
    toxav_callback_audio_bit_rate(avs[i], audio_bit_rate_cb, state);
    toxav_callback_video_bit_rate(avs[i], video_bit_rate_cb, state);
    toxav_callback_audio_receive_frame(avs[i], with_pts ? NULL : audio_receive_frame_cb, state);
    toxav_callback_audio_receive_frame_pts(avs[i], with_pts ? audio_receive_frame_pts_cb : NULL, state);
    toxav_callback_video_receive_frame(avs[i], with_pts ? NULL : video_receive_frame_cb, state);
    toxav_callback_video_receive_frame_pts(avs[i], with_pts ? video_receive_frame_pts_cb : NULL, state);
    toxav_callback_video_receive_frame_h264(avs[i], want_h264_callbacks && !with_pts ? video_receive_frame_h264_cb : NULL,
                                            state);
    toxav_callback_video_receive_frame_h264_pts(avs[i],
            want_h264_callbacks && with_pts ? video_receive_frame_h264_pts_cb : NULL, state);
}

/* ---- setup ---- */

static bool all_connected(void)
{
    for (int i = 0; i < NUM; ++i) {
        if (tox_self_get_connection_status(toxes[i]) == TOX_CONNECTION_NONE
                || tox_friend_get_connection_status(toxes[i], 0, NULL) == TOX_CONNECTION_NONE) {
            return false;
        }
    }

    return true;
}

static void setup(void)
{
    printf("TEST two instances become friends, toxav_new()\n");
    uint8_t dht_id[TOX_PUBLIC_KEY_SIZE];
    uint8_t address[TOX_ADDRESS_SIZE];

    for (int i = 0; i < NUM; ++i) {
        struct Tox_Options *options = tox_options_new(NULL);
        tox_options_set_ipv6_enabled(options, false);
        tox_options_set_local_discovery_enabled(options, false);
        tox_options_set_start_port(options, (uint16_t)(44000 + i * 20));
        tox_options_set_end_port(options, (uint16_t)(44000 + i * 20 + 19));
        toxes[i] = tox_new(options, NULL);
        tox_options_free(options);

        if (toxes[i] == NULL) {
            printf("FAILED: can not make tox %d\n", i);
            exit(2);
        }

        tox_callback_friend_request(toxes[i], friend_request_cb);
        tox_callback_conference_invite(toxes[i], conference_invite_cb);
    }

    TOXAV_ERR_NEW new_error;
    CHECK(toxav_new(NULL, &new_error) == NULL && new_error == TOXAV_ERR_NEW_NULL);

    for (int i = 0; i < NUM; ++i) {
        avs[i] = toxav_new(toxes[i], &new_error);
        CHECK(avs[i] != NULL && new_error == TOXAV_ERR_NEW_OK);

        if (avs[i] == NULL) {
            exit(2);
        }

        CHECK(toxav_get_tox(avs[i]) == toxes[i]);
        CHECK(toxav_iteration_interval(avs[i]) > 0);
        set_av_callbacks(i, false);
    }

    /* only one ToxAV for a Tox */
    CHECK(toxav_new(toxes[0], &new_error) == NULL && new_error == TOXAV_ERR_NEW_MULTIPLE);
    CHECK(toxav_new(toxes[0], NULL) == NULL);
    toxav_kill(NULL);

    tox_self_get_dht_id(toxes[0], dht_id);
    CHECK(tox_bootstrap(toxes[1], "127.0.0.1", tox_self_get_udp_port(toxes[0], NULL), dht_id, NULL));
    tox_self_get_address(toxes[1], address);
    CHECK(tox_friend_add(toxes[0], address, (const uint8_t *)"be my friend", 12, NULL) != UINT32_MAX);
    CHECK(wait_for(all_connected, 180000));
}

/* ---- frames ---- */

#define MAX_W 1280
#define MAX_H 720
static uint8_t plane_y[MAX_W * MAX_H];
static uint8_t plane_u[MAX_W * MAX_H / 4];
static uint8_t plane_v[MAX_W * MAX_H / 4];
static int16_t pcm[5760 * 2];

static void fill_frame(int round, uint16_t width, uint16_t height)
{
    for (uint32_t row = 0; row < height; ++row) {
        memset(plane_y + (size_t)row * width, (int)((row / 8 + (uint32_t)round * 3) & 0xff), width);
    }

    memset(plane_u, 100 + round % 50, (size_t)width * height / 4);
    memset(plane_v, 150 - round % 50, (size_t)width * height / 4);

    for (size_t i = 0; i < sizeof(pcm) / sizeof(pcm[0]); ++i) {
        pcm[i] = (int16_t)(((i * 37 + (size_t)round * 11) % 2000) - 1000);
    }
}

/* Sends audio and video in both directions for some time. */
static void send_media(unsigned ms, uint16_t width, uint16_t height, bool audio, bool video)
{
    const uint64_t end = now_ms() + ms;
    int round = 0;

    while (now_ms() < end) {
        fill_frame(round, width, height);

        for (int i = 0; i < NUM; ++i) {
            if (video) {
                toxav_video_send_frame(avs[i], 0, width, height, plane_y, plane_u, plane_v, NULL);
            }

            if (audio) {
                toxav_audio_send_frame(avs[i], 0, pcm, 960, 1, 48000, NULL);
            }
        }

        iterate_all(40);
        ++round;
    }
}

static bool cond_call_running(void)
{
    return states[0].call_states >= want_count;
}

/* A calls, B answers by itself. */
static bool start_call(uint32_t audio_bit_rate, uint32_t video_bit_rate)
{
    TOXAV_ERR_CALL call_error;
    states[1].auto_answer = true;
    states[1].answer_audio_bit_rate = audio_bit_rate;
    states[1].answer_video_bit_rate = video_bit_rate;
    const int calls_before = states[1].calls;
    want_count = states[0].call_states + 1;

    if (!toxav_call(avs[0], 0, audio_bit_rate, video_bit_rate, &call_error)) {
        printf("    toxav_call failed with %d\n", (int)call_error);
        return false;
    }

    return wait_counter(&states[1].calls, calls_before + 1, 30000) && wait_for(cond_call_running, 30000);
}

static void end_call(void)
{
    toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_CANCEL, NULL);
    iterate_all(700);
    /* in case the other side still thinks that there is a call */
    toxav_call_control(avs[1], 0, TOXAV_CALL_CONTROL_CANCEL, NULL);
    iterate_all(300);
}

/* ---- the tests ---- */

static void test_errors_without_call(void)
{
    printf("TEST errors without a call\n");
    TOXAV_ERR_CALL call_error;
    TOXAV_ERR_ANSWER answer_error;
    TOXAV_ERR_CALL_CONTROL control_error;
    TOXAV_ERR_BIT_RATE_SET bit_rate_error;
    TOXAV_ERR_SEND_FRAME frame_error;
    TOXAV_ERR_OPTION_SET option_error;

    fill_frame(0, 320, 240);
    CHECK(!toxav_call(avs[0], 99, 48, 500, &call_error) && call_error == TOXAV_ERR_CALL_FRIEND_NOT_FOUND);
    CHECK(!toxav_call(avs[0], 0, 5, 500, &call_error) && call_error == TOXAV_ERR_CALL_INVALID_BIT_RATE);
    CHECK(!toxav_call(avs[0], 0, 9999, 500, &call_error) && call_error == TOXAV_ERR_CALL_INVALID_BIT_RATE);
    CHECK(!toxav_answer(avs[0], 99, 48, 500, &answer_error) && answer_error == TOXAV_ERR_ANSWER_FRIEND_NOT_FOUND);
    CHECK(!toxav_answer(avs[0], 0, 48, 500, &answer_error) && answer_error == TOXAV_ERR_ANSWER_FRIEND_NOT_CALLING);
    CHECK(!toxav_answer(avs[0], 0, 5, 500, &answer_error) && answer_error == TOXAV_ERR_ANSWER_INVALID_BIT_RATE);
    CHECK(!toxav_call_control(avs[0], 99, TOXAV_CALL_CONTROL_PAUSE, &control_error)
          && control_error == TOXAV_ERR_CALL_CONTROL_FRIEND_NOT_FOUND);
    CHECK(!toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_PAUSE, &control_error)
          && control_error == TOXAV_ERR_CALL_CONTROL_FRIEND_NOT_IN_CALL);
    CHECK(!toxav_bit_rate_set(avs[0], 99, 48, 500, &bit_rate_error)
          && bit_rate_error == TOXAV_ERR_BIT_RATE_SET_FRIEND_NOT_FOUND);
    CHECK(!toxav_bit_rate_set(avs[0], 0, 48, 500, &bit_rate_error)
          && bit_rate_error == TOXAV_ERR_BIT_RATE_SET_FRIEND_NOT_IN_CALL);
    CHECK(!toxav_audio_set_bit_rate(avs[0], 0, 48, &bit_rate_error));
    CHECK(!toxav_video_set_bit_rate(avs[0], 0, 500, &bit_rate_error));
    CHECK(!toxav_audio_set_bit_rate(avs[0], 99, 48, &bit_rate_error));
    CHECK(!toxav_video_set_bit_rate(avs[0], 99, 500, &bit_rate_error));
    CHECK(!toxav_audio_send_frame(avs[0], 99, pcm, 960, 1, 48000, &frame_error)
          && frame_error == TOXAV_ERR_SEND_FRAME_FRIEND_NOT_FOUND);
    CHECK(!toxav_audio_send_frame(avs[0], 0, pcm, 960, 1, 48000, &frame_error)
          && frame_error == TOXAV_ERR_SEND_FRAME_FRIEND_NOT_IN_CALL);
    CHECK(!toxav_video_send_frame(avs[0], 99, 320, 240, plane_y, plane_u, plane_v, &frame_error)
          && frame_error == TOXAV_ERR_SEND_FRAME_FRIEND_NOT_FOUND);
    CHECK(!toxav_video_send_frame(avs[0], 0, 320, 240, plane_y, plane_u, plane_v, &frame_error)
          && frame_error == TOXAV_ERR_SEND_FRAME_FRIEND_NOT_IN_CALL);
    CHECK(!toxav_video_send_frame_h264(avs[0], 0, 320, 240, plane_y, 100, &frame_error));
    CHECK(!toxav_video_send_frame_h264(avs[0], 99, 320, 240, plane_y, 100, &frame_error));
    CHECK(!toxav_audio_send_frame_age(avs[0], 0, pcm, 960, 1, 48000, &frame_error, 5));
    CHECK(!toxav_video_send_frame_age(avs[0], 0, 320, 240, plane_y, plane_u, plane_v, &frame_error, 5));
    CHECK(!toxav_video_send_frame_h264_age(avs[0], 0, 320, 240, plane_y, 100, &frame_error, 5));
    toxav_option_set(avs[0], 99, TOXAV_ENCODER_CPU_USED, 5, &option_error);
    toxav_option_set(avs[0], 0, TOXAV_ENCODER_CPU_USED, 5, &option_error);
}

static bool cond_media_both(void)
{
    return states[0].audio_frames >= 5 && states[1].audio_frames >= 5 && states[0].video_frames >= 3
           && states[1].video_frames >= 3;
}

static void test_call_h264(void)
{
    printf("TEST call with H.264: media, controls, bit rates, options, errors\n");
    TOXAV_ERR_CALL call_error;
    TOXAV_ERR_ANSWER answer_error;
    TOXAV_ERR_CALL_CONTROL control_error;
    TOXAV_ERR_BIT_RATE_SET bit_rate_error;
    TOXAV_ERR_SEND_FRAME frame_error;
    TOXAV_ERR_OPTION_SET option_error;

    CHECK(start_call(48, 600));
    CHECK(states[1].call_audio && states[1].call_video);
    /* call and answer again while the call runs */
    CHECK(!toxav_call(avs[0], 0, 48, 600, &call_error) && call_error == TOXAV_ERR_CALL_FRIEND_ALREADY_IN_CALL);
    CHECK(!toxav_answer(avs[1], 0, 48, 600, &answer_error));
    CHECK(!toxav_answer(avs[0], 0, 48, 600, &answer_error));

    /* media in both directions */
    const uint64_t end = now_ms() + 30000;

    while (!cond_media_both() && now_ms() < end) {
        send_media(200, 320, 240, true, true);
    }

    CHECK(cond_media_both());
    CHECK(states[1].last_width == 320 && states[1].last_height == 240);
    printf("    comm callbacks: %d and %d\n", states[0].comms, states[1].comms);

    /* frames that are not allowed */
    fill_frame(1, 320, 240);
    CHECK(!toxav_audio_send_frame(avs[0], 0, NULL, 960, 1, 48000, &frame_error)
          && frame_error == TOXAV_ERR_SEND_FRAME_NULL);
    CHECK(!toxav_audio_send_frame(avs[0], 0, pcm, 960, 3, 48000, &frame_error)
          && frame_error == TOXAV_ERR_SEND_FRAME_INVALID);
    CHECK(!toxav_audio_send_frame(avs[0], 0, pcm, 961, 1, 48000, &frame_error)
          && frame_error == TOXAV_ERR_SEND_FRAME_INVALID);
    CHECK(!toxav_audio_send_frame(avs[0], 0, pcm, 0, 1, 48000, &frame_error));
    CHECK(!toxav_audio_send_frame(avs[0], 0, pcm, 960, 1, 12345, &frame_error)
          && frame_error == TOXAV_ERR_SEND_FRAME_INVALID);
    CHECK(!toxav_video_send_frame(avs[0], 0, 320, 240, NULL, plane_u, plane_v, &frame_error)
          && frame_error == TOXAV_ERR_SEND_FRAME_NULL);
    CHECK(!toxav_video_send_frame(avs[0], 0, 320, 240, plane_y, NULL, plane_v, &frame_error)
          && frame_error == TOXAV_ERR_SEND_FRAME_NULL);
    CHECK(!toxav_video_send_frame(avs[0], 0, 320, 240, plane_y, plane_u, NULL, &frame_error)
          && frame_error == TOXAV_ERR_SEND_FRAME_NULL);
    CHECK(!toxav_video_send_frame_h264(avs[0], 0, 320, 240, NULL, 100, &frame_error));
    /* all the audio formats that opus knows */
    static const uint32_t rates[] = {8000, 12000, 16000, 24000, 48000};

    for (size_t r = 0; r < sizeof(rates) / sizeof(rates[0]); ++r) {
        for (uint8_t channels = 1; channels <= 2; ++channels) {
            static const unsigned frame_ms[] = {20, 40, 60, 10};

            for (size_t f = 0; f < sizeof(frame_ms) / sizeof(frame_ms[0]); ++f) {
                toxav_audio_send_frame(avs[0], 0, pcm, rates[r] * frame_ms[f] / 1000, channels, rates[r], &frame_error);
                iterate_all(25);
            }
        }
    }

    /* video frames of changing sizes, also odd ones */
    static const uint16_t sizes[][2] = {{640, 480}, {160, 120}, {1280, 720}, {322, 242}, {16, 16}, {480, 640}, {320, 240}};

    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        const int before = states[1].video_frames;
        const uint64_t size_end = now_ms() + 6000;

        while (states[1].video_frames < before + 2 && now_ms() < size_end) {
            send_media(120, sizes[s][0], sizes[s][1], true, true);
        }
    }

    /* sizes that an encoder can not do: no crash, and video works again after them */
    CHECK(!toxav_video_send_frame(avs[0], 0, 0, 0, plane_y, plane_u, plane_v, &frame_error)
          && frame_error == TOXAV_ERR_SEND_FRAME_INVALID);
    CHECK(!toxav_video_send_frame(avs[0], 0, 320, 0, plane_y, plane_u, plane_v, &frame_error));
    CHECK(!toxav_video_send_frame(avs[0], 0, 0, 240, plane_y, plane_u, plane_v, &frame_error));
    static const uint16_t odd_sizes[][2] = {{321, 241}, {1, 1}, {321, 240}, {320, 241}, {3, 5}};

    for (size_t s = 0; s < sizeof(odd_sizes) / sizeof(odd_sizes[0]); ++s) {
        send_media(250, odd_sizes[s][0], odd_sizes[s][1], true, true);
        send_media(250, 320, 240, true, true);
    }

    const int frames_before_recover = states[1].video_frames;
    const uint64_t recover_end = now_ms() + 10000;

    while (states[1].video_frames < frames_before_recover + 2 && now_ms() < recover_end) {
        send_media(120, 320, 240, true, true);
    }

    CHECK(states[1].video_frames >= frames_before_recover + 2);
    /* the "age" variants */
    fill_frame(2, 320, 240);

    for (int i = 0; i < 8; ++i) {
        toxav_video_send_frame_age(avs[0], 0, 320, 240, plane_y, plane_u, plane_v, &frame_error, i * 20);
        toxav_audio_send_frame_age(avs[0], 0, pcm, 960, 1, 48000, &frame_error, i * 20);
        iterate_all(40);
    }

    /* controls */
    int before = states[1].call_states;
    CHECK(toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_PAUSE, &control_error)
          && control_error == TOXAV_ERR_CALL_CONTROL_OK);
    CHECK(!toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_PAUSE, &control_error)
          && control_error == TOXAV_ERR_CALL_CONTROL_INVALID_TRANSITION);
    CHECK(wait_counter(&states[1].call_states, before + 1, 30000));
    send_media(300, 320, 240, true, true);
    before = states[1].call_states;
    CHECK(toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_RESUME, &control_error));
    CHECK(!toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_RESUME, &control_error)
          && control_error == TOXAV_ERR_CALL_CONTROL_INVALID_TRANSITION);
    CHECK(wait_counter(&states[1].call_states, before + 1, 30000));
    CHECK(toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_MUTE_AUDIO, &control_error));
    CHECK(!toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_MUTE_AUDIO, &control_error));
    send_media(300, 320, 240, true, true);
    CHECK(toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_UNMUTE_AUDIO, &control_error));
    toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_UNMUTE_AUDIO, &control_error);
    CHECK(toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_HIDE_VIDEO, &control_error));
    CHECK(!toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_HIDE_VIDEO, &control_error));
    send_media(300, 320, 240, true, true);
    CHECK(toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_SHOW_VIDEO, &control_error));
    toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_SHOW_VIDEO, &control_error);
    toxav_call_control(avs[0], 0, (TOXAV_CALL_CONTROL)77, &control_error);
    send_media(300, 320, 240, true, true);

    /* bit rates */
    CHECK(toxav_bit_rate_set(avs[0], 0, 32, 300, &bit_rate_error) && bit_rate_error == TOXAV_ERR_BIT_RATE_SET_OK);
    CHECK(toxav_bit_rate_set(avs[0], 0, -1, -1, &bit_rate_error));
    CHECK(toxav_bit_rate_set(avs[0], 0, 32, 300, &bit_rate_error));
    CHECK(!toxav_bit_rate_set(avs[0], 0, 3, 300, &bit_rate_error)
          && bit_rate_error == TOXAV_ERR_BIT_RATE_SET_INVALID_BIT_RATE);
    toxav_bit_rate_set(avs[0], 0, 32, 5, &bit_rate_error);
    toxav_bit_rate_set(avs[0], 0, 32, 100000000, &bit_rate_error);
    CHECK(toxav_audio_set_bit_rate(avs[0], 0, 64, &bit_rate_error));
    CHECK(!toxav_audio_set_bit_rate(avs[0], 0, 3, &bit_rate_error));
    CHECK(toxav_video_set_bit_rate(avs[0], 0, 800, &bit_rate_error));
    send_media(400, 320, 240, true, true);
    /* video off and on again, audio off and on again */
    CHECK(toxav_bit_rate_set(avs[0], 0, -1, 0, &bit_rate_error));
    iterate_all(200);
    fill_frame(3, 320, 240);
    CHECK(!toxav_video_send_frame(avs[0], 0, 320, 240, plane_y, plane_u, plane_v, &frame_error)
          && frame_error == TOXAV_ERR_SEND_FRAME_PAYLOAD_TYPE_DISABLED);
    CHECK(toxav_bit_rate_set(avs[0], 0, -1, 500, &bit_rate_error));
    CHECK(toxav_bit_rate_set(avs[0], 0, 0, -1, &bit_rate_error));
    iterate_all(200);
    CHECK(!toxav_audio_send_frame(avs[0], 0, pcm, 960, 1, 48000, &frame_error)
          && frame_error == TOXAV_ERR_SEND_FRAME_PAYLOAD_TYPE_DISABLED);
    CHECK(toxav_bit_rate_set(avs[0], 0, 48, -1, &bit_rate_error));
    toxav_audio_set_bit_rate(avs[0], 0, 0, &bit_rate_error);
    toxav_audio_set_bit_rate(avs[0], 0, 48, &bit_rate_error);
    toxav_video_set_bit_rate(avs[0], 0, 0, &bit_rate_error);
    toxav_video_set_bit_rate(avs[0], 0, 500, &bit_rate_error);
    send_media(400, 320, 240, true, true);

    /* every option with small, large and wrong values. Media goes on in between,
     * as most options are only looked at when a frame is encoded or decoded. */
    static const int32_t values[] = {-1, 0, 1, 2, 3, 8, 16, 60, 250, 2000, 30000, 1000000};

    for (int option = 0; option <= 19; ++option) {
        if (option == TOXAV_ENCODER_CODEC_USED) {
            continue;
        }

        for (size_t v = 0; v < sizeof(values) / sizeof(values[0]); ++v) {
            toxav_option_set(avs[0], 0, (TOXAV_OPTIONS_OPTION)option, values[v], &option_error);
            toxav_option_set(avs[1], 0, (TOXAV_OPTIONS_OPTION)option, values[v], &option_error);
        }

        send_media(80, 320, 240, true, true);
    }

    /* back to values that work */
    toxav_option_set(avs[0], 0, TOXAV_ENCODER_VIDEO_BITRATE_AUTOSET, 1, &option_error);
    toxav_option_set(avs[1], 0, TOXAV_ENCODER_VIDEO_BITRATE_AUTOSET, 1, &option_error);
    toxav_option_set(avs[0], 0, TOXAV_ENCODER_VIDEO_MAX_BITRATE, 2000, &option_error);
    toxav_option_set(avs[1], 0, TOXAV_ENCODER_VIDEO_MAX_BITRATE, 2000, &option_error);
    toxav_option_set(avs[0], 0, TOXAV_ENCODER_VIDEO_MIN_BITRATE, 100, &option_error);
    toxav_option_set(avs[1], 0, TOXAV_ENCODER_VIDEO_MIN_BITRATE, 100, &option_error);
    toxav_option_set(avs[0], 0, TOXAV_DECODER_VIDEO_BUFFER_MS, 0, &option_error);
    toxav_option_set(avs[1], 0, TOXAV_DECODER_VIDEO_BUFFER_MS, 0, &option_error);
    toxav_option_set(avs[0], 0, TOXAV_DECODER_VIDEO_ADD_DELAY_MS, 0, &option_error);
    toxav_option_set(avs[1], 0, TOXAV_DECODER_VIDEO_ADD_DELAY_MS, 0, &option_error);

    for (int orientation = 0; orientation < 5; ++orientation) {
        toxav_option_set(avs[0], 0, TOXAV_CLIENT_INPUT_VIDEO_ORIENTATION, orientation, &option_error);
        send_media(150, 320, 240, true, true);
    }

    toxav_option_set(avs[0], 0, TOXAV_CLIENT_INPUT_VIDEO_ORIENTATION, 0, &option_error);
    send_media(1500, 320, 240, true, true);

    /* the callbacks with time stamps */
    set_av_callbacks(0, true);
    set_av_callbacks(1, true);
    before = states[1].video_frames;
    const int audio_before = states[1].audio_frames;
    send_media(2500, 320, 240, true, true);
    CHECK(states[1].video_frames > before);
    CHECK(states[1].audio_frames > audio_before);
    set_av_callbacks(0, false);
    set_av_callbacks(1, false);

    /* audio is iterated by the application itself */
    toxav_audio_iterate_seperation(avs[1], true);

    for (int i = 0; i < 20; ++i) {
        fill_frame(i, 320, 240);
        toxav_audio_send_frame(avs[0], 0, pcm, 960, 1, 48000, NULL);
        iterate_all(20);
        toxav_audio_iterate(avs[1]);
    }

    toxav_audio_iterate_seperation(avs[1], false);

    /* the call ends: the other side is told, and nothing can be sent */
    before = states[1].call_states;
    CHECK(toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_CANCEL, &control_error));
    CHECK(wait_counter(&states[1].call_states, before + 1, 30000));
    CHECK((states[1].last_call_state & TOXAV_FRIEND_CALL_STATE_FINISHED) != 0);
    CHECK(!toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_CANCEL, &control_error));
    CHECK(!toxav_audio_send_frame(avs[0], 0, pcm, 960, 1, 48000, &frame_error));
    iterate_all(500);
}

static void test_call_vp8(void)
{
    printf("TEST call with VP8\n");
    TOXAV_ERR_OPTION_SET option_error;

    CHECK(start_call(48, 600));

    for (int i = 0; i < NUM; ++i) {
        CHECK(toxav_option_set(avs[i], 0, TOXAV_ENCODER_CODEC_USED, TOXAV_ENCODER_CODEC_USED_VP8, &option_error));
    }

    int before0 = states[0].video_frames;
    int before1 = states[1].video_frames;
    const uint64_t end = now_ms() + 30000;

    while ((states[0].video_frames < before0 + 5 || states[1].video_frames < before1 + 5) && now_ms() < end) {
        send_media(200, 320, 240, true, true);
    }

    CHECK(states[0].video_frames >= before0 + 5 && states[1].video_frames >= before1 + 5);

    /* VP8 options while it runs */
    static const int32_t values[] = {-1, 0, 1, 2, 3, 8, 16, 60, 250, 2000, 30000, 1000000};

    for (int option = 0; option <= 19; ++option) {
        if (option == TOXAV_ENCODER_CODEC_USED) {
            continue;
        }

        for (size_t v = 0; v < sizeof(values) / sizeof(values[0]); ++v) {
            toxav_option_set(avs[0], 0, (TOXAV_OPTIONS_OPTION)option, values[v], &option_error);
            send_media(45, 320, 240, true, true);
        }
    }

    toxav_option_set(avs[0], 0, TOXAV_ENCODER_VP8_QUALITY, TOXAV_ENCODER_VP8_QUALITY_HIGH, &option_error);
    send_media(300, 320, 240, true, true);
    toxav_option_set(avs[0], 0, TOXAV_ENCODER_VP8_QUALITY, TOXAV_ENCODER_VP8_QUALITY_NORMAL, &option_error);
    toxav_option_set(avs[0], 0, TOXAV_ENCODER_KF_METHOD, TOXAV_ENCODER_KF_METHOD_PATTERN, &option_error);
    send_media(300, 320, 240, true, true);
    toxav_option_set(avs[0], 0, TOXAV_ENCODER_KF_METHOD, TOXAV_ENCODER_KF_METHOD_NORMAL, &option_error);
    toxav_option_set(avs[0], 0, TOXAV_ENCODER_VIDEO_MAX_BITRATE, 2000, &option_error);
    toxav_option_set(avs[0], 0, TOXAV_ENCODER_VIDEO_MIN_BITRATE, 100, &option_error);
    toxav_option_set(avs[0], 0, TOXAV_DECODER_VIDEO_BUFFER_MS, 0, &option_error);
    toxav_option_set(avs[0], 0, TOXAV_DECODER_VIDEO_ADD_DELAY_MS, 0, &option_error);

    /* sizes and bit rates with VP8 */
    static const uint16_t sizes[][2] = {{640, 480}, {160, 120}, {322, 242}, {320, 240}};

    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        send_media(500, sizes[s][0], sizes[s][1], true, true);
    }

    toxav_bit_rate_set(avs[0], 0, 32, 250, NULL);
    send_media(400, 320, 240, true, true);
    toxav_bit_rate_set(avs[0], 0, 64, 1500, NULL);
    send_media(400, 320, 240, true, true);
    /* the other codecs by number, and back to H.264 in the running call */
    toxav_option_set(avs[0], 0, TOXAV_ENCODER_CODEC_USED, TOXAV_ENCODER_CODEC_USED_VP9, &option_error);
    send_media(400, 320, 240, true, true);
    toxav_option_set(avs[0], 0, TOXAV_ENCODER_CODEC_USED, TOXAV_ENCODER_CODEC_USED_H265, &option_error);
    send_media(400, 320, 240, true, true);
    toxav_option_set(avs[0], 0, TOXAV_ENCODER_CODEC_USED, 77, &option_error);
    toxav_option_set(avs[0], 0, TOXAV_ENCODER_CODEC_USED, TOXAV_ENCODER_CODEC_USED_H264, &option_error);
    send_media(600, 320, 240, true, true);
    end_call();
}

static void test_call_kinds(void)
{
    printf("TEST audio only, video only, different bit rates on the two sides\n");
    /* audio only */
    CHECK(start_call(48, 0));
    CHECK(states[1].call_audio && !states[1].call_video);
    int before = states[1].audio_frames;
    send_media(1500, 320, 240, true, true);
    CHECK(states[1].audio_frames > before);
    /* video is added in the running call */
    toxav_bit_rate_set(avs[0], 0, -1, 500, NULL);
    toxav_bit_rate_set(avs[1], 0, -1, 500, NULL);
    send_media(1000, 320, 240, true, true);
    end_call();

    /* video only */
    CHECK(start_call(0, 500));
    CHECK(!states[1].call_audio && states[1].call_video);
    before = states[1].video_frames;
    const uint64_t end = now_ms() + 20000;

    while (states[1].video_frames < before + 2 && now_ms() < end) {
        send_media(200, 320, 240, true, true);
    }

    CHECK(states[1].video_frames >= before + 2);
    end_call();

    /* the one that answers wants audio only */
    states[1].auto_answer = false;
    before = states[1].calls;
    CHECK(toxav_call(avs[0], 0, 48, 500, NULL));
    CHECK(wait_counter(&states[1].calls, before + 1, 30000));
    TOXAV_ERR_ANSWER answer_error;
    CHECK(!toxav_answer(avs[1], 0, 3, 0, &answer_error) && answer_error == TOXAV_ERR_ANSWER_INVALID_BIT_RATE);
    CHECK(toxav_answer(avs[1], 0, 64, 0, &answer_error) && answer_error == TOXAV_ERR_ANSWER_OK);
    send_media(1000, 320, 240, true, true);
    end_call();

    /* nothing at all */
    CHECK(start_call(0, 0));
    send_media(300, 320, 240, true, true);
    end_call();
}

static bool cond_no_calls(void)
{
    return !toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_PAUSE, NULL)
           && !toxav_call_control(avs[1], 0, TOXAV_CALL_CONTROL_PAUSE, NULL);
}

static void test_call_setup_variants(void)
{
    printf("TEST reject, cancel while ringing, both call at the same time\n");
    TOXAV_ERR_CALL_CONTROL control_error;
    TOXAV_ERR_SEND_FRAME frame_error;

    /* B rejects */
    states[1].auto_answer = false;
    int before = states[1].calls;
    int states_before = states[0].call_states;
    CHECK(toxav_call(avs[0], 0, 48, 500, NULL));
    CHECK(wait_counter(&states[1].calls, before + 1, 30000));
    /* while it rings: no media, no pause */
    CHECK(!toxav_audio_send_frame(avs[0], 0, pcm, 960, 1, 48000, &frame_error));
    CHECK(!toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_PAUSE, &control_error));
    CHECK(!toxav_call_control(avs[1], 0, TOXAV_CALL_CONTROL_MUTE_AUDIO, &control_error));
    CHECK(!toxav_bit_rate_set(avs[1], 0, 48, 500, NULL));
    CHECK(toxav_call_control(avs[1], 0, TOXAV_CALL_CONTROL_CANCEL, &control_error));
    CHECK(wait_counter(&states[0].call_states, states_before + 1, 30000));
    CHECK((states[0].last_call_state & TOXAV_FRIEND_CALL_STATE_FINISHED) != 0);
    iterate_all(500);

    /* A gives up while it rings */
    before = states[1].calls;
    states_before = states[1].call_states;
    CHECK(toxav_call(avs[0], 0, 48, 500, NULL));
    CHECK(wait_counter(&states[1].calls, before + 1, 30000));
    CHECK(toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_CANCEL, &control_error));
    CHECK(wait_counter(&states[1].call_states, states_before + 1, 30000));
    iterate_all(500);

    /* both call at the same moment: it must end in a state where both can call again */
    toxav_call(avs[0], 0, 48, 500, NULL);
    toxav_call(avs[1], 0, 48, 500, NULL);
    iterate_all(2000);
    toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_CANCEL, NULL);
    toxav_call_control(avs[1], 0, TOXAV_CALL_CONTROL_CANCEL, NULL);
    iterate_all(1000);
    toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_CANCEL, NULL);
    toxav_call_control(avs[1], 0, TOXAV_CALL_CONTROL_CANCEL, NULL);
    CHECK(wait_for(cond_no_calls, 30000));
    iterate_all(500);

    /* many short calls after each other */
    for (int i = 0; i < 6; ++i) {
        CHECK(start_call(48, 500));
        send_media(150, 320, 240, true, true);
        end_call();
    }
}

/* Video that is H.264 already when the application hands it over, and the
 * callback that gives the application H.264 instead of pictures. */
static void test_h264_passthrough(void)
{
    printf("TEST H.264 frames from the application, H.264 to the application\n");
    static uint8_t encoded[200000];
    uint32_t encoded_size = 0;
    TOXAV_ERR_SEND_FRAME frame_error;

    /* the NGC encoder makes H.264 frames of 480x640 */
    void *coder = toxav_ngc_video_init(500, 40);
    CHECK(coder != NULL);

    if (coder == NULL) {
        return;
    }

    CHECK(start_call(48, 600));
    const int before = states[1].video_frames;

    for (int round = 0; round < 60; ++round) {
        fill_frame(round, 480, 640);
        encoded_size = 0;

        if (toxav_ngc_video_encode(coder, 500, 40, 480, 640, plane_y, plane_u, plane_v, encoded, &encoded_size)
                && encoded_size > 0) {
            if (round % 2 == 0) {
                toxav_video_send_frame_h264(avs[0], 0, 480, 640, encoded, encoded_size, &frame_error);
            } else {
                toxav_video_send_frame_h264_age(avs[0], 0, 480, 640, encoded, encoded_size, &frame_error, 10);
            }
        }

        iterate_all(40);
    }

    printf("    pictures from H.264 input: %d\n", states[1].video_frames - before);
    /* wrong sizes */
    toxav_video_send_frame_h264(avs[0], 0, 480, 640, encoded, 0, &frame_error);
    toxav_video_send_frame_h264(avs[0], 0, 0, 0, encoded, 10, &frame_error);
    end_call();

    /* now the receiver wants the H.264 data itself */
    want_h264_callbacks = true;
    set_av_callbacks(1, false);
    CHECK(start_call(48, 600));
    send_media(3000, 320, 240, true, true);
    printf("    H.264 frames for the application: %d\n", states[1].h264_frames);
    set_av_callbacks(1, true);
    send_media(1500, 320, 240, true, true);
    end_call();
    want_h264_callbacks = false;
    set_av_callbacks(1, false);
    toxav_ngc_video_kill(coder);
    toxav_ngc_video_kill(NULL);
}

static void test_ngc_audio(void)
{
    printf("TEST NGC audio functions\n");
    static uint8_t encoded[4000];
    static int16_t decoded[5760 * 2 * 2];
    uint32_t encoded_size = 0;

    for (int channels = 1; channels <= 2; ++channels) {
        void *coder = toxav_ngc_audio_init(16000, 48000, channels);
        CHECK(coder != NULL);

        if (coder == NULL) {
            continue;
        }

        fill_frame(channels, 320, 240);
        /* 20, 40, 60 and 120 ms */
        static const int32_t counts[] = {960, 1920, 2880, 5760};

        for (size_t c = 0; c < sizeof(counts) / sizeof(counts[0]); ++c) {
            encoded_size = 0;

            if (toxav_ngc_audio_encode(coder, pcm, counts[c], encoded, &encoded_size)) {
                CHECK(encoded_size > 0 && encoded_size < sizeof(encoded));
                CHECK(toxav_ngc_audio_decode(coder, encoded, encoded_size, decoded) > 0);
            }
        }

        /* not a frame length of opus, and data that is not opus */
        toxav_ngc_audio_encode(coder, pcm, 1000, encoded, &encoded_size);
        memset(encoded, 0xff, 50);
        toxav_ngc_audio_decode(coder, encoded, 50, decoded);
        toxav_ngc_audio_decode(coder, encoded, 0, decoded);
        toxav_ngc_audio_kill(coder);
    }

    toxav_ngc_audio_kill(NULL);
    /* settings that opus does not take */
    void *bad = toxav_ngc_audio_init(16000, 12345, 1);

    if (bad != NULL) {
        toxav_ngc_audio_kill(bad);
    }

    bad = toxav_ngc_audio_init(16000, 48000, 7);

    if (bad != NULL) {
        toxav_ngc_audio_kill(bad);
    }
}

static bool cond_conference_invite(void)
{
    return states[1].conference_invites >= want_count;
}

static int conference_a = -1;
static int conference_b = -1;

static bool cond_conference_two(void)
{
    return tox_conference_peer_count(toxes[0], (uint32_t)conference_a, NULL) == 2
           && tox_conference_peer_count(toxes[1], (uint32_t)conference_b, NULL) == 2;
}

static void test_av_conference(void)
{
    printf("TEST audio conference\n");
    conference_a = toxav_add_av_groupchat(toxes[0], group_audio_cb, &states[0]);
    CHECK(conference_a >= 0);
    CHECK(tox_conference_get_type(toxes[0], (uint32_t)conference_a, NULL) == TOX_CONFERENCE_TYPE_AV);
    CHECK(toxav_groupchat_av_enabled(toxes[0], (uint32_t)conference_a));
    want_count = states[1].conference_invites + 1;
    CHECK(tox_conference_invite(toxes[0], 0, (uint32_t)conference_a, NULL));
    CHECK(wait_for(cond_conference_invite, 30000));
    /* an AV conference can not be joined as a text conference, and the other way round */
    Tox_Err_Conference_Join join_error;
    CHECK(tox_conference_join(toxes[1], 0, states[1].cookie, states[1].cookie_length, &join_error) == UINT32_MAX
          && join_error == TOX_ERR_CONFERENCE_JOIN_WRONG_TYPE);
    CHECK(toxav_join_av_groupchat(toxes[1], 0, states[1].cookie, 3, group_audio_cb, &states[1]) < 0);
    conference_b = toxav_join_av_groupchat(toxes[1], 0, states[1].cookie, (uint16_t)states[1].cookie_length,
                                           group_audio_cb, &states[1]);
    CHECK(conference_b >= 0);
    CHECK(wait_for(cond_conference_two, 60000));
    iterate_all(1500);

    /* audio in all formats */
    const int before = states[1].group_audio;
    static const uint32_t rates[] = {48000, 24000, 16000, 12000, 8000};

    for (int round = 0; round < 60; ++round) {
        const uint32_t rate = rates[(round / 12) % 5];
        const uint8_t channels = (uint8_t)(1 + (round / 6) % 2);
        fill_frame(round, 320, 240);
        toxav_group_send_audio(toxes[0], (uint32_t)conference_a, pcm, rate / 50, channels, rate);
        toxav_group_send_audio(toxes[1], (uint32_t)conference_b, pcm, rate / 50, channels, rate);
        iterate_all(20);
    }

    printf("    conference audio callbacks: %d\n", states[1].group_audio - before);
    CHECK(states[1].group_audio > before);
    /* wrong arguments */
    CHECK(toxav_group_send_audio(toxes[0], 99, pcm, 960, 1, 48000) < 0);
    CHECK(toxav_group_send_audio(toxes[0], (uint32_t)conference_a, pcm, 960, 3, 48000) < 0);
    CHECK(toxav_group_send_audio(toxes[0], (uint32_t)conference_a, pcm, 961, 1, 48000) < 0);
    CHECK(toxav_group_send_audio(toxes[0], (uint32_t)conference_a, pcm, 960, 1, 12345) < 0);
    CHECK(toxav_group_send_audio(toxes[0], (uint32_t)conference_a, pcm, 100000, 1, 48000) < 0);

    /* AV off and on in a running conference, and AV for a text conference */
    CHECK(toxav_groupchat_disable_av(toxes[0], (uint32_t)conference_a) == 0);
    CHECK(!toxav_groupchat_av_enabled(toxes[0], (uint32_t)conference_a));
    CHECK(toxav_groupchat_disable_av(toxes[0], (uint32_t)conference_a) != 0);
    CHECK(toxav_group_send_audio(toxes[0], (uint32_t)conference_a, pcm, 960, 1, 48000) < 0);
    CHECK(toxav_groupchat_enable_av(toxes[0], (uint32_t)conference_a, group_audio_cb, &states[0]) == 0);
    CHECK(toxav_groupchat_enable_av(toxes[0], (uint32_t)conference_a, group_audio_cb, &states[0]) != 0);
    CHECK(toxav_groupchat_enable_av(toxes[0], 99, group_audio_cb, &states[0]) != 0);
    CHECK(toxav_groupchat_disable_av(toxes[0], 99) != 0);
    CHECK(!toxav_groupchat_av_enabled(toxes[0], 99));
    const uint32_t text = tox_conference_new(toxes[0], NULL);
    CHECK(!toxav_groupchat_av_enabled(toxes[0], text));
    toxav_groupchat_enable_av(toxes[0], text, group_audio_cb, &states[0]);
    toxav_groupchat_disable_av(toxes[0], text);
    tox_conference_delete(toxes[0], text, NULL);

    for (int round = 0; round < 10; ++round) {
        toxav_group_send_audio(toxes[0], (uint32_t)conference_a, pcm, 960, 1, 48000);
        iterate_all(20);
    }

    /* a conference without audio callback */
    const int silent = toxav_add_av_groupchat(toxes[0], NULL, NULL);
    CHECK(silent >= 0);
    tox_conference_delete(toxes[0], (uint32_t)silent, NULL);
    CHECK(tox_conference_delete(toxes[1], (uint32_t)conference_b, NULL));
    iterate_all(1000);
    CHECK(tox_conference_delete(toxes[0], (uint32_t)conference_a, NULL));
}

/* A call is running when the friend goes away, and when toxav is killed. */
static bool cond_friend_offline(void)
{
    return tox_friend_get_connection_status(toxes[0], 0, NULL) == TOX_CONNECTION_NONE;
}

static void test_call_ends_badly(void)
{
    printf("TEST the friend disappears in a call, toxav_kill() in a call\n");
    CHECK(start_call(48, 500));
    send_media(500, 320, 240, true, true);
    /* B is not iterated any more: A notices that the friend is gone */
    const uint64_t end = now_ms() + 90000;
    const int before = states[0].call_states;

    while (!cond_friend_offline() && now_ms() < end) {
        fill_frame(1, 320, 240);
        toxav_video_send_frame(avs[0], 0, 320, 240, plane_y, plane_u, plane_v, NULL);
        toxav_audio_send_frame(avs[0], 0, pcm, 960, 1, 48000, NULL);
        tox_iterate(toxes[0], &states[0]);
        toxav_iterate(avs[0]);
        usleep(20000);
    }

    CHECK(cond_friend_offline());
    CHECK(states[0].call_states > before);
    TOXAV_ERR_CALL call_error;
    CHECK(!toxav_call(avs[0], 0, 48, 500, &call_error) && call_error == TOXAV_ERR_CALL_FRIEND_NOT_CONNECTED);
    /* B still has its call when its toxav is killed */
    toxav_kill(avs[1]);
    avs[1] = NULL;
    CHECK(wait_for(all_connected, 180000));
    /* A calls B, who has no toxav any more */
    toxav_call(avs[0], 0, 48, 500, NULL);
    iterate_all(1500);
    toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_CANCEL, NULL);
    iterate_all(300);
    /* toxav is killed while a call rings */
    toxav_call(avs[0], 0, 48, 500, NULL);
    toxav_kill(avs[0]);
    avs[0] = NULL;
    iterate_all(500);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);

    setup();

    if (checks_failed == 0) {
        test_errors_without_call();
        test_call_h264();
        test_call_vp8();
        test_call_kinds();
        test_call_setup_variants();
        test_h264_passthrough();
        test_ngc_audio();
        test_av_conference();
        test_call_ends_badly();
    }

    for (int i = 0; i < NUM; ++i) {
        if (avs[i] != NULL) {
            toxav_kill(avs[i]);
        }
    }

    for (int i = 0; i < NUM; ++i) {
        tox_kill(toxes[i]);
    }

    printf("%d checks passed, %d checks failed\n", checks_ok, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
