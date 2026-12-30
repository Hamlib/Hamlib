/* Per-client identity management for rigctld. */
/* Provides thread-safe client ID accessors for per-connection tracking. */

#ifndef RIGCTLD_CLIENT_H
#define RIGCTLD_CLIENT_H

#include <stdio.h>
#include <pthread.h>
#include <time.h>

#define RIGCTLD_AUTH_TIMEOUT_SECONDS 30
#define RIGCTLD_MAX_AUTH_FAILURES 5
/* Bounds how long a write to a client that has stopped reading may block.
 * Replies are sent after the rig lock is released, so the stall costs only
 * that client. Windows: the daemons create non-overlapped sockets through
 * SO_OPENTYPE, on which Winsock ignores SO_SNDTIMEO; there the write blocks
 * until the client reads or disconnects. */
#define RIGCTLD_SEND_TIMEOUT_SECONDS 2

/* One command's reply. rigctl_parse() writes it to `stream` while it holds
 * the rig lock; rigctld_reply_send() delivers it to `client` afterwards.
 * Without open_memstream() (MinGW) `stream` is `client` itself and the
 * reply goes out as it is written. */
struct rigctld_reply
{
    FILE *client;
    FILE *stream;
    char *text;
    size_t length;
    int failed;     /* A part of the reply could not be delivered */
};

struct daemon_client_tracker;

struct rigctld_client_slot
{
    int socket_fd;
    int active;
    int authenticated;
    int auth_deadline_active;
    struct timespec auth_deadline;
};

struct rigctld_client_pool
{
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    pthread_t watchdog_thread;
    struct rigctld_client_slot *slots;
    struct daemon_client_tracker *admission;
    unsigned int active;
    unsigned int limit;
    unsigned int auth_timeout_ms;
    int closing;
    int stopping;
    int watchdog_started;
    int use_monotonic;
    int initialized;
};

typedef void (*rigctld_last_client_cb_t)(void *data);

int rigctld_client_pool_init(struct rigctld_client_pool *pool,
                             struct daemon_client_tracker *admission,
                             unsigned int auth_timeout_ms);
void rigctld_client_pool_stop(struct rigctld_client_pool *pool);
void rigctld_client_pool_destroy(struct rigctld_client_pool *pool);
int rigctld_client_reserve(struct rigctld_client_pool *pool, int socket_fd,
                           int auth_required);
unsigned int rigctld_client_release(struct rigctld_client_pool *pool,
                                    int client_slot);
unsigned int rigctld_client_release_last(struct rigctld_client_pool *pool,
        int client_slot,
        rigctld_last_client_cb_t callback, void *data);
unsigned int rigctld_client_count(struct rigctld_client_pool *pool);
void rigctld_client_set_authenticated(struct rigctld_client_pool *pool,
                                      int client_slot, int authenticated);
void rigctld_client_detach_socket(struct rigctld_client_pool *pool,
                                  int client_slot);
void rigctld_socket_close(int socket_fd);
int rigctld_socket_set_timeouts(int socket_fd, unsigned int receive_seconds,
                                unsigned int send_seconds);

/* Start a reply that will be sent to `client`. -RIG_ENOMEM if the buffer
 * cannot be created. */
int rigctld_reply_open(struct rigctld_reply *reply, FILE *client);

/* Deliver what has been written so far and start the reply's buffer again
 * (`stream` changes): for a command that prompts the client for more input
 * before the reply is complete. Same result as rigctld_reply_send(). */
int rigctld_reply_flush(struct rigctld_reply *reply);

/* Finish the reply and write it to the client; releases the buffer either
 * way. -RIG_EIO when the write failed or timed out: the client has stopped
 * reading, and its later replies could no longer be delivered in order. */
int rigctld_reply_send(struct rigctld_reply *reply);

/* Nonzero when a command's retcode is a hard error that rigctl_parse() did
 * not trace to the request itself (handle_data.request_failed), so closing
 * and reopening the rig may recover it. */
int rigctld_rig_failed(int retcode, int request_failed);

/* Initialize client ID subsystem at startup; later calls do nothing. Until
 * it has run, set does nothing and get returns 0. */
void rigctld_client_id_init(void);

/* Set the calling thread's client ID.  Call once per client thread. */
void rigctld_client_id_set(int client_id);

/* Get the calling thread's client ID.  Returns 0 if not set. */
int  rigctld_client_id_get(void);

#endif /* RIGCTLD_CLIENT_H */
