// WebSocket client/server builtins for Hemlock (extracted from websockets.c)

#include "websockets_internal.h"
#include <stdatomic.h>

#ifndef HAVE_LIBWEBSOCKETS
#  define HAVE_LIBWEBSOCKETS 0
#endif

#if HAVE_LIBWEBSOCKETS

#include <libwebsockets.h>
#include <pthread.h>

// ========== WEBSOCKET SUPPORT ==========
//
// Threads. Every connection (and every server) has an lws service thread, and
// lws allows exactly one thing from any other thread: lws_cancel_service().
// So the script thread never writes to a socket. send() copies the message
// into the connection's send queue and wakes the service thread, which writes
// it from the WRITEABLE callback; the service thread fills the receive queue
// and recv() takes from it. Both queues are guarded by ws_queue_mutex.

typedef struct ws_message {
    unsigned char *data;   /* send queue: LWS_PRE bytes of headroom, then the payload */
    size_t len;
    int is_binary;
    struct ws_message *next;
} ws_message_t;

typedef struct ws_connection {
    struct lws_context *context;
    struct lws *wsi;
    ws_message_t *msg_queue_head;   /* received, waiting for recv() */
    ws_message_t *msg_queue_tail;
    size_t recv_bytes;
    ws_message_t *send_head;        /* sent, waiting for the service thread */
    ws_message_t *send_tail;
    size_t send_bytes;
    unsigned char *rx_buf;          /* service thread only: a message still arriving */
    size_t rx_len;
    size_t rx_cap;
    int rx_binary;
    _Atomic int closed;
    _Atomic int failed;
    _Atomic int established;
    pthread_t service_thread;
    _Atomic int shutdown;
    _Atomic int closing;          /* ensures close_once runs at most once */
    int has_own_thread;
    int owns_memory;
    _Atomic int close_requested; /* server side: close() called, lws not told yet */
    int close_timer_set;         /* service thread only: the flush-then-close deadline is armed */
    /* Reference count. Client connections start at 1 (the WebSocketHandle);
     * server connections start at 2 (the lws session + the accept() handle).
     * Whoever drops the last reference frees the struct, so a handle that
     * outlives the session or concurrent recv/send calls never UAF. */
    _Atomic int refs;
    int session_gone;             /* lws has destroyed the wsi */
    int pending;                  /* in the server's accept queue */
    struct ws_connection *pending_next;
} ws_connection_t;

static pthread_mutex_t ws_queue_mutex = PTHREAD_MUTEX_INITIALIZER;

// How long close() lets queued sends go out first
#define WS_CLOSE_FLUSH_S 5      /* server side, seconds */
#define WS_CLIENT_DRAIN_MS 1000 /* client side, milliseconds */

static void ws_free_messages(ws_message_t *msg) {
    while (msg) {
        ws_message_t *next = msg->next;
        if (msg->data) free(msg->data);
        free(msg);
        msg = next;
    }
}

static void ws_send_clear(ws_connection_t *conn) {
    pthread_mutex_lock(&ws_queue_mutex);
    ws_message_t *msg = conn->send_head;
    conn->send_head = conn->send_tail = NULL;
    conn->send_bytes = 0;
    pthread_mutex_unlock(&ws_queue_mutex);
    ws_free_messages(msg);
}

static int ws_send_empty(ws_connection_t *conn) {
    pthread_mutex_lock(&ws_queue_mutex);
    int empty = conn->send_head == NULL;
    pthread_mutex_unlock(&ws_queue_mutex);
    return empty;
}

// Any thread: queue a message and wake the service thread to write it.
static int ws_enqueue(ws_connection_t *conn, const void *data, size_t len, int binary) {
    if (!conn || len > HML_WS_MAX_MESSAGE - (sizeof(ws_message_t) + LWS_PRE + 1)) return -1;
    ws_message_t *msg = calloc(1, sizeof(*msg));
    if (!msg) return -1;
    msg->data = malloc(LWS_PRE + len + 1);
    if (!msg->data) { free(msg); return -1; }
    if (len > 0) memcpy(msg->data + LWS_PRE, data, len);
    msg->len = len;
    msg->is_binary = binary;
    size_t msg_bytes = len + sizeof(*msg) + LWS_PRE + 1;
    pthread_mutex_lock(&ws_queue_mutex);
    if (conn->closed || conn->close_requested || !conn->context ||
        conn->send_bytes > HML_WS_MAX_MESSAGE - msg_bytes) {
        pthread_mutex_unlock(&ws_queue_mutex);
        free(msg->data); free(msg);
        return -1;
    }
    if (conn->send_tail) conn->send_tail->next = msg;
    else conn->send_head = msg;
    conn->send_tail = msg;
    conn->send_bytes += msg_bytes;
    lws_cancel_service(conn->context);
    pthread_mutex_unlock(&ws_queue_mutex);
    return 0;
}

// Service thread, from a WRITEABLE callback: write one queued message and ask
// for another callback if more are waiting. -1 means drop the connection.
static int ws_flush_one(ws_connection_t *conn, struct lws *wsi) {
    pthread_mutex_lock(&ws_queue_mutex);
    ws_message_t *msg = conn->send_head;
    if (msg) {
        conn->send_head = msg->next;
        if (!conn->send_head) conn->send_tail = NULL;
        conn->send_bytes -= msg->len + sizeof(*msg) + LWS_PRE + 1;
    }
    int more = conn->send_head != NULL;
    pthread_mutex_unlock(&ws_queue_mutex);
    if (!msg) return 0;
    int written = lws_write(wsi, msg->data + LWS_PRE, msg->len,
                            msg->is_binary ? LWS_WRITE_BINARY : LWS_WRITE_TEXT);
    int failed = written < 0 || (size_t)written < msg->len;
    free(msg->data);
    free(msg);
    if (failed) return -1;
    if (more) lws_callback_on_writable(wsi);
    return 0;
}

// Service thread, from a RECEIVE callback. lws hands a message over in pieces
// no bigger than the rx buffer; join them, and queue the message for recv()
// once its last piece is in. -1 means drop the connection.
static int ws_receive(ws_connection_t *conn, struct lws *wsi, const void *in, size_t len) {
    const size_t max_payload = HML_WS_MAX_MESSAGE - sizeof(ws_message_t) - 1;
    unsigned char *payload = NULL;
    size_t payload_len = 0;
    int is_binary = 0;

    if (!conn->rx_buf && lws_is_final_fragment(wsi) && lws_remaining_packet_payload(wsi) == 0) {
        if (len > max_payload) return -1;
        payload = malloc(len + 1);
        if (!payload) return -1;
        if (len > 0) memcpy(payload, in, len);
        payload[len] = '\0';
        payload_len = len;
        is_binary = lws_frame_is_binary(wsi);
    } else {
        if (!conn->rx_buf) conn->rx_binary = lws_frame_is_binary(wsi);
        if (len > max_payload - conn->rx_len) return -1;
        size_t needed = conn->rx_len + len + 1;
        if (needed > conn->rx_cap) {
            size_t new_cap = conn->rx_cap ? conn->rx_cap : 8192;
            while (new_cap < needed && new_cap < max_payload + 1) {
                new_cap = new_cap > (max_payload + 1) / 2
                              ? (max_payload + 1)
                              : new_cap * 2;
            }
            if (new_cap < needed) new_cap = needed;
            unsigned char *grown = realloc(conn->rx_buf, new_cap);
            if (!grown) return -1;
            conn->rx_buf = grown;
            conn->rx_cap = new_cap;
        }
        if (len > 0) memcpy(conn->rx_buf + conn->rx_len, in, len);
        conn->rx_len += len;
        if (!lws_is_final_fragment(wsi) || lws_remaining_packet_payload(wsi) > 0) return 0;

        payload = conn->rx_buf;
        payload[conn->rx_len] = '\0';
        payload_len = conn->rx_len;
        is_binary = conn->rx_binary;
        conn->rx_buf = NULL;
        conn->rx_len = 0;
        conn->rx_cap = 0;
    }

    ws_message_t *msg = malloc(sizeof(ws_message_t));
    if (!msg) {
        free(payload);
        return -1;
    }
    msg->data = payload;
    msg->len = payload_len;
    msg->is_binary = is_binary;
    msg->next = NULL;

    size_t msg_bytes = msg->len + sizeof(*msg) + 1;
    pthread_mutex_lock(&ws_queue_mutex);
    if (conn->closed || conn->recv_bytes > HML_WS_MAX_MESSAGE - msg_bytes) {
        pthread_mutex_unlock(&ws_queue_mutex);
        free(msg->data); free(msg);
        return -1;
    }
    if (conn->msg_queue_tail) conn->msg_queue_tail->next = msg;
    else conn->msg_queue_head = msg;
    conn->msg_queue_tail = msg;
    conn->recv_bytes += msg_bytes;
    pthread_mutex_unlock(&ws_queue_mutex);
    return 0;
}

static void ws_conn_unref(ws_connection_t *conn) {
    if (!conn || atomic_fetch_sub(&conn->refs, 1) != 1) return;
    ws_free_messages(conn->msg_queue_head);
    ws_free_messages(conn->send_head);
    free(conn->rx_buf);
    free(conn);
}

typedef struct ws_server {
    struct lws_context *context;
    ws_connection_t *pending_head;  /* established, waiting for accept(), oldest first */
    ws_connection_t *pending_tail;
    int pending_count;
    int port;
    _Atomic int closed;
    _Atomic int closing;
    pthread_t service_thread;
    _Atomic int shutdown;
    pthread_mutex_t pending_mutex;
} ws_server_t;

// Forward declarations for internal close/destroy functions
static void ws_connection_close_once(ws_connection_t *conn);
static void ws_connection_close(ws_connection_t *conn);
static void ws_server_close_once(ws_server_t *server);
static void ws_server_destroy(ws_server_t *server);

// ========== WEBSOCKET HANDLE OPERATIONS ==========

// Free a WebSocketHandle and its underlying connection
void websocket_free(WebSocketHandle *ws) {
    if (!ws) return;

    if (ws->handle) {
        if (ws->is_server) {
            ws_server_destroy((ws_server_t *)ws->handle);
        } else {
            ws_connection_close((ws_connection_t *)ws->handle);
        }
        ws->handle = NULL;
    }

    if (ws->url) free(ws->url);
    if (ws->host) free(ws->host);
    free(ws);
}

// Get a property from a WebSocket handle
Value get_websocket_property(WebSocketHandle *ws, const char *property, ExecutionContext *ctx) {
    (void)ctx;

    if (strcmp(property, "url") == 0) {
        return ws->url ? val_string(ws->url) : val_null();
    } else if (strcmp(property, "host") == 0) {
        return ws->host ? val_string(ws->host) : val_null();
    } else if (strcmp(property, "port") == 0) {
        return val_i32(ws->port);
    } else if (strcmp(property, "closed") == 0) {
        // Check actual connection state
        if (__atomic_load_n(&ws->closed, __ATOMIC_ACQUIRE)) return val_bool(1);
        if (ws->handle) {
            if (ws->is_server) {
                return val_bool(((ws_server_t *)ws->handle)->closed);
            } else {
                return val_bool(((ws_connection_t *)ws->handle)->closed);
            }
        }
        return val_bool(0);
    }

    return val_null();
}

// Idempotent close of the underlying transport (does not release the caller's
// reference on `conn`, so concurrent tasks holding the same WebSocketHandle
// can finish recv()/send()/is_closed() without touching freed memory).
static void ws_connection_close_once(ws_connection_t *conn) {
    if (!conn || atomic_exchange(&conn->closing, 1) != 0) return;

    /* A server-side connection belongs to the server's lws context, which only
     * its service thread may touch. Ask that thread to close it: the wake-up
     * arrives as LWS_CALLBACK_EVENT_WAIT_CANCELLED, which requests a writeable
     * callback, and that one writes what is still queued and then returns -1,
     * which sends the close frame. */
    if (!conn->has_own_thread) {
        pthread_mutex_lock(&ws_queue_mutex);
        int live = conn->wsi && !conn->closed && conn->context != NULL;
        if (live) conn->close_requested = 1;
        conn->closed = 1;
        if (live) {
            lws_cancel_service(conn->context);
        }
        pthread_mutex_unlock(&ws_queue_mutex);
        return;
    }

    /* What was sent before close() still goes out, as it did when send()
     * wrote directly. */
    conn->close_requested = 1;
    if (conn->established && !conn->closed && !conn->failed) {
        for (int waited = 0; waited < WS_CLIENT_DRAIN_MS && !conn->closed && !ws_send_empty(conn); waited++) {
            if (conn->context) lws_cancel_service(conn->context);
            usleep(1000);
        }
    }

    // Wake the service thread so it re-checks `shutdown`. Its loop is
    // `while (!shutdown) lws_service(ctx, 50)`, and that timeout argument has
    // been ignored since lws 3.2 -- under the libuv event loop lws_service()
    // blocks until something happens, so setting the flag alone never gets
    // noticed and the join below waits forever. lws_cancel_service() is the
    // documented way to interrupt it from another thread.
    pthread_mutex_lock(&ws_queue_mutex);
    conn->closed = 1;
    conn->shutdown = 1;
    struct lws_context *ctx = conn->context;
    if (ctx) {
        lws_cancel_service(ctx);
    }
    pthread_mutex_unlock(&ws_queue_mutex);
    pthread_join(conn->service_thread, NULL);

    // Clear conn->context and detach received queue under ws_queue_mutex
    // before destroying the lws context so any concurrent send()/recv()
    // cannot invoke lws_cancel_service() on a destroyed context.
    pthread_mutex_lock(&ws_queue_mutex);
    conn->context = NULL;
    ws_message_t *received = conn->msg_queue_head;
    conn->msg_queue_head = NULL; /* recv may still look at the queue */
    conn->msg_queue_tail = NULL;
    conn->recv_bytes = 0;
    pthread_mutex_unlock(&ws_queue_mutex);
    ws_free_messages(received);
    ws_send_clear(conn);
    free(conn->rx_buf);
    conn->rx_buf = NULL;
    conn->rx_len = 0;
    conn->rx_cap = 0;

    if (ctx) {
        lws_context_destroy_locked(ctx);
    }
}

// Close the connection and release the handle's reference.
static void ws_connection_close(ws_connection_t *conn) {
    if (!conn) return;
    ws_connection_close_once(conn);
    ws_conn_unref(conn);
}

// Idempotent shutdown of a WebSocket server (stops service thread and
// destroys the lws context, while keeping `server` and `pending_mutex` valid
// until ws_server_destroy() runs on final WebSocketHandle release).
static void ws_server_close_once(ws_server_t *server) {
    if (!server || atomic_exchange(&server->closing, 1) != 0) return;

    // Signal shutdown - accept() checks this flag before each iteration
    server->closed = 1;
    server->shutdown = 1;

    // Wake the service thread so it re-checks `shutdown` -- see the note in
    // ws_connection_close_once. Without this the join below never returns and
    // the whole process hangs after its last statement, which is what made a
    // program that spawn()s a task holding a server fail to exit.
    struct lws_context *ctx = server->context;
    if (ctx) {
        lws_cancel_service(ctx);
    }

    pthread_join(server->service_thread, NULL);
    // Destroying the context closes every live session, and those close
    // callbacks take pending_mutex, so the mutex outlives the context.
    if (ctx) {
        server->context = NULL;
        lws_context_destroy_locked(ctx);
    }
}

static void ws_server_destroy(ws_server_t *server) {
    if (!server) return;
    ws_server_close_once(server);
    pthread_mutex_destroy(&server->pending_mutex);
    free(server);
}

// Service thread for WebSocket clients
static void* ws_service_thread(void *arg) {
    ws_connection_t *conn = (ws_connection_t *)arg;
    while (!conn->shutdown) {
        lws_service(conn->context, 50);
    }
    return NULL;
}

// Service thread for WebSocket servers
static void* ws_server_service_thread(void *arg) {
    ws_server_t *server = (ws_server_t *)arg;
    while (!server->shutdown) {
        lws_service(server->context, 50);
    }
    return NULL;
}

// WebSocket callback (client)
static int ws_callback(struct lws *wsi, enum lws_callback_reasons reason,
                       void *user, void *in, size_t len) {
    ws_connection_t *conn = (ws_connection_t *)user;

    switch (reason) {
        case LWS_CALLBACK_EVENT_WAIT_CANCELLED:
            /* lws_cancel_service() from send() or close(): something may be
             * queued, so ask for a CLIENT_WRITEABLE */
            lws_callback_on_writable_all_protocol(lws_get_context(wsi), lws_get_protocol(wsi));
            break;

        case LWS_CALLBACK_CLIENT_ESTABLISHED:
            if (conn) {
                conn->wsi = wsi;
                conn->established = 1;
            }
            break;

        case LWS_CALLBACK_CLIENT_RECEIVE:
            if (conn && ws_receive(conn, wsi, in, len) < 0) return -1;
            break;

        case LWS_CALLBACK_CLIENT_WRITEABLE:
            if (conn && ws_flush_one(conn, wsi) < 0) return -1;
            break;

        case LWS_CALLBACK_CLIENT_CLOSED: /* how lws reports a client connection closing */
        case LWS_CALLBACK_CLOSED:
            if (conn) {
                pthread_mutex_lock(&ws_queue_mutex);
                conn->closed = 1;
                pthread_mutex_unlock(&ws_queue_mutex);
            }
            break;

        case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
            if (conn) {
                pthread_mutex_lock(&ws_queue_mutex);
                conn->failed = 1;
                conn->closed = 1;
                pthread_mutex_unlock(&ws_queue_mutex);
            }
            break;

        default:
            break;
    }

    return 0;
}

// WebSocket server callback
static int ws_server_callback(struct lws *wsi, enum lws_callback_reasons reason,
                              void *user, void *in, size_t len) {
    ws_server_t *server = (ws_server_t *)lws_context_user(lws_get_context(wsi));
    // The per-session user data is a pointer slot (lws zeroes it before
    // ESTABLISHED and frees it with the wsi); the connection itself is heap
    // allocated and reference counted so the accept() handle can outlive the
    // session.
    ws_connection_t *conn = user ? *(ws_connection_t **)user : NULL;

    switch (reason) {
        case LWS_CALLBACK_EVENT_WAIT_CANCELLED:
            /* lws_cancel_service() from another thread: a connection may
             * have something queued or have been closed; let each check in
             * SERVER_WRITEABLE */
            lws_callback_on_writable_all_protocol(lws_get_context(wsi), lws_get_protocol(wsi));
            break;

        case LWS_CALLBACK_ESTABLISHED: {
            if (!user || !server) break;
            conn = calloc(1, sizeof(ws_connection_t));
            if (!conn) return -1;  /* refuse the connection */
            conn->wsi = wsi;
            conn->context = lws_get_context(wsi);
            conn->shutdown = 0;
            conn->has_own_thread = 0;
            conn->owns_memory = 1;
            /* Queue it for accept(); connections that arrive together all
             * wait their turn. */
            pthread_mutex_lock(&server->pending_mutex);
            int queued = server->pending_count < HML_WS_MAX_PENDING;
            if (queued) {
                atomic_store(&conn->refs, 2);  /* the session + the accept() handle */
                conn->pending = 1;
                if (server->pending_tail) server->pending_tail->pending_next = conn;
                else server->pending_head = conn;
                server->pending_tail = conn;
                server->pending_count++;
            }
            pthread_mutex_unlock(&server->pending_mutex);
            if (!queued) {
                free(conn);
                return -1;  /* nobody is accepting: refuse it */
            }
            *(ws_connection_t **)user = conn;
            break;
        }

        case LWS_CALLBACK_RECEIVE:
            if (conn && ws_receive(conn, wsi, in, len) < 0) return -1;
            break;

        case LWS_CALLBACK_SERVER_WRITEABLE:
            if (!conn) break;
            if (conn->close_requested && !conn->close_timer_set) {
                /* What was sent before close() still goes out first, within a deadline. */
                conn->close_timer_set = 1;
                lws_set_timeout(wsi, PENDING_TIMEOUT_CLOSE_SEND, WS_CLOSE_FLUSH_S);
            }
            if (ws_flush_one(conn, wsi) < 0) return -1;
            if (conn->close_requested && ws_send_empty(conn)) {
                conn->close_requested = 0;
                lws_close_reason(wsi, LWS_CLOSE_STATUS_NORMAL, NULL, 0);
                return -1; /* lws sends the close frame and drops the connection */
            }
            if (conn->close_requested) lws_callback_on_writable(wsi);
            break;

        case LWS_CALLBACK_CLOSED:
        case LWS_CALLBACK_WSI_DESTROY:
            /* Both fire for a dying session (and one of them when the server
             * context is destroyed); release the session's reference once. */
            if (conn && !conn->session_gone) {
                conn->session_gone = 1;
                pthread_mutex_lock(&ws_queue_mutex);
                conn->closed = 1;
                conn->wsi = NULL;
                conn->context = NULL;
                pthread_mutex_unlock(&ws_queue_mutex);
                ws_send_clear(conn);
                free(conn->rx_buf);
                conn->rx_buf = NULL;
                conn->rx_len = 0;
                conn->rx_cap = 0;
                *(ws_connection_t **)user = NULL;
                int was_pending = 0;
                if (server) {
                    pthread_mutex_lock(&server->pending_mutex);
                    if (conn->pending) {
                        ws_connection_t **pp = &server->pending_head, *prev = NULL;
                        while (*pp && *pp != conn) { prev = *pp; pp = &(*pp)->pending_next; }
                        if (*pp) {
                            *pp = conn->pending_next;
                            if (server->pending_tail == conn) server->pending_tail = prev;
                            server->pending_count--;
                        }
                        conn->pending = 0;
                        conn->pending_next = NULL;
                        was_pending = 1;
                    }
                    pthread_mutex_unlock(&server->pending_mutex);
                }
                if (was_pending) ws_conn_unref(conn);  /* the accept() reference nobody took */
                ws_conn_unref(conn);                   /* the session's reference */
            }
            break;

        default:
            break;
    }

    return 0;
}

// __lws_ws_connect(url: string): ptr
Value builtin_lws_ws_connect(Value *args, int num_args, ExecutionContext *ctx) {
    // SANDBOX: Check if network is allowed
    if (sandbox_is_restricted(ctx, HML_SANDBOX_RESTRICT_NETWORK)) {
        sandbox_error(ctx, "WebSocket connections");
        return val_null();
    }

    lws_init_logging();

    if (num_args != 1) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_connect() expects 1 argument");
        return val_null();
    }

    if (args[0].type != VAL_STRING) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_connect() expects string URL");
        return val_null();
    }

    const char *url = args[0].as.as_string->data;
    char host[256], path[512];
    int port, ssl = 0;

    // SECURITY: Use safe string initialization instead of strcpy
    path[0] = '/';
    path[1] = '\0';

    if (strncmp(url, "wss://", 6) == 0) {
        ssl = 1;
        port = 443;
        const char *rest = url + 6;
        const char *slash = strchr(rest, '/');
        const char *colon = strchr(rest, ':');

        if (colon && (!slash || colon < slash)) {
            size_t host_len = colon - rest;
            if (host_len >= 256) {
                ctx->exception_state.is_throwing = 1;
                ctx->exception_state.exception_value = val_string("Host name too long");
                return val_null();
            }
            strncpy(host, rest, host_len);
            host[host_len] = '\0';
            port = (int)strtol(colon + 1, NULL, 10);
            if (slash) {
                strncpy(path, slash, 511);
                path[511] = '\0';
            }
        } else if (slash) {
            size_t host_len = slash - rest;
            if (host_len >= 256) {
                ctx->exception_state.is_throwing = 1;
                ctx->exception_state.exception_value = val_string("Host name too long");
                return val_null();
            }
            strncpy(host, rest, host_len);
            host[host_len] = '\0';
            strncpy(path, slash, 511);
            path[511] = '\0';
        } else {
            strncpy(host, rest, 255);
            host[255] = '\0';
        }
    } else if (strncmp(url, "ws://", 5) == 0) {
        port = 80;
        const char *rest = url + 5;
        const char *slash = strchr(rest, '/');
        const char *colon = strchr(rest, ':');

        if (colon && (!slash || colon < slash)) {
            size_t host_len = colon - rest;
            if (host_len >= 256) {
                ctx->exception_state.is_throwing = 1;
                ctx->exception_state.exception_value = val_string("Host name too long");
                return val_null();
            }
            strncpy(host, rest, host_len);
            host[host_len] = '\0';
            port = (int)strtol(colon + 1, NULL, 10);
            if (slash) {
                strncpy(path, slash, 511);
                path[511] = '\0';
            }
        } else if (slash) {
            size_t host_len = slash - rest;
            if (host_len >= 256) {
                ctx->exception_state.is_throwing = 1;
                ctx->exception_state.exception_value = val_string("Host name too long");
                return val_null();
            }
            strncpy(host, rest, host_len);
            host[host_len] = '\0';
            strncpy(path, slash, 511);
            path[511] = '\0';
        } else {
            strncpy(host, rest, 255);
            host[255] = '\0';
        }
    } else {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("Invalid WebSocket URL (must start with ws:// or wss://)");
        return val_null();
    }

    ws_connection_t *conn = calloc(1, sizeof(ws_connection_t));
    if (!conn) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("Failed to allocate connection");
        return val_null();
    }
    conn->owns_memory = 1;
    atomic_store(&conn->refs, 1);

    struct lws_context_creation_info info;
    memset(&info, 0, sizeof(info));
    info.options = LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
    info.port = CONTEXT_PORT_NO_LISTEN;

    static const struct lws_protocols ws_protocols[] = {
        { "ws", ws_callback, 0, 4096, 0, NULL, 0 },
        { NULL, NULL, 0, 0, 0, NULL, 0 }
    };
    info.protocols = ws_protocols;

    conn->context = lws_create_context_locked(&info);
    if (!conn->context) {
        free(conn);
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string(lws_context_error_message());
        return val_null();
    }

    struct lws_client_connect_info connect_info;
    memset(&connect_info, 0, sizeof(connect_info));
    connect_info.context = conn->context;
    connect_info.address = host;
    connect_info.port = port;
    connect_info.path = path;
    connect_info.host = host;
    connect_info.origin = host;
    connect_info.protocol = ws_protocols[0].name;
    connect_info.userdata = conn;
    connect_info.pwsi = &conn->wsi;

    if (ssl) {
        // SECURITY: Enable SSL with proper certificate validation
        // Removed LCCSCF_ALLOW_SELFSIGNED and LCCSCF_SKIP_SERVER_CERT_HOSTNAME_CHECK
        // to prevent MITM attacks
        connect_info.ssl_connection = LCCSCF_USE_SSL;
    }

    if (!lws_client_connect_via_info(&connect_info)) {
        lws_context_destroy_locked(conn->context);
        free(conn);
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("Failed to connect");
        return val_null();
    }

    // Wait for connection (timeout 10 seconds).
    //
    // Paced with usleep, like ws_server_accept below, rather than by counting
    // lws_service() calls: lws_service()'s timeout argument has been ignored
    // since lws 3.2, and under the libuv event loop (what MSYS2's lws 4.5 is
    // built with) it can return immediately. Counting 100 iterations of it was
    // therefore not a 10-second timeout but a busy-spin that could expire in
    // microseconds — losing the race on the first, coldest connect in a
    // process while every later one succeeded.
    int wait_ms = HML_WS_CONNECT_TIMEOUT_MS;
    while (wait_ms > 0 && !conn->closed && !conn->failed && !conn->established) {
        lws_service(conn->context, 0);
        usleep(HML_WS_CONNECT_POLL_US);
        wait_ms -= HML_WS_CONNECT_POLL_US / 1000;
    }

    if (conn->failed || conn->closed || !conn->established) {
        lws_context_destroy_locked(conn->context);
        free(conn);
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("WebSocket connection failed or timed out");
        return val_null();
    }

    // Start service thread
    conn->shutdown = 0;
    conn->has_own_thread = 1;
    pthread_attr_t conn_attr;
    pthread_attr_init(&conn_attr);
    pthread_attr_setstacksize(&conn_attr, HML_THREAD_STACK_SIZE);
    int conn_rc = pthread_create(&conn->service_thread, &conn_attr, ws_service_thread, conn);
    pthread_attr_destroy(&conn_attr);
    if (conn_rc != 0) {
        lws_context_destroy_locked(conn->context);
        free(conn);
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("Failed to create service thread");
        return val_null();
    }

    // Create WebSocketHandle wrapper
    WebSocketHandle *ws = calloc(1, sizeof(WebSocketHandle));
    if (!ws) {
        ws_connection_close(conn);
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("Failed to allocate WebSocket handle");
        return val_null();
    }
    ws->handle = conn;
    ws->url = strdup(url);
    if (!ws->url) {
        ws_connection_close(conn);
        free(ws);
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("Failed to allocate WebSocket URL");
        return val_null();
    }
    ws->host = NULL;
    ws->port = port;
    ws->closed = 0;
    ws->is_server = 0;
    ws->ref_count = 1;

    return val_websocket(ws);
}

// __lws_ws_send_text(conn: websocket, text: string): i32
Value builtin_lws_ws_send_text(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 2) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_send_text() expects 2 arguments");
        return val_null();
    }

    if (args[1].type != VAL_STRING) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_send_text() expects string as second argument");
        return val_null();
    }

    ws_connection_t *conn = NULL;
    if (args[0].type == VAL_WEBSOCKET) {
        WebSocketHandle *ws = args[0].as.as_websocket;
        if (!ws || __atomic_load_n(&ws->closed, __ATOMIC_ACQUIRE)) return val_i32(-1);
        conn = (ws_connection_t *)ws->handle;
    } else if (args[0].type == VAL_PTR) {
        conn = (ws_connection_t *)args[0].as.as_ptr;
    } else {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_send_text() expects websocket or ptr");
        return val_null();
    }

    if (!conn || conn->closed) {
        return val_i32(-1);
    }

    const char *text = args[1].as.as_string->data;
    return val_i32(ws_enqueue(conn, text, strlen(text), 0));
}

// __lws_ws_send_binary(conn: websocket, data: buffer): i32
// Sends binary data over a WebSocket connection
Value builtin_lws_ws_send_binary(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 2) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_send_binary() expects 2 arguments");
        return val_null();
    }

    if (args[1].type != VAL_BUFFER) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_send_binary() expects buffer as second argument");
        return val_null();
    }

    ws_connection_t *conn = NULL;
    if (args[0].type == VAL_WEBSOCKET) {
        WebSocketHandle *ws = args[0].as.as_websocket;
        if (!ws || __atomic_load_n(&ws->closed, __ATOMIC_ACQUIRE)) return val_i32(-1);
        conn = (ws_connection_t *)ws->handle;
    } else if (args[0].type == VAL_PTR) {
        conn = (ws_connection_t *)args[0].as.as_ptr;
    } else {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_send_binary() expects websocket or ptr");
        return val_null();
    }

    if (!conn || conn->closed) {
        return val_i32(-1);
    }

    Buffer *buffer = args[1].as.as_buffer;
    return val_i32(ws_enqueue(conn, buffer->data, buffer->length, 1));
}

// __lws_ws_recv(conn: websocket, timeout_ms: i32): ptr
Value builtin_lws_ws_recv(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 2) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_recv() expects 2 arguments");
        return val_null();
    }

    ws_connection_t *conn = NULL;
    if (args[0].type == VAL_WEBSOCKET) {
        WebSocketHandle *ws = args[0].as.as_websocket;
        if (!ws || __atomic_load_n(&ws->closed, __ATOMIC_ACQUIRE)) return val_null();
        conn = (ws_connection_t *)ws->handle;
    } else if (args[0].type == VAL_PTR) {
        conn = (ws_connection_t *)args[0].as.as_ptr;
    } else {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_recv() expects websocket or ptr as first argument");
        return val_null();
    }
    if (!conn) {
        return val_null();
    }

    int timeout_ms = value_to_int(args[1]);
    int iterations = timeout_ms > 0 ? (timeout_ms / 10) : -1;

    while (iterations != 0) {
        pthread_mutex_lock(&ws_queue_mutex);
        ws_message_t *msg = conn->msg_queue_head;
        if (msg) {
            conn->msg_queue_head = msg->next;
            if (!conn->msg_queue_head) {
                conn->msg_queue_tail = NULL;
            }
            conn->recv_bytes -= msg->len + sizeof(*msg) + 1;
            msg->next = NULL;
        }
        /* a closed connection still delivers what it received first */
        int closed = conn->closed;
        pthread_mutex_unlock(&ws_queue_mutex);
        if (msg) return val_ptr(msg);
        if (closed) return val_null();

        usleep(10000);  // 10ms sleep
        if (iterations > 0) iterations--;
    }

    return val_null();
}

// __lws_msg_type(msg: ptr): i32
Value builtin_lws_msg_type(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 1) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_msg_type() expects 1 argument");
        return val_null();
    }

    if (args[0].type != VAL_PTR) {
        return val_i32(0);
    }

    ws_message_t *msg = (ws_message_t *)args[0].as.as_ptr;
    if (!msg) {
        return val_i32(0);
    }

    return val_i32(msg->is_binary ? 2 : 1);
}

// __lws_msg_text(msg: ptr): string
Value builtin_lws_msg_text(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 1) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_msg_text() expects 1 argument");
        return val_null();
    }

    if (args[0].type != VAL_PTR) {
        return val_string("");
    }

    ws_message_t *msg = (ws_message_t *)args[0].as.as_ptr;
    if (!msg || !msg->data) {
        return val_string("");
    }

    return val_string((const char *)msg->data);
}

// __lws_msg_len(msg: ptr): i32
Value builtin_lws_msg_len(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 1) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_msg_len() expects 1 argument");
        return val_null();
    }

    if (args[0].type != VAL_PTR) {
        return val_i32(0);
    }

    ws_message_t *msg = (ws_message_t *)args[0].as.as_ptr;
    if (!msg) {
        return val_i32(0);
    }

    return val_i32((int32_t)msg->len);
}

// __lws_msg_binary(msg: ptr): buffer
// Returns the binary data from a WebSocket message as a buffer
Value builtin_lws_msg_binary(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 1) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_msg_binary() expects 1 argument");
        return val_null();
    }

    if (args[0].type != VAL_PTR) {
        return val_buffer(1);  // Return empty 1-byte buffer for safety
    }

    ws_message_t *msg = (ws_message_t *)args[0].as.as_ptr;
    if (!msg || !msg->data || msg->len == 0) {
        return val_buffer(1);  // Return empty 1-byte buffer for safety
    }

    Value buf_val = val_buffer((int)msg->len);
    if (buf_val.type == VAL_NULL) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_msg_binary() failed to allocate buffer");
        return val_null();
    }
    memcpy(buf_val.as.as_buffer->data, msg->data, msg->len);
    return buf_val;
}

// __lws_msg_free(msg: ptr): null
Value builtin_lws_msg_free(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 1) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_msg_free() expects 1 argument");
        return val_null();
    }

    if (args[0].type != VAL_PTR) {
        return val_null();
    }

    ws_message_t *msg = (ws_message_t *)args[0].as.as_ptr;
    if (msg) {
        if (msg->data) free(msg->data);
        free(msg);
    }

    return val_null();
}

// __lws_ws_close(conn: websocket): null
Value builtin_lws_ws_close(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 1) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_close() expects 1 argument");
        return val_null();
    }

    if (args[0].type == VAL_WEBSOCKET) {
        WebSocketHandle *ws = args[0].as.as_websocket;
        if (ws && ws->handle) {
            __atomic_store_n(&ws->closed, 1, __ATOMIC_RELEASE);
            ws_connection_close_once((ws_connection_t *)ws->handle);
        }
    } else if (args[0].type == VAL_PTR) {
        ws_connection_t *conn = (ws_connection_t *)args[0].as.as_ptr;
        if (conn) {
            ws_connection_close(conn);
        }
    }

    return val_null();
}

// __lws_ws_is_closed(conn: websocket): i32
Value builtin_lws_ws_is_closed(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 1) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_is_closed() expects 1 argument");
        return val_null();
    }

    if (args[0].type == VAL_WEBSOCKET) {
        WebSocketHandle *ws = args[0].as.as_websocket;
        if (!ws) return val_i32(1);
        if (__atomic_load_n(&ws->closed, __ATOMIC_ACQUIRE)) return val_i32(1);
        ws_connection_t *conn = (ws_connection_t *)ws->handle;
        return val_i32(conn ? conn->closed : 1);
    } else if (args[0].type == VAL_PTR) {
        ws_connection_t *conn = (ws_connection_t *)args[0].as.as_ptr;
        return val_i32(conn ? conn->closed : 1);
    }

    return val_i32(1);
}

// __lws_ws_server_create(host: string, port: i32): ptr
Value builtin_lws_ws_server_create(Value *args, int num_args, ExecutionContext *ctx) {
    // SANDBOX: Check if network is allowed
    if (sandbox_is_restricted(ctx, HML_SANDBOX_RESTRICT_NETWORK)) {
        sandbox_error(ctx, "WebSocket server creation");
        return val_null();
    }

    lws_init_logging();

    if (num_args != 2) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_server_create() expects 2 arguments");
        return val_null();
    }

    if (args[0].type != VAL_STRING) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_server_create() expects string host");
        return val_null();
    }

    const char *host = args[0].as.as_string->data;
    int port = value_to_int(args[1]);

    ws_server_t *server = calloc(1, sizeof(ws_server_t));
    if (!server) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("Failed to allocate server");
        return val_null();
    }

    server->port = port;
    pthread_mutex_init(&server->pending_mutex, NULL);

    struct lws_context_creation_info info;
    memset(&info, 0, sizeof(info));
    info.port = port;
    info.iface = host;
    info.user = server;
    info.options = LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT | LWS_SERVER_OPTION_ALLOW_LISTEN_SHARE;

    static const struct lws_protocols server_protocols[] = {
        { "ws", ws_server_callback, sizeof(ws_connection_t *), 4096, 0, NULL, 0 },
        { NULL, NULL, 0, 0, 0, NULL, 0 }
    };
    info.protocols = server_protocols;

    server->context = lws_create_context_locked(&info);
    if (!server->context) {
        pthread_mutex_destroy(&server->pending_mutex);
        free(server);
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string(lws_context_error_message());
        return val_null();
    }

    server->shutdown = 0;
    pthread_attr_t srv_attr;
    pthread_attr_init(&srv_attr);
    pthread_attr_setstacksize(&srv_attr, HML_THREAD_STACK_SIZE);
    int srv_rc = pthread_create(&server->service_thread, &srv_attr, ws_server_service_thread, server);
    pthread_attr_destroy(&srv_attr);
    if (srv_rc != 0) {
        lws_context_destroy_locked(server->context);
        pthread_mutex_destroy(&server->pending_mutex);
        free(server);
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("Failed to create service thread");
        return val_null();
    }

    // Create WebSocketHandle wrapper for server
    WebSocketHandle *ws = calloc(1, sizeof(WebSocketHandle));
    if (!ws) {
        ws_server_destroy(server);
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("Failed to allocate WebSocket server handle");
        return val_null();
    }
    ws->handle = server;
    ws->url = NULL;
    ws->host = strdup(host);
    if (!ws->host) {
        ws_server_destroy(server);
        free(ws);
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("Failed to allocate WebSocket host string");
        return val_null();
    }
    ws->port = port;
    ws->closed = 0;
    ws->is_server = 1;
    ws->ref_count = 1;

    return val_websocket(ws);
}

// __lws_ws_server_accept(server: websocket, timeout_ms: i32): websocket
Value builtin_lws_ws_server_accept(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 2) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_server_accept() expects 2 arguments");
        return val_null();
    }

    ws_server_t *server = NULL;
    WebSocketHandle *server_ws = NULL;

    if (args[0].type == VAL_WEBSOCKET) {
        server_ws = args[0].as.as_websocket;
        if (!server_ws || __atomic_load_n(&server_ws->closed, __ATOMIC_ACQUIRE) || !server_ws->is_server) {
            return val_null();
        }
        server = (ws_server_t *)server_ws->handle;
    } else if (args[0].type == VAL_PTR) {
        server = (ws_server_t *)args[0].as.as_ptr;
    } else {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_server_accept() expects websocket server");
        return val_null();
    }

    if (!server || server->closed) {
        return val_null();
    }

    int timeout_ms = value_to_int(args[1]);
    int iterations = timeout_ms > 0 ? (timeout_ms / 10) : -1;

    while (iterations != 0) {
        // Check if server was closed before accessing its mutex
        if (server->closed) {
            return val_null();
        }

        pthread_mutex_lock(&server->pending_mutex);
        ws_connection_t *conn = server->pending_head;
        if (conn) {
            server->pending_head = conn->pending_next;
            if (!server->pending_head) server->pending_tail = NULL;
            server->pending_count--;
            conn->pending = 0;
            conn->pending_next = NULL;
        }
        pthread_mutex_unlock(&server->pending_mutex);

        if (conn) {
            // Create WebSocketHandle wrapper for accepted connection
            WebSocketHandle *ws = calloc(1, sizeof(WebSocketHandle));
            if (!ws) {
                ws_connection_close(conn);
                return val_null();
            }
            ws->handle = conn;
            ws->url = NULL;
            ws->host = NULL;
            if (server_ws && server_ws->host) {
                ws->host = strdup(server_ws->host);
                if (!ws->host) {
                    ws_connection_close(conn);
                    free(ws);
                    return val_null();
                }
            }
            ws->port = server ? server->port : 0;
            ws->closed = 0;
            ws->is_server = 0;  // This is a client connection accepted by server
            ws->ref_count = 1;

            return val_websocket(ws);
        }

        // Check again after sleep in case server was closed
        if (server->closed) {
            return val_null();
        }
        usleep(10000);  // 10ms sleep
        if (iterations > 0) iterations--;
    }

    return val_null();
}

// __lws_ws_server_close(server: websocket): null
Value builtin_lws_ws_server_close(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 1) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_server_close() expects 1 argument");
        return val_null();
    }

    if (args[0].type == VAL_WEBSOCKET) {
        WebSocketHandle *ws = args[0].as.as_websocket;
        if (ws && ws->handle && ws->is_server) {
            __atomic_store_n(&ws->closed, 1, __ATOMIC_RELEASE);
            ws_server_close_once((ws_server_t *)ws->handle);
        }
    } else if (args[0].type == VAL_PTR) {
        ws_server_t *server = (ws_server_t *)args[0].as.as_ptr;
        if (server) {
            ws_server_destroy(server);
        }
    }

    return val_null();
}

#else  // !HAVE_LIBWEBSOCKETS

void websocket_free(WebSocketHandle *ws) {
    if (!ws) return;
    if (ws->url) free(ws->url);
    if (ws->host) free(ws->host);
    free(ws);
}

Value get_websocket_property(WebSocketHandle *ws, const char *property, ExecutionContext *ctx) {
    (void)ws; (void)property; (void)ctx;
    return val_null();
}

Value builtin_lws_ws_connect(Value *args, int num_args, ExecutionContext *ctx) {
    (void)args; (void)num_args;
    runtime_error(ctx, "WebSocket support not available (libwebsockets not installed)");
    return val_null();
}

Value builtin_lws_ws_send_text(Value *args, int num_args, ExecutionContext *ctx) {
    (void)args; (void)num_args;
    runtime_error(ctx, "WebSocket support not available (libwebsockets not installed)");
    return val_null();
}

Value builtin_lws_ws_send_binary(Value *args, int num_args, ExecutionContext *ctx) {
    (void)args; (void)num_args;
    runtime_error(ctx, "WebSocket support not available (libwebsockets not installed)");
    return val_null();
}

Value builtin_lws_ws_recv(Value *args, int num_args, ExecutionContext *ctx) {
    (void)args; (void)num_args;
    runtime_error(ctx, "WebSocket support not available (libwebsockets not installed)");
    return val_null();
}

Value builtin_lws_msg_type(Value *args, int num_args, ExecutionContext *ctx) {
    (void)args; (void)num_args;
    runtime_error(ctx, "WebSocket support not available (libwebsockets not installed)");
    return val_null();
}

Value builtin_lws_msg_text(Value *args, int num_args, ExecutionContext *ctx) {
    (void)args; (void)num_args;
    runtime_error(ctx, "WebSocket support not available (libwebsockets not installed)");
    return val_null();
}

Value builtin_lws_msg_len(Value *args, int num_args, ExecutionContext *ctx) {
    (void)args; (void)num_args;
    runtime_error(ctx, "WebSocket support not available (libwebsockets not installed)");
    return val_null();
}

Value builtin_lws_msg_binary(Value *args, int num_args, ExecutionContext *ctx) {
    (void)args; (void)num_args;
    runtime_error(ctx, "WebSocket support not available (libwebsockets not installed)");
    return val_null();
}

Value builtin_lws_msg_free(Value *args, int num_args, ExecutionContext *ctx) {
    (void)args; (void)num_args; (void)ctx;
    return val_null();
}

Value builtin_lws_ws_close(Value *args, int num_args, ExecutionContext *ctx) {
    (void)args; (void)num_args; (void)ctx;
    return val_null();
}

Value builtin_lws_ws_is_closed(Value *args, int num_args, ExecutionContext *ctx) {
    (void)args; (void)num_args; (void)ctx;
    return val_i32(1);
}

Value builtin_lws_ws_server_create(Value *args, int num_args, ExecutionContext *ctx) {
    (void)args; (void)num_args;
    runtime_error(ctx, "WebSocket server not available (libwebsockets not installed)");
    return val_null();
}

Value builtin_lws_ws_server_accept(Value *args, int num_args, ExecutionContext *ctx) {
    (void)args; (void)num_args;
    runtime_error(ctx, "WebSocket server not available (libwebsockets not installed)");
    return val_null();
}

Value builtin_lws_ws_server_close(Value *args, int num_args, ExecutionContext *ctx) {
    (void)args; (void)num_args; (void)ctx;
    return val_null();
}

#endif  // HAVE_LIBWEBSOCKETS
