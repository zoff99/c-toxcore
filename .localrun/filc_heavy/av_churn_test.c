/* ToxAV call churn and threading stress test.
 *
 * Two clients on localhost. The main thread runs tox_iterate() for both and
 * starts, changes and ends calls in a loop. Four threads run toxav_iterate()
 * and toxav_audio_iterate() (the thread layout of the fork's own custom
 * tests). Two more threads send audio and video frames of changing sizes the
 * whole time, also while a call is being set up or torn down.
 *
 * usage: av_churn_test [-seed N] [-time SEC] [-port BASE]
 */
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "toxav/toxav.h"
#include "toxcore/tox.h"

static volatile bool stop_all = false;
static volatile uint64_t audio_rx[2], video_rx[2], audio_tx[2], video_tx[2], calls_seen;
static volatile uint32_t call_state[2];
static ToxAV *avs[2];
static Tox *toxes[2];
static uint64_t seed = 1;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static uint64_t rnd(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *s = x;
    return x;
}

static int who(ToxAV *av)
{
    return av == avs[0] ? 0 : 1;
}

static void on_call(ToxAV *av, uint32_t fn, bool audio, bool video, void *ud)
{
    uint64_t *s = (uint64_t *)ud;
    const uint32_t r = (uint32_t)(rnd(s) % 10);
    ++calls_seen;

    if (r == 0) {
        toxav_call_control(av, fn, TOXAV_CALL_CONTROL_CANCEL, NULL);
    } else if (r != 1) {
        toxav_answer(av, fn, r % 2 ? 48 : 0, r % 3 ? 2000 : 0, NULL);
    }
}

static void on_call_state(ToxAV *av, uint32_t fn, uint32_t state, void *ud)
{
    call_state[who(av)] = state;
}

static void on_audio(ToxAV *av, uint32_t fn, const int16_t *pcm, size_t samples, uint8_t channels, uint32_t rate,
                     void *ud)
{
    volatile int16_t sum = 0;

    for (size_t i = 0; i < samples * channels; ++i) {
        sum ^= pcm[i];
    }

    ++audio_rx[who(av)];
}

static void on_video(ToxAV *av, uint32_t fn, uint16_t w, uint16_t h, const uint8_t *y, const uint8_t *u,
                     const uint8_t *v, int32_t ys, int32_t us, int32_t vs, void *ud)
{
    volatile uint8_t sum = 0;

    for (uint32_t row = 0; row < h; ++row) {
        for (uint32_t col = 0; col < w; ++col) {
            sum ^= y[row * (ys < 0 ? -ys : ys) + col];
        }
    }

    for (uint32_t row = 0; row < h / 2u; ++row) {
        for (uint32_t col = 0; col < w / 2u; ++col) {
            sum ^= u[row * (us < 0 ? -us : us) + col];
            sum ^= v[row * (vs < 0 ? -vs : vs) + col];
        }
    }

    ++video_rx[who(av)];
}

static void *video_iter_thread(void *arg)
{
    while (!stop_all) {
        toxav_iterate((ToxAV *)arg);
        usleep(4000);
    }

    return NULL;
}

static void *audio_iter_thread(void *arg)
{
    while (!stop_all) {
        toxav_audio_iterate((ToxAV *)arg);
        usleep(4000);
    }

    return NULL;
}

static const uint16_t sizes[][2] = {{176, 144}, {320, 240}, {640, 480}, {16, 16}, {162, 122}, {480, 640}, {1280, 720}, {2, 2}};

static void *send_thread(void *arg)
{
    const int me = (int)(intptr_t)arg;
    ToxAV *av = avs[me];
    uint64_t s = seed * 7001 + (uint64_t)me * 31 + 5;
    const size_t max_px = 1280 * 720;
    uint8_t *y = (uint8_t *)malloc(max_px);
    uint8_t *u = (uint8_t *)malloc(max_px / 4);
    uint8_t *v = (uint8_t *)malloc(max_px / 4);
    int16_t pcm[5760 * 2];
    static const uint32_t rates[] = {48000, 24000, 16000, 12000, 8000};
    static const uint32_t ms10[] = {25, 50, 100, 200, 400, 600};    /* frame length in 0.1 ms */
    uint32_t wh = 0;

    while (!stop_all) {
        if (rnd(&s) % 50 == 0) {
            wh = (uint32_t)(rnd(&s) % (sizeof(sizes) / sizeof(sizes[0])));
        }

        const uint16_t w = sizes[wh][0];
        const uint16_t h = sizes[wh][1];
        const uint8_t base = (uint8_t)rnd(&s);

        for (size_t i = 0; i < (size_t)w * h; ++i) {
            y[i] = (uint8_t)(base + i / 7);
        }

        memset(u, base, (size_t)(w / 2) * (h / 2));
        memset(v, (uint8_t)~base, (size_t)(w / 2) * (h / 2));

        TOXAV_ERR_SEND_FRAME err;

        if (toxav_video_send_frame(av, 0, w, h, y, u, v, &err)) {
            ++video_tx[me];
        }

        for (int k = 0; k < 3; ++k) {
            const uint32_t rate = rates[rnd(&s) % 5];
            const uint8_t channels = (uint8_t)(1 + rnd(&s) % 2);
            const size_t samples = (size_t)rate * ms10[rnd(&s) % 6] / 10000;

            for (size_t i = 0; i < samples * channels; ++i) {
                pcm[i] = (int16_t)rnd(&s);
            }

            if (toxav_audio_send_frame(av, 0, pcm, samples, channels, rate, &err)) {
                ++audio_tx[me];
            }
        }

        usleep(15000);
    }

    free(y);
    free(u);
    free(v);
    return NULL;
}

static void iterate_ms(unsigned ms)
{
    const uint64_t end = now_ms() + ms;

    do {
        tox_iterate(toxes[0], NULL);
        tox_iterate(toxes[1], NULL);
        usleep(3000);
    } while (now_ms() < end);
}

int main(int argc, char **argv)
{
    unsigned run_seconds = 60;
    uint16_t base_port = 38000;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-seed") == 0 && i + 1 < argc) {
            seed = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "-time") == 0 && i + 1 < argc) {
            run_seconds = (unsigned)atoi(argv[++i]);
        } else if (strcmp(argv[i], "-port") == 0 && i + 1 < argc) {
            base_port = (uint16_t)atoi(argv[++i]);
        } else {
            return 2;
        }
    }

    uint64_t s = seed * 99991 + 3;
    uint64_t cb_seed[2] = {seed * 13 + 1, seed * 17 + 2};

    for (int i = 0; i < 2; ++i) {
        struct Tox_Options *opts = tox_options_new(NULL);
        tox_options_set_ipv6_enabled(opts, false);
        tox_options_set_local_discovery_enabled(opts, false);
        tox_options_set_start_port(opts, (uint16_t)(base_port + i * 20));
        tox_options_set_end_port(opts, (uint16_t)(base_port + i * 20 + 19));
        toxes[i] = tox_new(opts, NULL);
        tox_options_free(opts);

        if (toxes[i] == NULL) {
            fprintf(stderr, "tox_new failed\n");
            return 3;
        }
    }

    uint8_t pk[2][TOX_PUBLIC_KEY_SIZE];
    uint8_t dht[TOX_PUBLIC_KEY_SIZE];
    tox_self_get_public_key(toxes[0], pk[0]);
    tox_self_get_public_key(toxes[1], pk[1]);
    tox_self_get_dht_id(toxes[0], dht);
    tox_friend_add_norequest(toxes[0], pk[1], NULL);
    tox_friend_add_norequest(toxes[1], pk[0], NULL);
    tox_bootstrap(toxes[1], "127.0.0.1", tox_self_get_udp_port(toxes[0], NULL), dht, NULL);

    const uint64_t connect_end = now_ms() + 60000;

    while (tox_friend_get_connection_status(toxes[0], 0, NULL) == TOX_CONNECTION_NONE
            || tox_friend_get_connection_status(toxes[1], 0, NULL) == TOX_CONNECTION_NONE) {
        iterate_ms(50);

        if (now_ms() > connect_end) {
            fprintf(stderr, "friends did not connect\n");
            return 4;
        }
    }

    for (int i = 0; i < 2; ++i) {
        avs[i] = toxav_new(toxes[i], NULL);

        if (avs[i] == NULL) {
            fprintf(stderr, "toxav_new failed\n");
            return 5;
        }

        toxav_audio_iterate_seperation(avs[i], true);
        toxav_callback_call(avs[i], on_call, &cb_seed[i]);
        toxav_callback_call_state(avs[i], on_call_state, NULL);
        toxav_callback_audio_receive_frame(avs[i], on_audio, NULL);
        toxav_callback_video_receive_frame(avs[i], on_video, NULL);
    }

    pthread_t th[6];
    pthread_create(&th[0], NULL, video_iter_thread, avs[0]);
    pthread_create(&th[1], NULL, audio_iter_thread, avs[0]);
    pthread_create(&th[2], NULL, video_iter_thread, avs[1]);
    pthread_create(&th[3], NULL, audio_iter_thread, avs[1]);
    pthread_create(&th[4], NULL, send_thread, (void *)(intptr_t)0);
    pthread_create(&th[5], NULL, send_thread, (void *)(intptr_t)1);

    const uint64_t end = now_ms() + (uint64_t)run_seconds * 1000;
    uint64_t calls = 0;
    static const int32_t codecs[] = {TOXAV_ENCODER_CODEC_USED_VP8, TOXAV_ENCODER_CODEC_USED_H264};

    while (now_ms() < end) {
        const int caller = (int)(rnd(&s) % 2);
        const uint32_t abr = rnd(&s) % 5 == 0 ? 0 : (uint32_t)(6 + rnd(&s) % 90);
        const uint32_t vbr = rnd(&s) % 5 == 0 ? 0 : (uint32_t)(100 + rnd(&s) % 4000);

        if (!toxav_call(avs[caller], 0, abr, vbr, NULL)) {
            iterate_ms(50);
            toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_CANCEL, NULL);
            toxav_call_control(avs[1], 0, TOXAV_CALL_CONTROL_CANCEL, NULL);
            iterate_ms(50);
            continue;
        }

        ++calls;
        toxav_option_set(avs[caller], 0, TOXAV_ENCODER_CODEC_USED, codecs[rnd(&s) % 2], NULL);
        toxav_option_set(avs[1 - caller], 0, TOXAV_ENCODER_CODEC_USED, codecs[rnd(&s) % 2], NULL);

        /* sometimes hang up at once, sometimes while ringing, mostly after some talk */
        const uint32_t kind = (uint32_t)(rnd(&s) % 10);
        const unsigned talk = kind == 0 ? 0 : kind == 1 ? 30 : 200 + (unsigned)(rnd(&s) % 2500);
        const uint64_t talk_end = now_ms() + talk;

        while (now_ms() < talk_end) {
            iterate_ms(40);
            const int side = (int)(rnd(&s) % 2);

            switch (rnd(&s) % 40) {
                case 0:
                    toxav_call_control(avs[side], 0, TOXAV_CALL_CONTROL_PAUSE, NULL);
                    break;

                case 1:
                    toxav_call_control(avs[side], 0, TOXAV_CALL_CONTROL_RESUME, NULL);
                    break;

                case 2:
                    toxav_call_control(avs[side], 0, TOXAV_CALL_CONTROL_MUTE_AUDIO, NULL);
                    break;

                case 3:
                    toxav_call_control(avs[side], 0, TOXAV_CALL_CONTROL_UNMUTE_AUDIO, NULL);
                    break;

                case 4:
                    toxav_call_control(avs[side], 0, TOXAV_CALL_CONTROL_HIDE_VIDEO, NULL);
                    break;

                case 5:
                    toxav_call_control(avs[side], 0, TOXAV_CALL_CONTROL_SHOW_VIDEO, NULL);
                    break;

                case 6:
                    toxav_bit_rate_set(avs[side], 0, (int32_t)(6 + rnd(&s) % 90), (int32_t)(100 + rnd(&s) % 4000), NULL);
                    break;

                case 7:
                    toxav_option_set(avs[side], 0, TOXAV_ENCODER_CODEC_USED, codecs[rnd(&s) % 2], NULL);
                    break;

                default:
                    break;
            }
        }

        toxav_call_control(avs[rnd(&s) % 2], 0, TOXAV_CALL_CONTROL_CANCEL, NULL);
        iterate_ms(20 + (unsigned)(rnd(&s) % 150));
        /* make sure both sides are out of the call before the next one */
        toxav_call_control(avs[0], 0, TOXAV_CALL_CONTROL_CANCEL, NULL);
        toxav_call_control(avs[1], 0, TOXAV_CALL_CONTROL_CANCEL, NULL);
        iterate_ms(20);
    }

    stop_all = true;

    for (int i = 0; i < 6; ++i) {
        pthread_join(th[i], NULL);
    }

    toxav_kill(avs[0]);
    toxav_kill(avs[1]);
    tox_kill(toxes[0]);
    tox_kill(toxes[1]);

    printf("done: seed=%llu calls=%llu rung=%llu audio tx=%llu/%llu rx=%llu/%llu video tx=%llu/%llu rx=%llu/%llu, no panic\n",
           (unsigned long long)seed, (unsigned long long)calls, (unsigned long long)calls_seen,
           (unsigned long long)audio_tx[0], (unsigned long long)audio_tx[1], (unsigned long long)audio_rx[0],
           (unsigned long long)audio_rx[1], (unsigned long long)video_tx[0], (unsigned long long)video_tx[1],
           (unsigned long long)video_rx[0], (unsigned long long)video_rx[1]);
    return 0;
}
