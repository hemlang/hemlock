// WebSocket client/server builtins for Hemlock (extracted from websockets.c)

#include "websockets_internal.h"
#include <stdatomic.h>

#ifndef HAVE_LIBWEBSOCKETS
#  define HAVE_LIBWEBSOCKETS 0
#endif

#if HAVE_LIBWEBSOCKETS

#include <libwebsockets.h>
#include "ws_core.h"

static const hml_ws_context_ops_t ws_context_ops = {
    lws_create_context_locked, lws_context_destroy_locked, lws_context_error_message
};

static void ws_connection_destroy(hml_ws_connection_t *conn) {
    hml_ws_conn_close(conn);
    hml_ws_conn_unref(conn);
}

static void ws_server_destroy(hml_ws_server_t *server) {
    hml_ws_server_close(server);
    hml_ws_server_unref(server);
}

// ========== WEBSOCKET HANDLE OPERATIONS ==========

// Free a WebSocketHandle and its underlying connection
void websocket_free(WebSocketHandle *ws) {
    if (!ws) return;

    if (ws->handle) {
        if (ws->is_server) {
            ws_server_destroy((hml_ws_server_t *)ws->handle);
        } else {
            ws_connection_destroy((hml_ws_connection_t *)ws->handle);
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
                return val_bool(hml_ws_server_closed(ws->handle));
            } else {
                return val_bool(hml_ws_conn_closed(ws->handle));
            }
        }
        return val_bool(0);
    }

    return val_null();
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

    struct lws_context_creation_info info = {0};
    hml_lws_configure_options(&info, ssl);
    const char *error;
    hml_ws_connection_t *conn = hml_ws_connect(&ws_context_ops, &info, host, port, path, ssl, &error);
    if (!conn) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string(error);
        return val_null();
    }

    // Create WebSocketHandle wrapper
    WebSocketHandle *ws = calloc(1, sizeof(WebSocketHandle));
    if (!ws) {
        ws_connection_destroy(conn);
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("Failed to allocate WebSocket handle");
        return val_null();
    }
    ws->handle = conn;
    ws->url = strdup(url);
    if (!ws->url) {
        ws_connection_destroy(conn);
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

    hml_ws_connection_t *conn = NULL;
    if (args[0].type == VAL_WEBSOCKET) {
        WebSocketHandle *ws = args[0].as.as_websocket;
        if (!ws || ws->is_server || __atomic_load_n(&ws->closed, __ATOMIC_ACQUIRE)) return val_i32(-1);
        conn = (hml_ws_connection_t *)ws->handle;
    } else if (args[0].type == VAL_PTR) {
        conn = (hml_ws_connection_t *)args[0].as.as_ptr;
    } else {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_send_text() expects websocket or ptr");
        return val_null();
    }

    if (!conn) {
        return val_i32(-1);
    }

    const char *text = args[1].as.as_string->data;
    return val_i32(hml_ws_enqueue(conn, text, strlen(text), 0));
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

    hml_ws_connection_t *conn = NULL;
    if (args[0].type == VAL_WEBSOCKET) {
        WebSocketHandle *ws = args[0].as.as_websocket;
        if (!ws || ws->is_server || __atomic_load_n(&ws->closed, __ATOMIC_ACQUIRE)) return val_i32(-1);
        conn = (hml_ws_connection_t *)ws->handle;
    } else if (args[0].type == VAL_PTR) {
        conn = (hml_ws_connection_t *)args[0].as.as_ptr;
    } else {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_send_binary() expects websocket or ptr");
        return val_null();
    }

    if (!conn) {
        return val_i32(-1);
    }

    Buffer *buffer = args[1].as.as_buffer;
    return val_i32(hml_ws_enqueue(conn, buffer->data, buffer->length, 1));
}

// __lws_ws_recv(conn: websocket, timeout_ms: i32): ptr
Value builtin_lws_ws_recv(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 2) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_recv() expects 2 arguments");
        return val_null();
    }

    hml_ws_connection_t *conn = NULL;
    if (args[0].type == VAL_WEBSOCKET) {
        WebSocketHandle *ws = args[0].as.as_websocket;
        if (!ws || ws->is_server || __atomic_load_n(&ws->closed, __ATOMIC_ACQUIRE)) return val_null();
        conn = (hml_ws_connection_t *)ws->handle;
    } else if (args[0].type == VAL_PTR) {
        conn = (hml_ws_connection_t *)args[0].as.as_ptr;
    } else {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_recv() expects websocket or ptr as first argument");
        return val_null();
    }
    if (!conn) {
        return val_null();
    }

    hml_ws_message_t *msg = hml_ws_recv(conn, value_to_int(args[1]));
    return msg ? val_ptr(msg) : val_null();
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

    hml_ws_message_t *msg = (hml_ws_message_t *)args[0].as.as_ptr;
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

    hml_ws_message_t *msg = (hml_ws_message_t *)args[0].as.as_ptr;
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

    hml_ws_message_t *msg = (hml_ws_message_t *)args[0].as.as_ptr;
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
        return val_buffer(0);
    }

    hml_ws_message_t *msg = (hml_ws_message_t *)args[0].as.as_ptr;
    if (!msg || !msg->data || msg->len == 0) {
        return val_buffer(0);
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

    hml_ws_message_free(args[0].as.as_ptr);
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
        if (ws && ws->handle && !ws->is_server) {
            __atomic_store_n(&ws->closed, 1, __ATOMIC_RELEASE);
            hml_ws_conn_close((hml_ws_connection_t *)ws->handle);
        }
    } else if (args[0].type == VAL_PTR) {
        hml_ws_connection_t *conn = (hml_ws_connection_t *)args[0].as.as_ptr;
        if (conn) {
            ws_connection_destroy(conn);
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
        if (!ws || ws->is_server) return val_i32(1);
        if (__atomic_load_n(&ws->closed, __ATOMIC_ACQUIRE)) return val_i32(1);
        hml_ws_connection_t *conn = (hml_ws_connection_t *)ws->handle;
        return val_i32(conn ? hml_ws_conn_closed(conn) : 1);
    } else if (args[0].type == VAL_PTR) {
        hml_ws_connection_t *conn = (hml_ws_connection_t *)args[0].as.as_ptr;
        return val_i32(conn ? hml_ws_conn_closed(conn) : 1);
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

    struct lws_context_creation_info info = {0};
    hml_lws_configure_options(&info, 0);
    info.port = port;
    info.iface = host;
    const char *error;
    hml_ws_server_t *server = hml_ws_listen(&ws_context_ops, &info, &error);
    if (!server) {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string(error);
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

    hml_ws_server_t *server = NULL;
    WebSocketHandle *server_ws = NULL;

    if (args[0].type == VAL_WEBSOCKET) {
        server_ws = args[0].as.as_websocket;
        if (!server_ws || __atomic_load_n(&server_ws->closed, __ATOMIC_ACQUIRE) || !server_ws->is_server) {
            return val_null();
        }
        server = (hml_ws_server_t *)server_ws->handle;
    } else if (args[0].type == VAL_PTR) {
        server = (hml_ws_server_t *)args[0].as.as_ptr;
    } else {
        ctx->exception_state.is_throwing = 1;
        ctx->exception_state.exception_value = val_string("__lws_ws_server_accept() expects websocket server");
        return val_null();
    }

    if (!server) return val_null();
    hml_ws_connection_t *conn = hml_ws_accept(server, value_to_int(args[1]));
    if (!conn) return val_null();

    WebSocketHandle *ws = calloc(1, sizeof(WebSocketHandle));
    if (!ws) {
        ws_connection_destroy(conn);
        return val_null();
    }
    ws->handle = conn;
    if (server_ws && server_ws->host) {
        ws->host = strdup(server_ws->host);
        if (!ws->host) {
            ws_connection_destroy(conn);
            free(ws);
            return val_null();
        }
        ws->port = server_ws->port;
    }
    ws->ref_count = 1;
    return val_websocket(ws);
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
            hml_ws_server_close((hml_ws_server_t *)ws->handle);
        }
    } else if (args[0].type == VAL_PTR) {
        hml_ws_server_t *server = (hml_ws_server_t *)args[0].as.as_ptr;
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
