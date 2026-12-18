/*
 * test_ngcft_threads.c - all functions can be called from all threads, at the
 * same time and in any order. Run it with ThreadSanitizer: make tsan
 */
#include <pthread.h>
#include <stdatomic.h>

#include "test_app.h"

#define THREADS 4

typedef struct Client
{
    Tox *tox;
    NGCFT *ft;
    struct Client *peer;
    uint8_t own_key[32];
    atomic_int in_callback;
    atomic_int parallel_callbacks;       /* must stay 0 */
    atomic_int started;                  /* transfers that the app knows */
    atomic_int ended;
    atomic_int completed;
    bool is_requested[256];              /* for each file_id, protected by g_app_lock */
} Client;

static Client g_client[2];
static uint8_t g_group_id[32];
static atomic_bool g_quit;
static pthread_mutex_t g_app_lock = PTHREAD_MUTEX_INITIALIZER;

static void enter_callback(Client *client)
{
    if (atomic_fetch_add(&client->in_callback, 1) != 0)
    {
        atomic_fetch_add(&client->parallel_callbacks, 1);
    }

    /* The app uses its own lock in callbacks and around calls of ngcft. If ngcft
     * would hold its lock here, this is a deadlock. */
    pthread_mutex_lock(&g_app_lock);
    pthread_mutex_unlock(&g_app_lock);
}

static void leave_callback(Client *client)
{
    atomic_fetch_sub(&client->in_callback, 1);
}

static void t_offer(Tox *tox, const uint8_t *g, const uint8_t *s, const uint8_t *r,
                    const uint8_t *f, uint32_t kind, uint64_t size, const uint8_t *name,
                    size_t name_length, void *user_data)
{
    Client *client = (Client *)user_data;
    enter_callback(client);
    (void)tox;
    (void)kind;
    (void)size;
    (void)name;
    (void)name_length;

    /* A request was counted already. But if we have stopped it, a late INIT can
     * still arrive. Then it is a new offer. */
    pthread_mutex_lock(&g_app_lock);

    if (!client->is_requested[f[0]])
    {
        atomic_fetch_add(&client->started, 1);
    }

    pthread_mutex_unlock(&g_app_lock);

    if (f[0] % 4 != 0)
    {
        ngcft_answer(client->ft, g, s, r, f, f[0] % 4 != 1);
    }

    leave_callback(client);
}

static bool t_request(Tox *tox, const uint8_t *g, const uint8_t *s, const uint8_t *r,
                      const uint8_t *f, void *user_data)
{
    Client *client = (Client *)user_data;
    enter_callback(client);
    (void)tox;
    bool is_ok = ngcft_offer(client->ft, g, s, r, f, 0, 20000, NULL, 0);

    if (is_ok)
    {
        atomic_fetch_add(&client->started, 1);
    }

    leave_callback(client);
    return is_ok;
}

static bool t_read(Tox *tox, const uint8_t *g, const uint8_t *s, const uint8_t *r,
                   const uint8_t *f, uint64_t position, uint8_t *data, size_t length,
                   void *user_data)
{
    Client *client = (Client *)user_data;
    enter_callback(client);
    (void)tox;
    (void)g;
    (void)s;
    (void)r;
    (void)position;
    memset(data, f[0], length);
    leave_callback(client);
    return true;
}

static bool t_write(Tox *tox, const uint8_t *g, const uint8_t *s, const uint8_t *r,
                    const uint8_t *f, uint64_t position, const uint8_t *data, size_t length,
                    void *user_data)
{
    Client *client = (Client *)user_data;
    enter_callback(client);
    (void)tox;
    (void)g;
    (void)s;
    (void)r;
    (void)position;
    bool is_ok = data[0] == f[0] && data[length - 1] == f[0];
    leave_callback(client);
    return is_ok;
}

static void t_ended(Tox *tox, const uint8_t *g, const uint8_t *s, const uint8_t *r,
                    const uint8_t *f, NGCFT_End_Reason reason, void *user_data)
{
    Client *client = (Client *)user_data;
    enter_callback(client);
    (void)tox;
    (void)g;
    (void)s;
    (void)r;
    atomic_fetch_add(&client->ended, 1);

    if (memcmp(r, client->own_key, 32) == 0)
    {
        pthread_mutex_lock(&g_app_lock);
        client->is_requested[f[0]] = false;
        pthread_mutex_unlock(&g_app_lock);
    }

    if (reason == NGCFT_END_REASON_COMPLETE)
    {
        atomic_fetch_add(&client->completed, 1);
    }

    leave_callback(client);
}

static void start_client(Client *client)
{
    client->ft = ngcft_new();

    if (client->ft == NULL)
    {
        abort();
    }

    ngcft_set_on_offer_cb(client->ft, t_offer, client);
    ngcft_set_on_request_cb(client->ft, t_request, client);
    ngcft_set_on_read_cb(client->ft, t_read, client);
    ngcft_set_on_write_cb(client->ft, t_write, client);
    ngcft_set_on_ended_cb(client->ft, t_ended, client);
    mock_set_callback(client->tox, ngcft_feed, client->ft);
}

static void start_clients(void)
{
    mock_group_id(0, g_group_id);
    memset(g_client, 0, sizeof(g_client));

    for (int i = 0; i < 2; i++)
    {
        g_client[i].tox = mock_tox_new();
        g_client[i].peer = &g_client[1 - i];
        mock_key(g_client[i].tox, 0, g_client[i].own_key);
        start_client(&g_client[i]);
    }
}

/* Call one random function. */
static void call_something(Client *client, uint32_t *random)
{
    *random = *random * 1103515245u + 12345u;
    uint32_t value = *random >> 8;
    const uint8_t *own = client->own_key;
    const uint8_t *peer = client->peer->own_key;
    bool i_send = (value & 1) != 0;
    uint8_t file_id[32] = { 0 };

    switch ((value >> 1) % 8)
    {
        case 0:
        case 1:
        {
            file_id[0] = (uint8_t)(1 + (value >> 5) % 20);

            if (ngcft_offer(client->ft, g_group_id, own, peer, file_id, 0, 20000, NULL, 0))
            {
                atomic_fetch_add(&client->started, 1);
            }

            break;
        }

        case 2:
        {
            file_id[0] = (uint8_t)(100 + (value >> 5) % 20);   /* only for requests */

            pthread_mutex_lock(&g_app_lock);

            if (ngcft_request(client->ft, g_group_id, peer, own, file_id))
            {
                atomic_fetch_add(&client->started, 1);
                client->is_requested[file_id[0]] = true;
            }

            pthread_mutex_unlock(&g_app_lock);
            break;
        }

        case 3:
        {
            file_id[0] = (uint8_t)(4 * (1 + (value >> 5) % 5));
            ngcft_answer(client->ft, g_group_id, peer, own, file_id, (value & 0x10000) != 0);
            break;
        }

        case 4:
        {
            file_id[0] = (uint8_t)(1 + (value >> 5) % 120);
            ngcft_stop(client->ft, g_group_id, i_send ? own : peer, i_send ? peer : own, file_id);
            break;
        }

        case 5:
        {
            ngcft_iterate(client->ft, client->tox);
            break;
        }

        case 6:
        {
            ngcft_set_on_read_cb(client->ft, t_read, client);
            break;
        }

        default:
        {
            /* With the lock of the app, like many real apps do it. */
            pthread_mutex_lock(&g_app_lock);
            file_id[0] = 1;
            ngcft_stop(client->ft, g_group_id, own, peer, file_id);
            pthread_mutex_unlock(&g_app_lock);
            break;
        }
    }
}

static void *api_thread(void *argument)
{
    uint32_t random = (uint32_t)(uintptr_t)argument * 7919u;

    while (!atomic_load(&g_quit))
    {
        call_something(&g_client[random % 2], &random);
    }

    return NULL;
}

/* The network: calls ngcft_feed() while others call ngcft_iterate(). */
static void *net_thread(void *argument)
{
    (void)argument;

    while (!atomic_load(&g_quit))
    {
        mock_advance(5);
        mock_deliver();
        usleep(20);
    }

    return NULL;
}

static void *iterate_thread(void *argument)
{
    Client *client = (Client *)argument;

    while (!atomic_load(&g_quit))
    {
        ngcft_iterate(client->ft, client->tox);
        usleep(20);
    }

    return NULL;
}

static bool test_all_functions_in_parallel(void)
{
    start_clients();
    atomic_store(&g_quit, false);
    pthread_t threads[THREADS + 3];

    for (int i = 0; i < THREADS; i++)
    {
        T_ASSERT_INT_EQ(pthread_create(&threads[i], NULL, api_thread,
                                       (void *)(uintptr_t)(i + 1)), 0, "thread");
    }

    T_ASSERT_INT_EQ(pthread_create(&threads[THREADS], NULL, net_thread, NULL), 0, "thread");
    T_ASSERT_INT_EQ(pthread_create(&threads[THREADS + 1], NULL, iterate_thread, &g_client[0]), 0,
                    "thread");
    T_ASSERT_INT_EQ(pthread_create(&threads[THREADS + 2], NULL, iterate_thread, &g_client[1]), 0,
                    "thread");
    sleep(4);
    atomic_store(&g_quit, true);

    for (int i = 0; i < THREADS + 3; i++)
    {
        pthread_join(threads[i], NULL);
    }

    /* Let everything end, then count. */
    for (int i = 0; i < 40000; i++)
    {
        mock_advance(20);
        mock_deliver();
        ngcft_iterate(g_client[0].ft, g_client[0].tox);
        ngcft_iterate(g_client[1].ft, g_client[1].tox);
    }

    for (int i = 0; i < 2; i++)
    {
        Client *client = &g_client[i];
        T_ASSERT_INT_EQ(client->parallel_callbacks, 0, "callbacks come one after the other");
        T_ASSERT_INT_EQ(client->ended, client->started, "on_ended exactly once for each");
        T_ASSERT_INT_GT(client->completed, 0, "some were completed");
        ngcft_kill(client->ft);
        mock_tox_kill(client->tox);
    }

    return true;
}

/* Kill and start again while other threads use the old pointer. */
static bool test_kill_while_others_are_busy(void)
{
    start_clients();
    atomic_store(&g_quit, false);
    NGCFT *old = g_client[0].ft;
    pthread_t threads[THREADS];

    for (int round = 0; round < 200; round++)
    {
        atomic_store(&g_quit, false);

        for (int i = 0; i < THREADS; i++)
        {
            T_ASSERT_INT_EQ(pthread_create(&threads[i], NULL, i == 0 ? net_thread : api_thread,
                                           (void *)(uintptr_t)(round * 8 + i + 1)), 0, "thread");
        }

        usleep(1000);
        ngcft_kill(old);       /* the others still use it */
        usleep(1000);
        atomic_store(&g_quit, true);

        for (int i = 0; i < THREADS; i++)
        {
            pthread_join(threads[i], NULL);
        }

        T_ASSERT_INT_EQ(g_client[0].in_callback, 0, "no callback is running after kill");
        start_client(&g_client[0]);
        old = g_client[0].ft;
    }

    for (int i = 0; i < 2; i++)
    {
        ngcft_kill(g_client[i].ft);
        mock_tox_kill(g_client[i].tox);
    }

    return true;
}

static int count_threads(void)
{
    int threads = -1;
    char line[200];
    FILE *file = fopen("/proc/self/status", "r");

    if (file == NULL)
    {
        return -1;
    }

    while (fgets(line, sizeof(line), file) != NULL)
    {
        if (sscanf(line, "Threads: %d", &threads) == 1)
        {
            break;
        }
    }

    fclose(file);
    return threads;
}

/* Without ngcft_iterate() nothing happens: no thread, no packet, no callback. */
static bool test_nothing_happens_without_iterate(void)
{
    App *a = app_new();
    App *b = app_new();
    int threads = count_threads();
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 1, 5000);
    T_ASSERT_TRUE(offer(&t), "offer");
    mock_advance(1000);
    usleep(50000);
    T_ASSERT_INT_EQ(mock_sent(0xC1), 0, "nothing was sent");
    ngcft_iterate(a->ft, a->tox);
    mock_deliver();
    usleep(50000);
    T_ASSERT_INT_EQ(to_file(&t)->offers, 0, "no callback in ngcft_feed()");
    T_ASSERT_TRUE(stop(a, &t), "stop");
    T_ASSERT_INT_EQ(from_file(&t)->ended, 0, "no callback in ngcft_stop()");
    T_ASSERT_INT_EQ(mock_sent(0xC6), 0, "nothing was sent in ngcft_stop()");
    ngcft_iterate(a->ft, a->tox);
    T_ASSERT_INT_EQ(from_file(&t)->ended, 1, "now it was called");
    T_ASSERT_INT_EQ(count_threads(), threads, "ngcft has no threads");
    free_apps();
    return true;
}

int main(void)
{
    printf("test_ngcft_threads\n");
    TEST_SUITE("threads");
    RUN_TEST(test_nothing_happens_without_iterate);
    RUN_TEST_DIRECT(test_all_functions_in_parallel);
    RUN_TEST_DIRECT(test_kill_while_others_are_busy);
    SUITE_END();
    return test_summary("test_ngcft_threads");
}
