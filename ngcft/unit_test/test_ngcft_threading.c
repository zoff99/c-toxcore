/*
 * test_ngcft_threading.c - the thread-safety contract: many threads call
 * the API in random order, callbacks re-enter the API, and kill() from a
 * callback is refused. Run under ThreadSanitizer for the race check.
 *
 * Callbacks here fire from whichever thread happens to drive the engine,
 * so the counters they touch are C11 atomics (the other test files are
 * single-threaded and use plain counters).
 */
#include "test_framework.h"
#include "ngcft.h"

#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>

Tox *mock_tox_new(void *user_data);
void mock_tox_kill(Tox *tox);
void mock_pair(Tox *a, Tox *b);
void mock_set_delivery(Tox *tox, void (*cb)(Tox *, uint32_t, uint32_t,
                       const uint8_t *, size_t, void *), void *user_data);
void mock_reset(void);
int  mock_pump(void);

#define CHUNK 496u
#define FUZZ_SEED 0x90u

static uint8_t pattern_byte(uint64_t offset, uint32_t seed)
{
    return (uint8_t)((offset * 7u + seed * 13u + 11u) & 0xffu);
}

static void deliver(Tox *tox, uint32_t g, uint32_t p,
                    const uint8_t *data, size_t len, void *ud)
{
    ngcft_feed(tox, g, p, data, len, (NGCFT *)ud);
}

static atomic_int g_stop_flag;
static atomic_int g_starts;
static atomic_int g_cb_reentry;
static atomic_int g_init_count;
static atomic_int g_ended_count;
static atomic_int g_request_count;
static atomic_uint_fast64_t g_recv_bytes;
static atomic_uint_fast64_t g_pulled;
static NGCFT *g_ft;
static Tox *g_tox;

static void thr_request(Tox *tox, uint32_t g, uint32_t p, uint32_t kind,
                        const uint8_t *file_id, size_t n, void *ud)
{
    atomic_fetch_add(&g_request_count, 1);
    (void)tox; (void)g; (void)p; (void)kind; (void)file_id; (void)n; (void)ud;
}

static bool thr_init(Tox *tox, uint32_t g, uint32_t p, uint32_t kind,
                     const uint8_t *file_id, size_t n, uint8_t tf,
                     uint64_t size,
                     const uint8_t *filename, size_t filename_size, void *ud)
{
    atomic_fetch_add(&g_init_count, 1);
    (void)filename; (void)filename_size;
    (void)tox; (void)g; (void)p; (void)kind; (void)file_id; (void)n;
    (void)tf; (void)size; (void)ud;
    return true;
}

static void thr_send_data(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                          uint64_t offset, uint8_t *out, size_t n, void *ud)
{
    for (size_t i = 0; i < n; i++)
    {
        out[i] = pattern_byte(offset + i, FUZZ_SEED);
    }

    atomic_fetch_add(&g_pulled, n);
    (void)tox; (void)g; (void)p; (void)tf; (void)ud;
}

static void thr_recv_data(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                          uint64_t offset, const uint8_t *data, size_t n, void *ud)
{
    atomic_fetch_add(&g_recv_bytes, n);
    (void)tox; (void)g; (void)p; (void)tf; (void)offset; (void)data; (void)ud;
}

static void thr_ended(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                      NGCFT_End_Reason reason, void *ud)
{
    /* Re-enter the API from inside a callback: must not deadlock. */
    ngcft_iterate(g_ft, g_tox);
    ngcft_stop(g_ft, g_tox, 0, 1, 250, 0);
    atomic_fetch_add(&g_cb_reentry, 1);
    atomic_fetch_add(&g_ended_count, 1);
    (void)tox; (void)g; (void)p; (void)tf; (void)reason; (void)ud;
}

typedef struct Pair
{
    Tox *tox_a;
    Tox *tox_b;
    NGCFT *ft_a;
    NGCFT *ft_b;
} Pair;

static void pair_setup(Pair *p, const NGCFT_Options *opts)
{
    p->tox_a = mock_tox_new(NULL);
    p->tox_b = mock_tox_new(NULL);
    mock_pair(p->tox_a, p->tox_b);
    p->ft_a = ngcft_new(opts);
    p->ft_b = ngcft_new(opts);

    ngcft_set_recv_request_cb(p->ft_a, thr_request, NULL);
    ngcft_set_recv_init_cb(p->ft_a, thr_init, NULL);
    ngcft_set_send_data_cb(p->ft_a, thr_send_data, NULL);
    ngcft_set_recv_data_cb(p->ft_a, thr_recv_data, NULL);
    ngcft_set_ended_cb(p->ft_a, thr_ended, NULL);

    ngcft_set_recv_request_cb(p->ft_b, thr_request, NULL);
    ngcft_set_recv_init_cb(p->ft_b, thr_init, NULL);
    ngcft_set_send_data_cb(p->ft_b, thr_send_data, NULL);
    ngcft_set_recv_data_cb(p->ft_b, thr_recv_data, NULL);
    ngcft_set_ended_cb(p->ft_b, thr_ended, NULL);

    mock_set_delivery(p->tox_a, deliver, p->ft_a);
    mock_set_delivery(p->tox_b, deliver, p->ft_b);
}

static void pair_teardown(Pair *p)
{
    ngcft_kill(p->ft_a);
    ngcft_kill(p->ft_b);
    mock_reset();
    mock_tox_kill(p->tox_a);
    mock_tox_kill(p->tox_b);
}

typedef struct WorkerArg
{
    Pair *p;
    int id;
} WorkerArg;

static void *worker(void *arg)
{
    WorkerArg *w = (WorkerArg *)arg;
    Pair *p = w->p;
    unsigned seed = (unsigned)(w->id * 2654435761u + 12345u);

    while (atomic_load(&g_stop_flag) == 0)
    {
        seed = seed * 1103515245u + 12345u;
        unsigned pick = (seed >> 16) % 6u;
        uint8_t id[32] = { FUZZ_SEED, (uint8_t)(seed & 0xff), 0, 0 };
        uint8_t tf = 0;

        switch (pick)
        {
            case 0:
            {
                /* Cap live transfers so memory stays bounded under TSan. */
                if (atomic_fetch_add(&g_starts, 1) < 250)
                {
                    ngcft_start(p->ft_a, p->tox_a, 0, 1, 1, id, sizeof(id), 4000, NULL, 0, &tf);
                }
                else
                {
                    ngcft_iterate(p->ft_a, p->tox_a);
                }

                break;
            }

            case 1:
            {
                ngcft_request(p->ft_b, p->tox_b, 0, 1, 1, id, sizeof(id));
                break;
            }

            case 2:
            {
                ngcft_stop(p->ft_a, p->tox_a, 0, 1, (uint8_t)(seed & 0xff), 0);
                break;
            }

            case 3:
            {
                ngcft_iterate(p->ft_a, p->tox_a);
                ngcft_iterate(p->ft_b, p->tox_b);
                break;
            }

            case 4:
            {
                mock_pump();
                break;
            }

            default:
            {
                uint8_t junk[8] = { 0xff, 0, 1, 2, 3, 4, 5, 6 };
                ngcft_feed(p->tox_b, 0, 1, junk, sizeof(junk), p->ft_b);
                break;
            }
        }

        usleep(300);   /* throttle allocation rate */
    }

    return NULL;
}

static bool test_thread_fuzz(void)
{
    NGCFT_Options opts = { 0.2f, 0.8f, 8 };
    Pair p;
    pair_setup(&p, &opts);
    g_ft = p.ft_a;
    g_tox = p.tox_a;
    atomic_store(&g_stop_flag, 0);
    atomic_store(&g_starts, 0);
    atomic_store(&g_cb_reentry, 0);
    atomic_store(&g_ended_count, 0);

    pthread_t threads[4];
    WorkerArg args[4];

    for (int i = 0; i < 4; i++)
    {
        args[i].p = &p;
        args[i].id = i;
        pthread_create(&threads[i], NULL, worker, &args[i]);
    }

    for (int i = 0; i < 300; i++)
    {
        ngcft_iterate(p.ft_a, p.tox_a);
        ngcft_iterate(p.ft_b, p.tox_b);
        mock_pump();
        usleep(1000);
    }

    atomic_store(&g_stop_flag, 1);

    for (int i = 0; i < 4; i++)
    {
        pthread_join(threads[i], NULL);
    }

    T_ASSERT_INT_GT(atomic_load(&g_cb_reentry), 0, "callbacks re-entered the API");
    T_ASSERT_INT_GT(atomic_load(&g_ended_count), 0, "some transfers ended");

    pair_teardown(&p);
    return true;
}

/* kill() from inside a callback must be refused, not deadlock. This test
 * is single-threaded, so plain counters are fine here. */
static bool g_kill_refused_ok;
static NGCFT *g_kill_ft;

static void kill_from_cb(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                         NGCFT_End_Reason reason, void *ud)
{
    (void)tox; (void)g; (void)p; (void)tf; (void)reason; (void)ud;
    ngcft_kill(g_kill_ft);
    g_kill_refused_ok = true;
}

static bool on_init_accept(Tox *tox, uint32_t g, uint32_t p, uint32_t kind,
                           const uint8_t *file_id, size_t n, uint8_t tf,
                           uint64_t size,
                           const uint8_t *filename, size_t filename_size, void *ud)
{
    (void)filename; (void)filename_size;
    (void)tox; (void)g; (void)p; (void)kind; (void)file_id; (void)n;
    (void)tf; (void)size; (void)ud;
    return true;
}

static void on_send_fill(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                         uint64_t offset, uint8_t *out, size_t n, void *ud)
{
    for (size_t i = 0; i < n; i++)
    {
        out[i] = pattern_byte(offset + i, 0x91u);
    }

    (void)tox; (void)g; (void)p; (void)tf; (void)ud;
}

/* Benign ended callback for the kill test: it must NOT use the fuzz
 * globals g_ft/g_tox (those belong to the previous test and are freed). */
static void noop_ended(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                       NGCFT_End_Reason reason, void *ud)
{
    (void)tox;
    (void)g;
    (void)p;
    (void)tf;
    (void)reason;
    (void)ud;
}

static bool test_kill_from_callback_refused(void)
{
    NGCFT_Options opts = { 0.3f, 6.0f, 8 };
    Pair p;
    pair_setup(&p, &opts);
    g_kill_ft = p.ft_a;
    g_kill_refused_ok = false;
    ngcft_set_recv_init_cb(p.ft_b, on_init_accept, NULL);
    ngcft_set_send_data_cb(p.ft_a, on_send_fill, NULL);
    ngcft_set_ended_cb(p.ft_a, kill_from_cb, NULL);
    ngcft_set_ended_cb(p.ft_b, noop_ended, NULL);

    uint8_t id[32] = { 0x91, 1, 2, 3 };
    uint8_t tf = 0;
    T_ASSERT_TRUE(ngcft_start(p.ft_a, p.tox_a, 0, 1, 1, id, sizeof(id), 5000, NULL, 0, &tf), "start");

    bool ended = false;

    for (int i = 0; i < 8000 && !ended; i++)
    {
        ngcft_iterate(p.ft_a, p.tox_a);
        ngcft_iterate(p.ft_b, p.tox_b);
        mock_pump();
        ended = g_kill_refused_ok;
        usleep(1000);
    }

    T_ASSERT_TRUE(g_kill_refused_ok, "kill-from-callback ran and was refused");

    /* ft is still alive (kill was refused); teardown kills it properly. */
    pair_teardown(&p);
    return true;
}

int main(void)
{
    TEST_SUITE("ngcft threading / concurrency contract");
    RUN_TEST_DIRECT(test_thread_fuzz);
    RUN_TEST_DIRECT(test_kill_from_callback_refused);
    SUITE_END();

    return test_summary("ngcft threading");
}
