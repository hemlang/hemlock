/* WebSocket transport shared by the interpreter and compiled runtime. */
#ifndef HEMLOCK_WS_CORE_H
#define HEMLOCK_WS_CORE_H

#include <stddef.h>

struct lws_context;
struct lws_context_creation_info;

typedef struct hml_ws_connection hml_ws_connection_t;
typedef struct hml_ws_server hml_ws_server_t;

typedef struct hml_ws_message {
    unsigned char *data;
    size_t len;
    int is_binary;
    struct hml_ws_message *next;
} hml_ws_message_t;

/* Context creation and destruction share each backend's HTTP lifecycle lock. */
typedef struct {
    struct lws_context *(*create)(const struct lws_context_creation_info *);
    void (*destroy)(struct lws_context *);
    const char *(*error_message)(void);
} hml_ws_context_ops_t;

#define HEMLOCK_MACOS_OPENSSL_CERT_FILE "/opt/homebrew/etc/openssl@3/cert.pem"
void hml_lws_configure_options(struct lws_context_creation_info *info, int ssl);

hml_ws_connection_t *hml_ws_connect(const hml_ws_context_ops_t *ops,
                                    struct lws_context_creation_info *info,
                                    const char *host, int port, const char *path,
                                    int ssl, const char **error);
hml_ws_server_t *hml_ws_listen(const hml_ws_context_ops_t *ops,
                               struct lws_context_creation_info *info, const char **error);

/* Callers hold a reference throughout each operation. Close is idempotent
 * and leaves that reference intact. Only ref() runs inside the handle table. */
void hml_ws_server_ref(hml_ws_server_t *server);
void hml_ws_server_unref(hml_ws_server_t *server);
void hml_ws_server_close(hml_ws_server_t *server);
int hml_ws_server_closed(hml_ws_server_t *server);

void hml_ws_conn_ref(hml_ws_connection_t *conn);
void hml_ws_conn_unref(hml_ws_connection_t *conn);
void hml_ws_conn_close(hml_ws_connection_t *conn);
int hml_ws_conn_closed(hml_ws_connection_t *conn);
int hml_ws_enqueue(hml_ws_connection_t *conn, const void *data, size_t len, int binary);

/* Negative timeouts wait indefinitely. Zero polls. The caller owns the
 * returned connection reference or message, including its payload. */
hml_ws_connection_t *hml_ws_accept(hml_ws_server_t *server, int timeout_ms);
hml_ws_message_t *hml_ws_recv(hml_ws_connection_t *conn, int timeout_ms);
void hml_ws_message_free(hml_ws_message_t *msg);

#endif
