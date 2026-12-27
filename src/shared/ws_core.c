/*
 * One service thread per client or listening server. Only that thread
 * touches a wsi. Producers copy into a bounded FIFO and wake the service.
 *
 * The only nested lock order is connection -> service. The service takes
 * the dirty list as a whole and releases its lock before touching any
 * connection. The accept queue and backend handle tables are independent.
 * Never join a thread or destroy an lws context under a transport lock:
 * destruction itself runs session callbacks.
 */
#if defined(HML_HAVE_LIBWEBSOCKETS) || (defined(HAVE_LIBWEBSOCKETS) && HAVE_LIBWEBSOCKETS)

#include "ws_core.h"
#include "hemlock_limits.h"

#include <libwebsockets.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define WS_WRITE_BATCH 16
#define WS_CLOSE_FLUSH_S 5
#define WS_CLIENT_DRAIN_MS 1000

/* Accepted handles may outlive the listener. They retain this small shared
 * object, whose context is detached before destruction. */
typedef struct {
    _Atomic int refs;
    pthread_mutex_t mutex;
    struct lws_context *context;
    void (*destroy)(struct lws_context *);
    hml_ws_connection_t *dirty_head;
    pthread_t thread;
    _Atomic int shutdown;
} ws_service_t;

struct hml_ws_connection {
    _Atomic int refs;
    ws_service_t *service;
    int client;
    pthread_mutex_t mutex;
    pthread_cond_t recv_cond;
    clockid_t clock;
    int established;
    int closed;
    int closing;
    hml_ws_message_t *msg_queue_head;
    hml_ws_message_t *msg_queue_tail;
    size_t recv_bytes;
    hml_ws_message_t *send_head;
    hml_ws_message_t *send_tail;
    size_t send_bytes;
    int sending;  /* in lws_write or still buffered by lws */
    int dirty;
    hml_ws_connection_t *dirty_next;

    /* Accept queue, protected by the server mutex. */
    int pending;
    hml_ws_connection_t *pending_next;

    /* Service thread only. */
    struct lws *wsi;
    int close_timer_set;
    unsigned char *rx_buf;
    size_t rx_len;
    size_t rx_cap;
    int rx_binary;
};

struct hml_ws_server {
    _Atomic int refs;
    ws_service_t *service;
    pthread_mutex_t mutex;
    pthread_cond_t accept_cond;
    clockid_t clock;
    int closed;
    hml_ws_connection_t *pending_head;
    hml_ws_connection_t *pending_tail;
    int pending_count;
};

#ifdef __APPLE__
static const char *hml_macos_homebrew_ca_filepath(void) {
    if (access(HEMLOCK_MACOS_OPENSSL_CERT_FILE, R_OK) == 0) {
        return HEMLOCK_MACOS_OPENSSL_CERT_FILE;
    }
    return NULL;
}
#endif

// Configure default lws context options for an HTTP/HTTPS request.
// `ssl` is 1 when the URL scheme is https (full TLS init + CA bundle),
// 0 when it's plain http. The ssl arg is currently advisory — lws sets
// up the default vhost's client SSL_CTX regardless of whether *this*
// request needs TLS, so we have to make that init path succeed even
// for plain-http calls.
//
// LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT must be set only ONCE per
// process. Setting it on every context creation works on Linux but
// is broken on macOS: the second context's lws_context_init_client_ssl
// fails ("Failed to create default vhost") because OpenSSL global
// init/cleanup races between the destroyed first context and the new
// one being built. The vhost teardown then closes file descriptors
// via a shared fd table cleanup, which corrupts an unrelated
// TcpListener fd in another thread — its accept() throws ECONNABORTED,
// then EBADF forever, killing the whole HTTP server in the process.
//
// Gate the flag behind a once-flag so we pay the global init exactly
// once per process. On macOS we additionally point at Homebrew
// openssl@3's cert.pem (system OpenSSL's compile-time default paths
// don't match the Homebrew layout, so lws's CA load fails without
// an explicit filepath).
void hml_lws_configure_options(struct lws_context_creation_info *info, int ssl) {
    (void)ssl;
    static _Atomic int ssl_global_init_done = 0;
    if (atomic_exchange_explicit(&ssl_global_init_done, 1, memory_order_acq_rel) == 0) {
        info->options = LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
    } else {
        info->options = 0;
    }
#ifdef __APPLE__
    if (!info->client_ssl_ca_filepath) {
        const char *p = hml_macos_homebrew_ca_filepath();
        if (p) info->client_ssl_ca_filepath = p;
    }
#endif
}

/* Keep each condition's actual clock, including a runtime fallback if the
 * platform advertises clock selection but refuses CLOCK_MONOTONIC. */
static int ws_cond_init(pthread_cond_t *cond, clockid_t *clock) {
    *clock = CLOCK_REALTIME;
#if !defined(__APPLE__) && defined(CLOCK_MONOTONIC) && defined(_POSIX_CLOCK_SELECTION) && _POSIX_CLOCK_SELECTION >= 0
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) == 0) {
        if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0) {
            *clock = CLOCK_MONOTONIC;
        }
        int rc = pthread_cond_init(cond, &attr);
        pthread_condattr_destroy(&attr);
        return rc;
    }
#endif
    return pthread_cond_init(cond, NULL);
}

static struct timespec ws_deadline(clockid_t clock, int timeout_ms) {
    struct timespec deadline = {0};
    if (timeout_ms > 0) {
        clock_gettime(clock, &deadline);
        deadline.tv_sec += timeout_ms / 1000;
        deadline.tv_nsec += (timeout_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
    }
    return deadline;
}

static int ws_wait(pthread_cond_t *cond, pthread_mutex_t *mutex,
                   int timeout_ms, const struct timespec *deadline) {
    if (timeout_ms < 0) return pthread_cond_wait(cond, mutex) == 0;
    if (timeout_ms == 0) return 0;
    return pthread_cond_timedwait(cond, mutex, deadline) == 0;
}

void hml_ws_message_free(hml_ws_message_t *msg) {
    if (!msg) return;
    free(msg->data);
    free(msg);
}

static void ws_free_queue(hml_ws_message_t *msg) {
    while (msg) {
        hml_ws_message_t *next = msg->next;
        hml_ws_message_free(msg);
        msg = next;
    }
}

static ws_service_t *ws_service_new(void) {
    ws_service_t *service = calloc(1, sizeof(*service));
    if (!service) return NULL;
    if (pthread_mutex_init(&service->mutex, NULL) != 0) {
        free(service);
        return NULL;
    }
    atomic_init(&service->refs, 1);
    return service;
}

static void ws_service_unref(ws_service_t *service) {
    if (atomic_fetch_sub(&service->refs, 1) != 1) return;
    pthread_mutex_destroy(&service->mutex);
    free(service);
}

static hml_ws_connection_t *ws_conn_new(ws_service_t *shared) {
    hml_ws_connection_t *conn = calloc(1, sizeof(*conn));
    if (!conn) return NULL;
    if (pthread_mutex_init(&conn->mutex, NULL) != 0) goto fail;
    if (ws_cond_init(&conn->recv_cond, &conn->clock) != 0) goto fail_mutex;
    atomic_init(&conn->refs, 1);
    if (shared) {
        atomic_fetch_add(&shared->refs, 1);
        conn->service = shared;
    } else {
        conn->client = 1;
        conn->service = ws_service_new();
        if (!conn->service) {
            pthread_cond_destroy(&conn->recv_cond);
            goto fail_mutex;
        }
    }
    return conn;

fail_mutex:
    pthread_mutex_destroy(&conn->mutex);
fail:
    free(conn);
    return NULL;
}

void hml_ws_conn_ref(hml_ws_connection_t *conn) {
    atomic_fetch_add(&conn->refs, 1);
}

void hml_ws_conn_unref(hml_ws_connection_t *conn) {
    if (atomic_fetch_sub(&conn->refs, 1) != 1) return;
    ws_free_queue(conn->msg_queue_head);
    ws_free_queue(conn->send_head);
    free(conn->rx_buf);
    ws_service_unref(conn->service);
    pthread_cond_destroy(&conn->recv_cond);
    pthread_mutex_destroy(&conn->mutex);
    free(conn);
}

void hml_ws_server_ref(hml_ws_server_t *server) {
    atomic_fetch_add(&server->refs, 1);
}

void hml_ws_server_unref(hml_ws_server_t *server) {
    if (atomic_fetch_sub(&server->refs, 1) != 1) return;
    ws_service_unref(server->service);
    pthread_cond_destroy(&server->accept_cond);
    pthread_mutex_destroy(&server->mutex);
    free(server);
}

/* Called with conn->mutex held. Only the first insertion into an empty
 * list needs to wake lws. Each entry pins its connection even if the peer
 * disconnects before EVENT_WAIT_CANCELLED runs. */
static void ws_request_write(hml_ws_connection_t *conn) {
    if (conn->dirty) return;
    ws_service_t *service = conn->service;
    pthread_mutex_lock(&service->mutex);
    if (service->context && !service->shutdown) {
        hml_ws_conn_ref(conn);
        conn->dirty = 1;
        conn->dirty_next = service->dirty_head;
        service->dirty_head = conn;
        if (!conn->dirty_next) lws_cancel_service(service->context);
    }
    pthread_mutex_unlock(&service->mutex);
}

static void ws_service_dirty(ws_service_t *service) {
    pthread_mutex_lock(&service->mutex);
    hml_ws_connection_t *conn = service->dirty_head;
    service->dirty_head = NULL;
    pthread_mutex_unlock(&service->mutex);

    while (conn) {
        pthread_mutex_lock(&conn->mutex);
        hml_ws_connection_t *next = conn->dirty_next;
        conn->dirty_next = NULL;
        conn->dirty = 0;
        int pending = conn->send_head || (!conn->client && conn->closing);
        pthread_mutex_unlock(&conn->mutex);
        if (!service->shutdown && pending && conn->wsi) {
            lws_callback_on_writable(conn->wsi);
        }
        hml_ws_conn_unref(conn);
        conn = next;
    }
}

static void *ws_service_thread(void *arg) {
    ws_service_t *service = arg;
    while (!service->shutdown) lws_service(service->context, 50);
    return NULL;
}

static int ws_service_start(ws_service_t *service) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return -1;
    pthread_attr_setstacksize(&attr, HML_THREAD_STACK_SIZE);
    int rc = pthread_create(&service->thread, &attr, ws_service_thread, service);
    pthread_attr_destroy(&attr);
    return rc;
}

static void ws_service_stop(ws_service_t *service) {
    pthread_mutex_lock(&service->mutex);
    service->shutdown = 1;
    lws_cancel_service(service->context);
    pthread_mutex_unlock(&service->mutex);
    pthread_join(service->thread, NULL);

    pthread_mutex_lock(&service->mutex);
    struct lws_context *context = service->context;
    service->context = NULL;
    pthread_mutex_unlock(&service->mutex);

    ws_service_dirty(service); /* release any entries left at shutdown */
    service->destroy(context);
}

int hml_ws_enqueue(hml_ws_connection_t *conn, const void *data, size_t len, int binary) {
    if (len > HML_WS_MAX_MESSAGE - (sizeof(hml_ws_message_t) + LWS_PRE + 1)) return -1;
    hml_ws_message_t *msg = calloc(1, sizeof(*msg));
    if (!msg) return -1;
    msg->data = malloc(LWS_PRE + len + 1);
    if (!msg->data) { free(msg); return -1; }
    if (len > 0) memcpy(msg->data + LWS_PRE, data, len);
    msg->len = len;
    msg->is_binary = binary;
    size_t msg_bytes = len + sizeof(*msg) + LWS_PRE + 1;

    pthread_mutex_lock(&conn->mutex);
    if (conn->closed || conn->closing || conn->service->shutdown ||
        conn->send_bytes > HML_WS_MAX_MESSAGE - msg_bytes) {
        pthread_mutex_unlock(&conn->mutex);
        hml_ws_message_free(msg);
        return -1;
    }
    if (conn->send_tail) conn->send_tail->next = msg;
    else conn->send_head = msg;
    conn->send_tail = msg;
    conn->send_bytes += msg_bytes;
    /* A nonempty queue already has a wakeup or a WRITEABLE in progress. */
    if (conn->send_head == msg && !conn->sending) ws_request_write(conn);
    pthread_mutex_unlock(&conn->mutex);
    return 0;
}

/* Service thread only. A partially buffered write must return to the
 * event loop before the next frame, even if the socket is writable. */
static int ws_flush(hml_ws_connection_t *conn, struct lws *wsi) {
    pthread_mutex_lock(&conn->mutex);
    conn->sending = 0;  /* lws has drained any partial write */
    for (int i = 0; i < WS_WRITE_BATCH && conn->send_head && !lws_send_pipe_choked(wsi); i++) {
        hml_ws_message_t *msg = conn->send_head;
        conn->send_head = msg->next;
        if (!conn->send_head) conn->send_tail = NULL;
        conn->send_bytes -= msg->len + sizeof(*msg) + LWS_PRE + 1;
        conn->sending = 1;
        pthread_mutex_unlock(&conn->mutex);

        int written = lws_write(wsi, msg->data + LWS_PRE, msg->len,
                                msg->is_binary ? LWS_WRITE_BINARY : LWS_WRITE_TEXT);
        int failed = written < 0 || (size_t)written < msg->len;
        hml_ws_message_free(msg);
        if (failed) return -1;

        pthread_mutex_lock(&conn->mutex);
        conn->sending = lws_partial_buffered(wsi);
        if (conn->sending) break;
    }
    int more = conn->send_head || conn->sending;
    int closing = conn->closing;
    if (conn->client && closing && !more) pthread_cond_broadcast(&conn->recv_cond);
    pthread_mutex_unlock(&conn->mutex);

    if (!conn->client && closing) {
        if (!more) {
            lws_close_reason(wsi, LWS_CLOSE_STATUS_NORMAL, NULL, 0);
            return -1;
        }
        if (!conn->close_timer_set) {
            conn->close_timer_set = 1;
            lws_set_timeout(wsi, PENDING_TIMEOUT_CLOSE_SEND, WS_CLOSE_FLUSH_S);
        }
    }
    if (more) lws_callback_on_writable(wsi);
    return 0;
}

// Service thread, from a RECEIVE callback. lws hands a message over in pieces
// no bigger than the rx buffer; join them, and queue the message for recv()
// once its last piece is in. -1 means drop the connection.
static int ws_receive(hml_ws_connection_t *conn, struct lws *wsi, const void *in, size_t len) {
    const size_t max_payload = HML_WS_MAX_MESSAGE - sizeof(hml_ws_message_t) - 1;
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

    hml_ws_message_t *msg = malloc(sizeof(hml_ws_message_t));
    if (!msg) {
        free(payload);
        return -1;
    }
    msg->data = payload;
    msg->len = payload_len;
    msg->is_binary = is_binary;
    msg->next = NULL;

    size_t msg_bytes = msg->len + sizeof(*msg) + 1;
    pthread_mutex_lock(&conn->mutex);
    if (conn->closing || conn->recv_bytes > HML_WS_MAX_MESSAGE - msg_bytes) {
        int closing = conn->closing;
        pthread_mutex_unlock(&conn->mutex);
        hml_ws_message_free(msg);
        return closing ? 0 : -1;
    }
    if (conn->msg_queue_tail) conn->msg_queue_tail->next = msg;
    else conn->msg_queue_head = msg;
    conn->msg_queue_tail = msg;
    conn->recv_bytes += msg_bytes;
    pthread_cond_signal(&conn->recv_cond);
    pthread_mutex_unlock(&conn->mutex);
    return 0;
}

hml_ws_message_t *hml_ws_recv(hml_ws_connection_t *conn, int timeout_ms) {
    struct timespec deadline = ws_deadline(conn->clock, timeout_ms);
    pthread_mutex_lock(&conn->mutex);
    while (!conn->msg_queue_head && !conn->closed && !conn->closing) {
        if (!ws_wait(&conn->recv_cond, &conn->mutex, timeout_ms, &deadline)) break;
    }
    /* Recheck under the same lock even after timeout or peer close. */
    hml_ws_message_t *msg = conn->msg_queue_head;
    if (msg) {
        conn->msg_queue_head = msg->next;
        if (!conn->msg_queue_head) conn->msg_queue_tail = NULL;
        conn->recv_bytes -= msg->len + sizeof(*msg) + 1;
        msg->next = NULL;
    }
    pthread_mutex_unlock(&conn->mutex);
    return msg;
}

int hml_ws_conn_closed(hml_ws_connection_t *conn) {
    pthread_mutex_lock(&conn->mutex);
    /* recv() and the wrapper's subsequent closed check are separate calls.
     * Don't let the wrapper cache EOF while a final message is readable. */
    int closed = conn->closing || (conn->closed && !conn->msg_queue_head);
    pthread_mutex_unlock(&conn->mutex);
    return closed;
}

void hml_ws_conn_close(hml_ws_connection_t *conn) {
    pthread_mutex_lock(&conn->mutex);
    if (conn->closing) {
        pthread_mutex_unlock(&conn->mutex);
        return;
    }
    conn->closing = 1;
    pthread_cond_broadcast(&conn->recv_cond);
    if (!conn->client) {
        /* The listener's thread flushes this session and sends its close. */
        if (!conn->closed) ws_request_write(conn);
        pthread_mutex_unlock(&conn->mutex);
        return;
    }

    /* Include the last frame already taken off the FIFO by ws_flush. */
    struct timespec deadline = ws_deadline(conn->clock, WS_CLIENT_DRAIN_MS);
    while (!conn->closed && (conn->send_head || conn->sending)) {
        if (pthread_cond_timedwait(&conn->recv_cond, &conn->mutex, &deadline) != 0) break;
    }
    pthread_mutex_unlock(&conn->mutex);
    ws_service_stop(conn->service);
}

/* Service thread, or context destruction after join. Leave received
 * messages intact for the handle to drain after peer close. */
static void ws_disconnected(hml_ws_connection_t *conn) {
    conn->wsi = NULL;
    pthread_mutex_lock(&conn->mutex);
    conn->closed = 1;
    hml_ws_message_t *unsent = conn->send_head;
    conn->send_head = conn->send_tail = NULL;
    conn->send_bytes = 0;
    conn->sending = 0;
    pthread_cond_broadcast(&conn->recv_cond);
    pthread_mutex_unlock(&conn->mutex);
    ws_free_queue(unsent);
    free(conn->rx_buf);
    conn->rx_buf = NULL;
    conn->rx_len = conn->rx_cap = 0;
}

hml_ws_connection_t *hml_ws_accept(hml_ws_server_t *server, int timeout_ms) {
    struct timespec deadline = ws_deadline(server->clock, timeout_ms);
    pthread_mutex_lock(&server->mutex);
    while (!server->pending_head && !server->closed) {
        if (!ws_wait(&server->accept_cond, &server->mutex, timeout_ms, &deadline)) break;
    }
    hml_ws_connection_t *conn = server->pending_head;
    if (conn) {
        server->pending_head = conn->pending_next;
        if (!server->pending_head) server->pending_tail = NULL;
        server->pending_count--;
        conn->pending = 0;
        conn->pending_next = NULL;
    }
    pthread_mutex_unlock(&server->mutex);
    return conn;
}

int hml_ws_server_closed(hml_ws_server_t *server) {
    pthread_mutex_lock(&server->mutex);
    int closed = server->closed;
    pthread_mutex_unlock(&server->mutex);
    return closed;
}

void hml_ws_server_close(hml_ws_server_t *server) {
    pthread_mutex_lock(&server->mutex);
    if (server->closed) {
        pthread_mutex_unlock(&server->mutex);
        return;
    }
    server->closed = 1;
    pthread_cond_broadcast(&server->accept_cond);
    pthread_mutex_unlock(&server->mutex);
    ws_service_stop(server->service);
}

static int ws_client_callback(struct lws *wsi, enum lws_callback_reasons reason,
                              void *user, void *in, size_t len) {
    /* EVENT_WAIT_CANCELLED is per protocol. Its wsi is not the client. */
    hml_ws_connection_t *conn = lws_context_user(lws_get_context(wsi));
    (void)user;
    switch (reason) {
        case LWS_CALLBACK_EVENT_WAIT_CANCELLED:
            ws_service_dirty(conn->service);
            break;
        case LWS_CALLBACK_CLIENT_ESTABLISHED:
            conn->wsi = wsi;
            pthread_mutex_lock(&conn->mutex);
            conn->established = 1;
            pthread_cond_broadcast(&conn->recv_cond);
            pthread_mutex_unlock(&conn->mutex);
            break;
        case LWS_CALLBACK_CLIENT_RECEIVE:
            return ws_receive(conn, wsi, in, len);
        case LWS_CALLBACK_CLIENT_WRITEABLE:
            return ws_flush(conn, wsi);
        case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
        case LWS_CALLBACK_CLIENT_CLOSED:
        case LWS_CALLBACK_CLOSED:
            ws_disconnected(conn);
            break;
        default:
            break;
    }
    return 0;
}

static int ws_established(hml_ws_server_t *server, hml_ws_connection_t **slot, struct lws *wsi) {
    hml_ws_connection_t *conn = ws_conn_new(server->service);
    if (!conn) return -1;
    conn->wsi = wsi;
    pthread_mutex_lock(&server->mutex);
    if (server->closed || server->pending_count >= HML_WS_MAX_PENDING) {
        pthread_mutex_unlock(&server->mutex);
        hml_ws_conn_unref(conn);
        return -1;
    }
    *slot = conn;             /* session reference */
    hml_ws_conn_ref(conn);    /* pending queue, transferred to accept() */
    conn->pending = 1;
    if (server->pending_tail) server->pending_tail->pending_next = conn;
    else server->pending_head = conn;
    server->pending_tail = conn;
    server->pending_count++;
    pthread_cond_signal(&server->accept_cond);
    pthread_mutex_unlock(&server->mutex);
    return 0;
}

static void ws_session_closed(hml_ws_server_t *server, hml_ws_connection_t *conn) {
    pthread_mutex_lock(&server->mutex);
    int pending = conn->pending;
    if (pending) {
        hml_ws_connection_t **link = &server->pending_head, *prev = NULL;
        while (*link != conn) {
            prev = *link;
            link = &prev->pending_next;
        }
        *link = conn->pending_next;
        if (server->pending_tail == conn) server->pending_tail = prev;
        server->pending_count--;
        conn->pending = 0;
        conn->pending_next = NULL;
    }
    pthread_mutex_unlock(&server->mutex);
    ws_disconnected(conn);
    if (pending) hml_ws_conn_unref(conn);
    hml_ws_conn_unref(conn);
}

static int ws_server_callback(struct lws *wsi, enum lws_callback_reasons reason,
                              void *user, void *in, size_t len) {
    hml_ws_server_t *server = lws_context_user(lws_get_context(wsi));
    hml_ws_connection_t **slot = user;
    switch (reason) {
        case LWS_CALLBACK_EVENT_WAIT_CANCELLED:
            ws_service_dirty(server->service);
            break;
        case LWS_CALLBACK_ESTABLISHED:
            return slot ? ws_established(server, slot, wsi) : -1;
        case LWS_CALLBACK_RECEIVE:
            if (slot && *slot) return ws_receive(*slot, wsi, in, len);
            break;
        case LWS_CALLBACK_SERVER_WRITEABLE:
            if (slot && *slot) return ws_flush(*slot, wsi);
            break;
        case LWS_CALLBACK_CLOSED:
        case LWS_CALLBACK_WSI_DESTROY:
            /* Either callback can be the last one during context teardown. */
            if (slot && *slot) {
                hml_ws_connection_t *conn = *slot;
                *slot = NULL;
                ws_session_closed(server, conn);
            }
            break;
        default:
            break;
    }
    return 0;
}

hml_ws_connection_t *hml_ws_connect(const hml_ws_context_ops_t *ops,
                                    struct lws_context_creation_info *info,
                                    const char *host, int port, const char *path,
                                    int ssl, const char **error) {
    static const struct lws_protocols protocols[] = {
        { "ws", ws_client_callback, 0, 4096, 0, NULL, 0 },
        { NULL, NULL, 0, 0, 0, NULL, 0 }
    };
    hml_ws_connection_t *conn = ws_conn_new(NULL);
    if (!conn) {
        *error = "Failed to allocate WebSocket connection";
        return NULL;
    }
    ws_service_t *service = conn->service;
    info->user = conn;
    info->port = CONTEXT_PORT_NO_LISTEN;
    info->protocols = protocols;
    service->destroy = ops->destroy;
    service->context = ops->create(info);
    if (!service->context) {
        *error = ops->error_message();
        hml_ws_conn_unref(conn);
        return NULL;
    }

    struct lws_client_connect_info connect_info = {0};
    connect_info.context = service->context;
    connect_info.address = host;
    connect_info.port = port;
    connect_info.path = path;
    connect_info.host = host;
    connect_info.origin = host;
    connect_info.protocol = protocols[0].name;
    connect_info.userdata = conn;
    if (ssl) connect_info.ssl_connection = LCCSCF_USE_SSL;

    if (!lws_client_connect_via_info(&connect_info)) {
        *error = "Failed to connect WebSocket";
    } else if (ws_service_start(service) != 0) {
        *error = "Failed to create WebSocket service thread";
    } else {
        struct timespec deadline = ws_deadline(conn->clock, HML_WS_CONNECT_TIMEOUT_MS);
        pthread_mutex_lock(&conn->mutex);
        while (!conn->established && !conn->closed) {
            if (pthread_cond_timedwait(&conn->recv_cond, &conn->mutex, &deadline) != 0) break;
        }
        int connected = conn->established && !conn->closed;
        pthread_mutex_unlock(&conn->mutex);
        if (connected) return conn;
        *error = "WebSocket connection failed or timed out";
        ws_service_stop(service);
        hml_ws_conn_unref(conn);
        return NULL;
    }
    ops->destroy(service->context);
    hml_ws_conn_unref(conn);
    return NULL;
}

hml_ws_server_t *hml_ws_listen(const hml_ws_context_ops_t *ops,
                               struct lws_context_creation_info *info, const char **error) {
    static const struct lws_protocols protocols[] = {
        { "ws", ws_server_callback, sizeof(hml_ws_connection_t *), 4096, 0, NULL, 0 },
        { NULL, NULL, 0, 0, 0, NULL, 0 }
    };
    *error = "Failed to allocate WebSocket server";
    hml_ws_server_t *server = calloc(1, sizeof(*server));
    if (!server) return NULL;
    atomic_init(&server->refs, 1);
    if (pthread_mutex_init(&server->mutex, NULL) != 0) goto fail;
    if (ws_cond_init(&server->accept_cond, &server->clock) != 0) goto fail_mutex;
    server->service = ws_service_new();
    if (!server->service) {
        pthread_cond_destroy(&server->accept_cond);
        goto fail_mutex;
    }

    info->user = server;
    info->protocols = protocols;
    info->options |= LWS_SERVER_OPTION_ALLOW_LISTEN_SHARE;
    server->service->destroy = ops->destroy;
    server->service->context = ops->create(info);
    if (!server->service->context) {
        *error = ops->error_message();
        hml_ws_server_unref(server);
        return NULL;
    }
    if (ws_service_start(server->service) != 0) {
        *error = "Failed to create WebSocket server thread";
        ops->destroy(server->service->context);
        hml_ws_server_unref(server);
        return NULL;
    }
    return server;

fail_mutex:
    pthread_mutex_destroy(&server->mutex);
fail:
    free(server);
    return NULL;
}

#else
typedef int hml_ws_core_unused;
#endif /* libwebsockets */
