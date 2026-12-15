#define _POSIX_C_SOURCE 200809L

/*
 * example_ngcft.c - how to hook ngcft into a simple Tox client.
 *
 * This is a complete, minimal skeleton. The "files" it transfers are
 * generated patterns in memory, so the example has no filesystem code;
 * swap send_file_chunk()/store_file_chunk() for fread()/fwrite() to
 * transfer real files.
 *
 * Build (standalone, needs the zoff99 fork's toxcore installed):
 *   cc -DNGCFT_STANDALONE -c example_ngcft.c -I/path/to/fork/include \
 *      -I/path/to/ngcft
 *   cc example_ngcft.o ngcft.o -ltoxcore -lpthread -o example
 *
 * Read README_ngcft.md for the step-by-step explanation.
 */

#include "ngcft.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Our demo "file": 100000 bytes, content computed from the offset.
 * file_id is the text "DEMO", filled up with zeros to 32 bytes, so
 * peers can ask for it. A real app would use a hash of the file. */
#define DEMO_FILE_SIZE 100000
#define DEMO_FILE_KIND 1
static const uint8_t DEMO_FILE_ID[NGCFT_FILE_ID_SIZE] = "DEMO";
static const char DEMO_FILE_NAME[] = "demo.bin";

typedef struct App
{
    NGCFT *ft;
    Tox *tox;
    uint32_t group_number;

    /* receive side accumulation */
    uint8_t *recv_buf;
    uint64_t recv_size;
    uint64_t recv_got;
} App;

static uint8_t demo_byte(uint64_t offset)
{
    return (uint8_t)((offset * 31u + 7u) ^ (offset >> 8));
}

/* ------------------------------------------------------------------ */
/* the five callbacks (they fire WITHOUT the ngcft lock, so they may  */
/* call any ngcft_* function)                                         */
/* ------------------------------------------------------------------ */

/* A peer asks us for a file. Look it up by (kind, id), then offer it. */
static void on_recv_request(Tox *tox, uint32_t group_number, uint32_t peer_id,
                            uint32_t file_kind, const uint8_t *file_id,
                            size_t file_id_size, void *user_data)
{
    App *app = (App *)user_data;

    if (file_kind == DEMO_FILE_KIND && file_id_size == NGCFT_FILE_ID_SIZE
        && memcmp(file_id, DEMO_FILE_ID, NGCFT_FILE_ID_SIZE) == 0)
    {
        uint8_t transfer_id = 0;
        bool ok = ngcft_start(app->ft, tox, group_number, peer_id,
                               DEMO_FILE_KIND, file_id, file_id_size,
                               DEMO_FILE_SIZE,
                               (const uint8_t *)DEMO_FILE_NAME, strlen(DEMO_FILE_NAME),
                               &transfer_id);
        printf("request: offering DEMO, start=%d tf=%u\n", (int)ok, transfer_id);
    }
}

/* A peer offers us a file. Return true to accept. */
static bool on_recv_init(Tox *tox, uint32_t group_number, uint32_t peer_id,
                         uint32_t file_kind, const uint8_t *file_id,
                         size_t file_id_size, uint8_t transfer_id,
                         uint64_t file_size, const uint8_t *filename,
                         size_t filename_size, void *user_data)
{
    App *app = (App *)user_data;
    (void)tox;
    (void)group_number;
    (void)peer_id;
    (void)file_kind;
    (void)file_id;
    (void)file_id_size;
    (void)transfer_id;
    (void)filename;        /* clean it before you use it as a path! */
    (void)filename_size;

    if (file_size > 16 * 1024 * 1024)
    {
        return false;   /* deny: too big for this demo */
    }

    free(app->recv_buf);
    app->recv_buf = (uint8_t *)malloc((size_t)file_size);
    app->recv_size = file_size;
    app->recv_got = 0;
    return app->recv_buf != NULL;
}

/* The box asks us to fill a chunk: copy file bytes at offset. */
static void on_send_data(Tox *tox, uint32_t group_number, uint32_t peer_id,
                         uint8_t transfer_id, uint64_t offset,
                         uint8_t *out_data, size_t data_size, void *user_data)
{
    (void)tox;
    (void)group_number;
    (void)peer_id;
    (void)transfer_id;
    (void)user_data;

    for (size_t i = 0; i < data_size; i++)
    {
        out_data[i] = demo_byte(offset + i);   /* replace with fread() */
    }
}

/* The box hands us a chunk: in-order, reassembled. Just take it. */
static void on_recv_data(Tox *tox, uint32_t group_number, uint32_t peer_id,
                         uint8_t transfer_id, uint64_t offset,
                         const uint8_t *data, size_t data_size, void *user_data)
{
    App *app = (App *)user_data;
    (void)tox;
    (void)group_number;
    (void)peer_id;
    (void)transfer_id;

    if (app->recv_buf != NULL && offset + data_size <= app->recv_size)
    {
        memcpy(app->recv_buf + offset, data, data_size);   /* or fwrite() */
        app->recv_got += data_size;
    }
}

/* A transfer ended. reason tells you why (see NGCFT_End_Reason). */
static void on_ended(Tox *tox, uint32_t group_number, uint32_t peer_id,
                     uint8_t transfer_id, NGCFT_End_Reason reason,
                     void *user_data)
{
    App *app = (App *)user_data;
    (void)tox;
    (void)group_number;
    (void)peer_id;

    printf("transfer %u ended, reason=%d\n", transfer_id, (int)reason);

    if (reason == NGCFT_END_COMPLETED && app->recv_got == app->recv_size
        && app->recv_buf != NULL)
    {
        bool ok = true;

        for (uint64_t i = 0; i < app->recv_size; i++)
        {
            if (app->recv_buf[i] != demo_byte(i))
            {
                ok = false;
            }
        }

        printf("received %llu bytes, integrity: %s\n",
               (unsigned long long)app->recv_got, ok ? "OK" : "CORRUPT");
    }
}

/* The fork has no user_data parameter on the callback setter: the
 * callback receives whatever we pass to tox_iterate(). We pass &app,
 * so this trampoline forwards to ngcft_feed with the right context. */
static void on_custom_private_packet(Tox *tox, uint32_t group_number,
                                     uint32_t peer_id, const uint8_t *data,
                                     size_t length, void *user_data)
{
    App *app = (App *)user_data;
    ngcft_feed(tox, group_number, peer_id, data, length, app->ft);
}

/* ------------------------------------------------------------------ */
/* wiring                                                              */
/* ------------------------------------------------------------------ */

int main(void)
{
    App app;
    memset(&app, 0, sizeof(app));

    /* STEP 1: create the transfer context (NULL = default options). */
    app.ft = ngcft_new(NULL);

    if (app.ft == NULL)
    {
        return 1;
    }

    /* STEP 2: register the callbacks BEFORE any traffic can arrive. */
    ngcft_set_recv_request_cb(app.ft, on_recv_request, &app);
    ngcft_set_recv_init_cb(app.ft, on_recv_init, &app);
    ngcft_set_send_data_cb(app.ft, on_send_data, &app);
    ngcft_set_recv_data_cb(app.ft, on_recv_data, &app);
    ngcft_set_ended_cb(app.ft, on_ended, &app);

    /* STEP 3: create Tox as usual. */
    Tox_Err_Options_New opt_err;
    struct Tox_Options *opts = tox_options_new(&opt_err);

    if (opts == NULL)
    {
        ngcft_kill(app.ft);
        return 1;
    }

    Tox_Err_New new_err;
    app.tox = tox_new(opts, &new_err);
    tox_options_free(opts);

    if (app.tox == NULL)
    {
        ngcft_kill(app.ft);
        return 1;
    }

    /* STEP 4: feed every custom private packet into ngcft. The fork's
     * setter has NO user_data parameter; the callback receives the
     * user_data we pass to tox_iterate() below (&app), so we register
     * the trampoline. If you pass the NGCFT* to tox_iterate instead,
     * you can register ngcft_feed directly. */
    tox_callback_group_custom_private_packet(app.tox, on_custom_private_packet);

    /* ... your normal client code: bootstrap, add friends, create or
     * join a group, invite peers, etc. For the demo we create a group
     * and wait; run a second instance and invite it to see transfers.
     *
     *   Tox_Err_Group_New gerr;
     *   app.group_number = tox_group_new(app.tox, name, name_len,
     *                                    nick, nick_len, &gerr);
     *   tox_group_invite_friend(app.tox, app.group_number, 0, &ierr);
     *
     * Once a peer is in the group, ask them for the demo file:
     *   ngcft_request(app.ft, app.tox, app.group_number, peer_id,
     *                  DEMO_FILE_KIND, DEMO_FILE_ID, NGCFT_FILE_ID_SIZE);
     * or push it to them without being asked:
     *   ngcft_start(app.ft, app.tox, app.group_number, peer_id,
     *                DEMO_FILE_KIND, DEMO_FILE_ID, NGCFT_FILE_ID_SIZE,
     *                DEMO_FILE_SIZE, (const uint8_t *)DEMO_FILE_NAME,
     *                strlen(DEMO_FILE_NAME), &tf);
     * ... */

    /* STEP 5: the main loop. Call tox_iterate() and ngcft_iterate()
     * back to back, every 10-50 ms. ngcft measures elapsed time itself
     * from a monotonic clock - no delta bookkeeping for you to do. */
    for (;;)
    {
        tox_iterate(app.tox, &app);
        ngcft_iterate(app.ft, app.tox);

        uint32_t interval = tox_iteration_interval(app.tox);
        struct timespec sleep_ts;
        sleep_ts.tv_sec = interval / 1000;
        sleep_ts.tv_nsec = (long)(interval % 1000) * 1000000L;
        nanosleep(&sleep_ts, NULL);
    }

    /* On shutdown (unreachable in this demo loop): stop threads that
     * call the API first, then kill. Order matters! */
    ngcft_kill(app.ft);
    tox_kill(app.tox);
    free(app.recv_buf);
    return 0;
}
