/*
 * example_ngcft.c - how to use ngcft in a simple Tox client.
 *
 * It saves received files in the current folder, as "received_1", "received_2",
 * and so on. Read the comments STEP 1 to STEP 6.
 *
 * Build (the c-toxcore fork must be installed):
 *   cc -DNGCFT_STANDALONE example_ngcft.c -ltoxcore -lpthread -o example
 *
 * Read README_ngcft.md for more.
 */

#define _POSIX_C_SOURCE 200809L

#include "ngcft.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_FILE_SIZE (100 * 1024 * 1024)

/* One transfer. A real app would have a list of them. */
typedef struct Transfer
{
    uint8_t file_id[TOX_FILE_ID_LENGTH];
    FILE *file;
} Transfer;

typedef struct App
{
    Tox *tox;
    NGCFT *ft;
    Transfer sending;
    Transfer receiving;
    int received_files;
} App;

static bool is_this(const Transfer *transfer, const uint8_t *file_id)
{
    return transfer->file != NULL && memcmp(transfer->file_id, file_id, TOX_FILE_ID_LENGTH) == 0;
}

/* ------------------------------------------------------------------ */
/* STEP 1: the callbacks. They are called inside of ngcft_iterate().    */
/* ------------------------------------------------------------------ */

/* A peer offers us a file. A real app would ask the user here, and call
 * ngcft_answer() later. */
static void on_offer(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                     const uint8_t *receiver_key, const uint8_t *file_id, uint32_t kind,
                     uint64_t file_size, const uint8_t *filename, size_t filename_length,
                     void *user_data)
{
    App *app = (App *)user_data;
    (void)tox;
    (void)kind;
    (void)filename;          /* picked by the peer: never use it as a path without a check */
    (void)filename_length;

    bool accept = app->receiving.file == NULL && file_size <= MAX_FILE_SIZE;

    if (accept)
    {
        char path[50];
        app->received_files++;
        snprintf(path, sizeof(path), "received_%d", app->received_files);
        app->receiving.file = fopen(path, "wb");
        memcpy(app->receiving.file_id, file_id, TOX_FILE_ID_LENGTH);
        accept = app->receiving.file != NULL;
    }

    ngcft_answer(app->ft, group_id, sender_key, receiver_key, file_id, accept);
}

/* A peer asks us for a file. We have none. Look at README_ngcft.md. */
static bool on_request(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                       const uint8_t *receiver_key, const uint8_t *file_id, void *user_data)
{
    (void)tox;
    (void)group_id;
    (void)sender_key;
    (void)receiver_key;
    (void)file_id;
    (void)user_data;
    return false;
}

/* ngcft needs these bytes of the file. */
static bool on_read(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                    const uint8_t *receiver_key, const uint8_t *file_id, uint64_t position,
                    uint8_t *data, size_t length, void *user_data)
{
    App *app = (App *)user_data;
    (void)tox;
    (void)group_id;
    (void)sender_key;
    (void)receiver_key;

    if (!is_this(&app->sending, file_id))
    {
        return false;
    }

    if (fseek(app->sending.file, (long)position, SEEK_SET) != 0)
    {
        return false;
    }

    return fread(data, 1, length, app->sending.file) == length;
}

/* ngcft has received these bytes of the file. */
static bool on_write(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                     const uint8_t *receiver_key, const uint8_t *file_id, uint64_t position,
                     const uint8_t *data, size_t length, void *user_data)
{
    App *app = (App *)user_data;
    (void)tox;
    (void)group_id;
    (void)sender_key;
    (void)receiver_key;

    if (!is_this(&app->receiving, file_id))
    {
        return false;
    }

    /* Always use the position: it can start again at 0. */
    if (fseek(app->receiving.file, (long)position, SEEK_SET) != 0)
    {
        return false;
    }

    return fwrite(data, 1, length, app->receiving.file) == length;
}

/* A transfer has ended, good or bad. Close the file here. */
static void on_ended(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                     const uint8_t *receiver_key, const uint8_t *file_id, NGCFT_End_Reason reason,
                     void *user_data)
{
    App *app = (App *)user_data;
    Transfer *both[2] = { &app->sending, &app->receiving };
    (void)tox;
    (void)group_id;
    (void)sender_key;
    (void)receiver_key;

    for (int i = 0; i < 2; i++)
    {
        if (is_this(both[i], file_id))
        {
            fclose(both[i]->file);
            both[i]->file = NULL;
        }
    }

    if (reason == NGCFT_END_REASON_COMPLETE)
    {
        printf("the file is complete\n");
    }
    else
    {
        printf("the file is NOT complete, reason %d\n", (int)reason);
    }
}

/* Tox gives us the pointer from tox_iterate(). Give all packets to ngcft. It
 * ignores packets that are not for it. */
static void on_private_packet(Tox *tox, uint32_t group_number, uint32_t peer_id,
                              const uint8_t *data, size_t length, void *user_data)
{
    App *app = (App *)user_data;
    ngcft_feed(tox, group_number, peer_id, data, length, app->ft);
}

/* ------------------------------------------------------------------ */
/* STEP 2: send a file to a peer in a group.                            */
/* ------------------------------------------------------------------ */

/* Make a file_id that nobody has used before: the hash of our own key, the time
 * and a counter. */
static void make_file_id(const uint8_t *own_key, uint8_t *file_id)
{
    static uint32_t counter = 0;
    counter++;
    char text[TOX_GROUP_PEER_PUBLIC_KEY_SIZE + 50] = { 0 };
    memcpy(text, own_key, TOX_GROUP_PEER_PUBLIC_KEY_SIZE);
    snprintf(text + TOX_GROUP_PEER_PUBLIC_KEY_SIZE, 50, "%lld %u", (long long)time(NULL),
             (unsigned int)counter);
    tox_hash(file_id, (const uint8_t *)text, sizeof(text));
}

static bool send_file(App *app, uint32_t group_number, uint32_t peer_id, const char *path,
                      const char *filename)
{
    uint8_t group_id[TOX_GROUP_CHAT_ID_SIZE];
    uint8_t own_key[TOX_GROUP_PEER_PUBLIC_KEY_SIZE];
    uint8_t peer_key[TOX_GROUP_PEER_PUBLIC_KEY_SIZE];

    if (app->sending.file != NULL
        || !tox_group_get_chat_id(app->tox, group_number, group_id, NULL)
        || !tox_group_self_get_public_key(app->tox, group_number, own_key, NULL)
        || !tox_group_peer_get_public_key(app->tox, group_number, peer_id, peer_key, NULL))
    {
        return false;
    }

    FILE *file = fopen(path, "rb");

    if (file == NULL)
    {
        return false;
    }

    long size = -1;

    if (fseek(file, 0, SEEK_END) == 0)
    {
        size = ftell(file);
    }

    make_file_id(own_key, app->sending.file_id);

    if (size < 0
        || !ngcft_offer(app->ft, group_id, own_key, peer_key, app->sending.file_id, 0,
                        (uint64_t)size, (const uint8_t *)filename, strlen(filename)))
    {
        fclose(file);
        return false;
    }

    app->sending.file = file;
    return true;
}

int main(void)
{
    App app;
    memset(&app, 0, sizeof(app));

    /* STEP 3: create Tox and ngcft. */
    app.tox = tox_new(NULL, NULL);
    app.ft = ngcft_new();

    if (app.tox == NULL || app.ft == NULL)
    {
        ngcft_kill(app.ft);

        if (app.tox != NULL)
        {
            tox_kill(app.tox);
        }

        return 1;
    }

    /* STEP 4: set the callbacks. */
    ngcft_set_on_offer_cb(app.ft, on_offer, &app);
    ngcft_set_on_request_cb(app.ft, on_request, &app);
    ngcft_set_on_read_cb(app.ft, on_read, &app);
    ngcft_set_on_write_cb(app.ft, on_write, &app);
    ngcft_set_on_ended_cb(app.ft, on_ended, &app);
    tox_callback_group_custom_private_packet(app.tox, on_private_packet);

    /* ... the normal things of a Tox client: bootstrap, join a group ... */

    bool is_sent = false;

    /* STEP 5: the main loop. Call ngcft_iterate() right after tox_iterate(). */
    while (true)
    {
        tox_iterate(app.tox, &app);
        ngcft_iterate(app.ft, app.tox);

        /* Send a file to the peer 1 in group 0, as soon as it is there. */
        if (!is_sent)
        {
            is_sent = send_file(&app, 0, 1, "example_ngcft.c", "example_ngcft.c");
        }

        struct timespec pause = { 0, 20 * 1000000L };   /* 20 ms */
        nanosleep(&pause, NULL);
    }

    /* STEP 6: the end. This example never comes here. */
    ngcft_kill(app.ft);
    tox_kill(app.tox);
    return 0;
}
