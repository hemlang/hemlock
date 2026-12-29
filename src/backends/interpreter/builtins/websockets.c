// libwebsockets builtins for Hemlock
// Shared handle helpers and initialization.
// HTTP, streaming HTTP, and WebSocket code split into:
//   websockets_http.c, websockets_stream.c, websockets_ws.c

// _DEFAULT_SOURCE is now defined globally in Makefile for usleep() and similar

#include "internal.h"
#include "websockets_internal.h"
#include <stdatomic.h>

// ========== WEBSOCKET HANDLE HELPERS ==========

Value val_websocket(WebSocketHandle *ws) {
    Value val;
    val.type = VAL_WEBSOCKET;
    val.as.as_websocket = ws;
    return val;
}

void websocket_retain(WebSocketHandle *ws) {
    if (ws) {
        __atomic_add_fetch(&ws->ref_count, 1, __ATOMIC_SEQ_CST);
    }
}

void websocket_release(WebSocketHandle *ws) {
    if (ws) {
        int old_count = __atomic_sub_fetch(&ws->ref_count, 1, __ATOMIC_SEQ_CST);
        if (old_count == 0) {
            websocket_free(ws);
        }
    }
}

// Check if libwebsockets is available
// HAVE_LIBWEBSOCKETS is defined by Makefile if pkg-config finds libwebsockets
// or if /usr/include/libwebsockets.h exists
#ifndef HAVE_LIBWEBSOCKETS
#  define HAVE_LIBWEBSOCKETS 0
#endif

#if HAVE_LIBWEBSOCKETS

#include <libwebsockets.h>
#include <pthread.h>
#include <unistd.h>

static pthread_mutex_t lws_lifecycle_mutex = PTHREAD_MUTEX_INITIALIZER;


#define HEMLOCK_MACOS_OPENSSL_CERT_FILE "/opt/homebrew/etc/openssl@3/cert.pem"

void lws_configure_macos_ca_file(void) {
#ifdef __APPLE__
    const char *cert_file = getenv("SSL_CERT_FILE");
    if ((!cert_file || cert_file[0] == '\0') &&
        access(HEMLOCK_MACOS_OPENSSL_CERT_FILE, R_OK) == 0) {
        setenv("SSL_CERT_FILE", HEMLOCK_MACOS_OPENSSL_CERT_FILE, 0);
    }
#endif
}

const char *lws_context_error_message(void) {
#ifdef __APPLE__
    return "Failed to create libwebsockets context; on macOS, install openssl@3 with Homebrew or set SSL_CERT_FILE=/opt/homebrew/etc/openssl@3/cert.pem";
#else
    return "Failed to create libwebsockets context";
#endif
}

// Suppress libwebsockets startup messages by default
// Set LWS_VERBOSE=1 environment variable to enable verbose logging
void lws_init_logging(void) {
    static int initialized = 0;
    pthread_mutex_lock(&lws_lifecycle_mutex);
    if (!initialized) {
        initialized = 1;
        const char *verbose = getenv("LWS_VERBOSE");
        if (!verbose || strcmp(verbose, "1") != 0) {
            // Only show errors by default, suppress warnings/info/notice/debug
            lws_set_log_level(LLL_ERR, NULL);
        }
    }
    pthread_mutex_unlock(&lws_lifecycle_mutex);
}

#ifdef LLLF_LOG_CONTEXT_AWARE
// Give each lws_context its own private lws_log_cx_t so its default vhost and
// all accepted/client WSIs never touch the process-wide global log_cx during
// lws_service() or lws_client_connect_via_info(). When libwebsockets is built
// with LWS_MAX_SMP == 1 (the Debian/Ubuntu default), lwsl_refcount_cx() uses
// non-atomic cx->refcount++ / -- with assert(cx->refcount); sharing the global
// log_cx across concurrent server and client service threads causes lost
// increments and SIGABRT on teardown.
static int lws_owned_log_cx_sentinel = 0;

static lws_log_cx_t *lws_alloc_log_cx(void) {
    lws_log_cx_t *lcx = calloc(1, sizeof(*lcx));
    if (!lcx) return NULL;
    lcx->u.emit = lwsl_emit_stderr;
    const char *verbose = getenv("LWS_VERBOSE");
    lcx->lll_flags = (verbose && strcmp(verbose, "1") == 0)
        ? (LLL_ERR | LLL_WARN | LLL_NOTICE)
        : LLL_ERR;
    lcx->opaque = &lws_owned_log_cx_sentinel;
    return lcx;
}

static void lws_free_log_cx(lws_log_cx_t *lcx) {
    if (!lcx || lcx->opaque != &lws_owned_log_cx_sentinel) return;
#if defined(LWS_MAX_SMP) && LWS_MAX_SMP > 1
    if (lcx->inited == 2) {
        pthread_mutex_destroy(&lcx->refcount_lock);
    }
#endif
    free(lcx);
}
#endif

struct lws_context *lws_create_context_locked(const struct lws_context_creation_info *info) {
    pthread_mutex_lock(&lws_lifecycle_mutex);
    lws_configure_macos_ca_file();
#ifdef LLLF_LOG_CONTEXT_AWARE
    struct lws_context_creation_info local_info = *info;
    lws_log_cx_t *lcx = NULL;
    if (!local_info.log_cx) {
        lcx = lws_alloc_log_cx();
        if (lcx) {
            local_info.log_cx = lcx;
        }
    }
    struct lws_context *ctx = lws_create_context(&local_info);
    if (!ctx && lcx) {
        lws_free_log_cx(lcx);
    }
#else
    struct lws_context *ctx = lws_create_context(info);
#endif
    pthread_mutex_unlock(&lws_lifecycle_mutex);
    return ctx;
}

void lws_context_destroy_locked(struct lws_context *context) {
    if (!context) return;
    pthread_mutex_lock(&lws_lifecycle_mutex);
#ifdef LLLF_LOG_CONTEXT_AWARE
    lws_log_cx_t *lcx = lwsl_context_get_cx(context);
#endif
    lws_context_destroy(context);
#ifdef LLLF_LOG_CONTEXT_AWARE
    lws_free_log_cx(lcx);
#endif
    pthread_mutex_unlock(&lws_lifecycle_mutex);
}

#else  // !HAVE_LIBWEBSOCKETS

void lws_init_logging(void) {
    // No-op when libwebsockets not available
}

#endif  // HAVE_LIBWEBSOCKETS
