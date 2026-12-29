// Internal shared header for websockets subsystem
// Provides declarations shared between websockets.c, websockets_http.c,
// websockets_stream.c, and websockets_ws.c

#ifndef HEMLOCK_WEBSOCKETS_INTERNAL_H
#define HEMLOCK_WEBSOCKETS_INTERNAL_H

#include "internal.h"

// Suppress libwebsockets startup messages by default
// Defined in websockets.c, used by HTTP and WS code
void lws_init_logging(void);
void lws_configure_macos_ca_file(void);
const char *lws_context_error_message(void);

// Serialize lws_create_context / lws_context_destroy across threads and assign
// each context a private lws_log_cx_t on libwebsockets >= 4.3.
// When libwebsockets is built with LWS_MAX_SMP == 1 (the Debian/Ubuntu default),
// lwsl_refcount_cx() mutates cx->refcount without a lock or atomics on every
// context, vhost, and WSI lifecycle event; giving each single-threaded context
// its own log_cx prevents concurrent service threads from racing on the global
// default log_cx and aborting with Assertion `cx->refcount' failed.
struct lws_context;
struct lws_context_creation_info;
struct lws_context *lws_create_context_locked(const struct lws_context_creation_info *info);
void lws_context_destroy_locked(struct lws_context *context);

// Parse URL into host, port, path, ssl components
// Defined in websockets_http.c, used by websockets_stream.c
int parse_url(const char *url, char *host, int *port, char *path, int *ssl);

#endif // HEMLOCK_WEBSOCKETS_INTERNAL_H
