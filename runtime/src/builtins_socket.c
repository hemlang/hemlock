/*
 * Hemlock Runtime Library - Socket and Networking Operations
 *
 * TCP/UDP sockets, DNS resolution, and low-level networking.
 *
 * WASM: This entire file is excluded when building for Emscripten.
 * Stub implementations are provided in wasm_shim.c.
 */

#ifndef __EMSCRIPTEN__

#include "hemlock_alloc.h"
#include "builtins_internal.h"
#include "hemlock_limits.h"

// ========== SOCKET OPERATIONS ==========

// Report a broken pipe through the normal send error path.
#ifdef MSG_NOSIGNAL
#define HML_SEND_FLAGS MSG_NOSIGNAL
#else
#define HML_SEND_FLAGS 0
#endif

// socket_create(domain, type, protocol) -> socket
HmlValue hml_socket_create(HmlValue domain, HmlValue sock_type, HmlValue protocol) {
    // SANDBOX: Check if network is allowed
    if (hml_sandbox_check(HML_SANDBOX_RESTRICT_NETWORK)) {
        hml_sandbox_error("network socket creation");
    }

    int d = hml_to_i32(domain);
    int t = hml_to_i32(sock_type);
    int p = hml_to_i32(protocol);

    hml_platform_init();  // WSAStartup on Windows; no-op elsewhere
    int fd = socket(d, t, p);
    if (fd < 0) {
        hml_runtime_error("Failed to create socket: %s", hml_sock_strerror(hml_sock_errno()));
    }

    // Push the socket above the standard fd range (0=stdin, 1=stdout,
    // 2=stderr). socket() returns the lowest free fd, so if anything
    // upstream closed stdin (libwebsockets' builtin SSH-server demo
    // plugin does this on macOS via Homebrew's LWS_WITH_PLUGINS_BUILTIN
    // build, when the demo's expected key/fifo paths are missing) the
    // next socket lands on fd 0. Then the *next* thing that thinks
    // fd 0 is stdin (another lws context init, a printf, anything that
    // closes stdin again) silently obliterates the server's listening
    // socket — accept() starts returning ECONNABORTED then EBADF
    // forever, and the whole HTTP server is dead. The classic daemon
    // workaround: never let a real fd sit on 0/1/2.
    //
    // Not needed on Windows: SOCKETs live in their own handle space and
    // never collide with the CRT's fd 0/1/2, and there is no exec() for
    // FD_CLOEXEC to matter.
#ifndef _WIN32
    if (fd < 3) {
        int safe_fd = fcntl(fd, F_DUPFD, 3);
        if (safe_fd >= 0) {
            close(fd);
            fd = safe_fd;
        }
    }

    // FD_CLOEXEC so this socket doesn't get inherited by posix_spawn'd
    // children. Without this, a server's listening socket leaks into
    // every spawned process; if the parent then crashes, the kernel
    // keeps the listener alive (a child still holds a reference) and
    // the parent can't restart on the same port until every inheriting
    // child also exits. Atomic SOCK_CLOEXEC at create time would be
    // tighter but is Linux-only since 2.6.27; fcntl works everywhere.
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif

    HmlSocket *sock = hml_xmalloc(sizeof(HmlSocket));
    sock->fd = fd;
    sock->address = NULL;
    sock->port = 0;
    sock->domain = d;
    sock->type = t;
    sock->closed = 0;
    sock->listening = 0;
    sock->nonblocking = 0;
    atomic_store(&sock->ref_count, 1);  // Caller owns the first reference

    return hml_val_socket(sock);
}

static void socket_close_fd(HmlSocket *sock) {
    // Only the first closer may touch the descriptor, which the OS can reuse.
    if (atomic_exchange(&sock->closed, 1)) return;
    int fd = atomic_exchange(&sock->fd, -1);
    if (fd >= 0) hml_closesocket(fd);
}

// Final teardown when a socket's refcount reaches zero (called from
// hml_release in value.c). Mirrors the interpreter's socket_free():
// dropping the last reference to an open socket also closes the fd, so
// accepted-connection handles no longer leak the struct, address string,
// and descriptor in long-running compiled servers.
void hml_socket_destroy(HmlSocket *sock) {
    if (!sock) return;
    socket_close_fd(sock);
    free(sock->address);
    free(sock);
}

// socket.bind(address, port)
void hml_socket_bind(HmlValue socket_val, HmlValue address, HmlValue port) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        hml_runtime_error("bind() expects a socket");
    }
    HmlSocket *sock = socket_val.as.as_socket;

    if (sock->closed) {
        hml_runtime_error("Cannot bind closed socket");
    }

    const char *addr_str = hml_to_string_ptr(address);
    int p = hml_to_i32(port);

    if (sock->domain == AF_UNIX) {
        struct sockaddr_un addr_un;
        memset(&addr_un, 0, sizeof(addr_un));
        addr_un.sun_family = AF_UNIX;

        if (strlen(addr_str) >= sizeof(addr_un.sun_path)) {
            hml_runtime_error("Unix socket path too long (max %zu): %s",
                    sizeof(addr_un.sun_path) - 1, addr_str);
        }
        strncpy(addr_un.sun_path, addr_str, sizeof(addr_un.sun_path) - 1);

        if (bind(sock->fd, (struct sockaddr *)&addr_un, sizeof(addr_un)) < 0) {
            hml_runtime_error("bind() failed: %s", hml_sock_strerror(hml_sock_errno()));
        }
    } else if (sock->domain == AF_INET) {
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(p);

        if (strcmp(addr_str, "0.0.0.0") == 0) {
            addr.sin_addr.s_addr = INADDR_ANY;
        } else if (inet_pton(AF_INET, addr_str, &addr.sin_addr) != 1) {
            hml_runtime_error("Invalid IP address: %s", addr_str);
        }

        if (bind(sock->fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            hml_runtime_error("bind() failed: %s", hml_sock_strerror(hml_sock_errno()));
        }
    } else if (sock->domain == AF_INET6) {
        struct sockaddr_in6 addr6;
        memset(&addr6, 0, sizeof(addr6));
        addr6.sin6_family = AF_INET6;
        addr6.sin6_port = htons(p);

        if (strcmp(addr_str, "::") == 0 || strcmp(addr_str, "::0") == 0) {
            addr6.sin6_addr = in6addr_any;
        } else if (inet_pton(AF_INET6, addr_str, &addr6.sin6_addr) != 1) {
            hml_runtime_error("Invalid IPv6 address: %s", addr_str);
        }

        if (bind(sock->fd, (struct sockaddr *)&addr6, sizeof(addr6)) < 0) {
            hml_runtime_error("bind() failed: %s", hml_sock_strerror(hml_sock_errno()));
        }
    } else {
        hml_runtime_error("Unsupported socket domain for bind()");
    }

    if (sock->address) free(sock->address);
    sock->address = hml_xstrdup(addr_str);
    sock->port = p;
}

// socket.listen(backlog)
void hml_socket_listen(HmlValue socket_val, HmlValue backlog) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        hml_runtime_error("listen() expects a socket");
    }
    HmlSocket *sock = socket_val.as.as_socket;

    if (sock->closed) {
        hml_runtime_error("Cannot listen on closed socket");
    }

    int bl = hml_to_i32(backlog);
    if (listen(sock->fd, bl) < 0) {
        hml_runtime_error("Failed to listen on socket: %s", hml_sock_strerror(hml_sock_errno()));
    }

    sock->listening = 1;
}

// socket.accept() -> socket
HmlValue hml_socket_accept(HmlValue socket_val) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        hml_runtime_error("accept() expects a socket");
    }
    HmlSocket *sock = socket_val.as.as_socket;

    if (sock->closed) {
        hml_runtime_error("Cannot accept on closed socket");
    }

    if (!sock->listening) {
        hml_runtime_error("Socket must be listening before accept()");
    }

    struct sockaddr_storage client_addr;
    socklen_t client_len = sizeof(client_addr);

    int client_fd;
    do {
        client_fd = accept(sock->fd, (struct sockaddr *)&client_addr, &client_len);
    } while (client_fd < 0 && hml_sock_errno() == HML_SOCK_EINTR);
    if (client_fd < 0) {
        // In non-blocking mode, EAGAIN/EWOULDBLOCK means no pending connections.
        if (sock->nonblocking && HML_SOCK_WOULDBLOCK(hml_sock_errno())) {
            return hml_val_null();
        }
        hml_runtime_error("Failed to accept connection: %s", hml_sock_strerror(hml_sock_errno()));
    }

#ifndef _WIN32
    // Push above stdin/stdout/stderr — same reasoning as hml_socket_create.
    if (client_fd < 3) {
        int safe_fd = fcntl(client_fd, F_DUPFD, 3);
        if (safe_fd >= 0) {
            close(client_fd);
            client_fd = safe_fd;
        }
    }

    // Same CLOEXEC reasoning as hml_socket_create — accepted client
    // sockets must not leak to children either. accept4(SOCK_CLOEXEC)
    // would set this atomically on Linux but isn't portable.
    fcntl(client_fd, F_SETFD, FD_CLOEXEC);
#endif

    HmlSocket *client_sock = hml_xmalloc(sizeof(HmlSocket));
    client_sock->fd = client_fd;
    client_sock->domain = sock->domain;
    client_sock->type = sock->type;
    client_sock->closed = 0;
    client_sock->listening = 0;
    client_sock->nonblocking = 0;
    atomic_store(&client_sock->ref_count, 1);  // Caller owns the first reference

    if (sock->domain == AF_UNIX) {
        struct sockaddr_un *addr_un = (struct sockaddr_un *)&client_addr;
        if (client_len > offsetof(struct sockaddr_un, sun_path) && addr_un->sun_path[0] != '\0') {
            client_sock->address = hml_xstrdup(addr_un->sun_path);
        } else {
            client_sock->address = hml_xstrdup("");
        }
        client_sock->port = 0;
    } else if (sock->domain == AF_INET6) {
        char addr_str[INET6_ADDRSTRLEN];
        struct sockaddr_in6 *addr6 = (struct sockaddr_in6 *)&client_addr;
        inet_ntop(AF_INET6, &addr6->sin6_addr, addr_str, sizeof(addr_str));
        client_sock->address = hml_xstrdup(addr_str);
        client_sock->port = ntohs(addr6->sin6_port);
    } else {
        char addr_str[INET_ADDRSTRLEN];
        struct sockaddr_in *addr4 = (struct sockaddr_in *)&client_addr;
        inet_ntop(AF_INET, &addr4->sin_addr, addr_str, sizeof(addr_str));
        client_sock->address = hml_xstrdup(addr_str);
        client_sock->port = ntohs(addr4->sin_port);
    }

    return hml_val_socket(client_sock);
}

// socket.connect(address, port)
void hml_socket_connect(HmlValue socket_val, HmlValue address, HmlValue port) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        hml_runtime_error("connect() expects a socket");
    }
    HmlSocket *sock = socket_val.as.as_socket;

    if (sock->closed) {
        hml_runtime_error("Cannot connect closed socket");
    }

    const char *addr_str = hml_to_string_ptr(address);
    int p = hml_to_i32(port);

    if (sock->domain == AF_UNIX) {
        struct sockaddr_un addr_un;
        memset(&addr_un, 0, sizeof(addr_un));
        addr_un.sun_family = AF_UNIX;

        if (strlen(addr_str) >= sizeof(addr_un.sun_path)) {
            hml_runtime_error("Unix socket path too long (max %zu): %s",
                    sizeof(addr_un.sun_path) - 1, addr_str);
        }
        strncpy(addr_un.sun_path, addr_str, sizeof(addr_un.sun_path) - 1);

        if (connect(sock->fd, (struct sockaddr *)&addr_un, sizeof(addr_un)) < 0) {
            hml_runtime_error("Failed to connect to unix socket '%s': %s",
                    addr_str, hml_sock_strerror(hml_sock_errno()));
        }
    } else {
        // getaddrinfo, not gethostbyname: gethostbyname returns process-wide
        // static storage, so concurrent connects from spawned tasks clobber
        // each other's hostent and crash (issue #694). Mirrors the
        // interpreter's socket_method_connect (same hints, same messages).
        struct addrinfo hints, *result = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = sock->domain;  // AF_INET or AF_INET6
        hints.ai_socktype = sock->type;

        char port_str[HML_PORT_STR_BUFFER_SIZE];
        snprintf(port_str, sizeof(port_str), "%d", p);

        int gai_err = getaddrinfo(addr_str, port_str, &hints, &result);
        if (gai_err != 0 || !result) {
            if (result) freeaddrinfo(result);
            hml_runtime_error("Failed to resolve '%s': %s", addr_str,
                    gai_err != 0 ? gai_strerror(gai_err) : "no addresses");
        }

        int connect_result = connect(sock->fd, result->ai_addr, (socklen_t)result->ai_addrlen);
        int connect_errno = hml_sock_errno();
        freeaddrinfo(result);

        if (connect_result < 0) {
            hml_runtime_error("Failed to connect to %s:%d: %s",
                    addr_str, p, hml_sock_strerror(connect_errno));
        }
    }

    if (sock->address) free(sock->address);
    sock->address = hml_xstrdup(addr_str);
    sock->port = p;
}

// socket.send(data) -> i32 (bytes sent)
HmlValue hml_socket_send(HmlValue socket_val, HmlValue data) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        hml_runtime_error("send() expects a socket");
    }
    HmlSocket *sock = socket_val.as.as_socket;

    if (sock->closed) {
        hml_runtime_error("Cannot send on closed socket");
    }

    const void *buf = NULL;
    size_t len = 0;

    if (data.type == HML_VAL_STRING && data.as.as_string) {
        buf = data.as.as_string->data;
        len = data.as.as_string->length;
    } else if (data.type == HML_VAL_BUFFER && data.as.as_buffer) {
        buf = data.as.as_buffer->data;
        len = data.as.as_buffer->length;
    } else {
        hml_runtime_error("send() expects string or buffer");
    }

    ssize_t sent;
    do {
        sent = send(sock->fd, buf, len, HML_SEND_FLAGS);
    } while (sent < 0 && hml_sock_errno() == HML_SOCK_EINTR);
    if (sent < 0) {
        // In non-blocking mode, EAGAIN/EWOULDBLOCK means the send buffer is full.
        if (sock->nonblocking && HML_SOCK_WOULDBLOCK(hml_sock_errno())) {
            return hml_val_i32(0);
        }
        hml_runtime_error("Failed to send data: %s", hml_sock_strerror(hml_sock_errno()));
    }

    return hml_val_i32((int32_t)sent);
}

// socket.recv(size) -> buffer
HmlValue hml_socket_recv(HmlValue socket_val, HmlValue size) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        hml_runtime_error("recv() expects a socket");
    }
    HmlSocket *sock = socket_val.as.as_socket;

    if (sock->closed) {
        hml_runtime_error("Cannot recv on closed socket");
    }

    int sz = hml_to_i32(size);
    if (sz <= 0) {
        return hml_val_buffer(0);
    }

    void *buf = hml_xmalloc(sz);
    ssize_t received;
    do {
        received = recv(sock->fd, buf, sz, 0);
    } while (received < 0 && hml_sock_errno() == HML_SOCK_EINTR);
    if (received < 0) {
        // In non-blocking mode, EAGAIN/EWOULDBLOCK means no data available (not an error).
        if (sock->nonblocking && HML_SOCK_WOULDBLOCK(hml_sock_errno())) {
            free(buf);
            return hml_val_null();
        }
        free(buf);
        hml_runtime_error("Failed to receive data: %s", hml_sock_strerror(hml_sock_errno()));
    }

    HmlBuffer *hbuf = hml_xcalloc(1, sizeof(HmlBuffer));
    hbuf->data = buf;
    hbuf->length = (int)received;
    hbuf->capacity = sz;
    hbuf->ref_count = 1;
    atomic_store(&hbuf->freed, 0);  // Not freed
    hbuf->parent = NULL;

    HmlValue result;
    result.type = HML_VAL_BUFFER;
    result.as.as_buffer = hbuf;
    return result;
}

// socket.sendto(address, port, data) -> i32
HmlValue hml_socket_sendto(HmlValue socket_val, HmlValue address, HmlValue port, HmlValue data) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        hml_runtime_error("sendto() expects a socket");
    }
    HmlSocket *sock = socket_val.as.as_socket;

    if (sock->closed) {
        hml_runtime_error("Cannot sendto on closed socket");
    }

    const char *addr_str = hml_to_string_ptr(address);
    int p = hml_to_i32(port);

    const void *buf = NULL;
    size_t len = 0;

    if (data.type == HML_VAL_STRING && data.as.as_string) {
        buf = data.as.as_string->data;
        len = data.as.as_string->length;
    } else if (data.type == HML_VAL_BUFFER && data.as.as_buffer) {
        buf = data.as.as_buffer->data;
        len = data.as.as_buffer->length;
    } else {
        hml_runtime_error("sendto() data must be string or buffer");
    }

    ssize_t sent;
    if (sock->domain == AF_UNIX) {
        struct sockaddr_un dest_un;
        memset(&dest_un, 0, sizeof(dest_un));
        dest_un.sun_family = AF_UNIX;

        if (strlen(addr_str) >= sizeof(dest_un.sun_path)) {
            hml_runtime_error("Unix socket path too long (max %zu): %s",
                    sizeof(dest_un.sun_path) - 1, addr_str);
        }
        strncpy(dest_un.sun_path, addr_str, sizeof(dest_un.sun_path) - 1);

        sent = sendto(sock->fd, buf, len, HML_SEND_FLAGS,
                (struct sockaddr *)&dest_un, sizeof(dest_un));
    } else if (sock->domain == AF_INET) {
        struct sockaddr_in dest_addr;
        memset(&dest_addr, 0, sizeof(dest_addr));
        dest_addr.sin_family = AF_INET;
        dest_addr.sin_port = htons(p);

        if (inet_pton(AF_INET, addr_str, &dest_addr.sin_addr) != 1) {
            hml_runtime_error("Invalid IP address: %s", addr_str);
        }

        do {
            sent = sendto(sock->fd, buf, len, HML_SEND_FLAGS,
                    (struct sockaddr *)&dest_addr, sizeof(dest_addr));
        } while (sent < 0 && hml_sock_errno() == HML_SOCK_EINTR);
    } else if (sock->domain == AF_INET6) {
        struct sockaddr_in6 dest_addr6;
        memset(&dest_addr6, 0, sizeof(dest_addr6));
        dest_addr6.sin6_family = AF_INET6;
        dest_addr6.sin6_port = htons(p);

        if (inet_pton(AF_INET6, addr_str, &dest_addr6.sin6_addr) != 1) {
            hml_runtime_error("Invalid IPv6 address: %s", addr_str);
        }

        do {
            sent = sendto(sock->fd, buf, len, HML_SEND_FLAGS,
                    (struct sockaddr *)&dest_addr6, sizeof(dest_addr6));
        } while (sent < 0 && hml_sock_errno() == HML_SOCK_EINTR);
    } else {
        hml_runtime_error("Unsupported socket domain for sendto()");
        return hml_val_i32(0);  // unreachable
    }

    if (sent < 0) {
        hml_runtime_error("Failed to sendto %s: %s",
                addr_str, hml_sock_strerror(hml_sock_errno()));
    }

    return hml_val_i32((int32_t)sent);
}

// socket.recvfrom(size) -> { data: buffer, address: string, port: i32 }
HmlValue hml_socket_recvfrom(HmlValue socket_val, HmlValue size) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        hml_runtime_error("recvfrom() expects a socket");
    }
    HmlSocket *sock = socket_val.as.as_socket;

    if (sock->closed) {
        hml_runtime_error("Cannot recvfrom on closed socket");
    }

    int sz = hml_to_i32(size);
    if (sz <= 0) {
        hml_runtime_error("recvfrom() size must be positive");
    }

    void *buf = hml_xmalloc(sz);
    struct sockaddr_storage src_addr;
    socklen_t addr_len = sizeof(src_addr);

    ssize_t received = recvfrom(sock->fd, buf, sz, 0,
            (struct sockaddr *)&src_addr, &addr_len);

    if (received < 0) {
        free(buf);
        hml_runtime_error("Failed to recvfrom: %s", hml_sock_strerror(hml_sock_errno()));
    }

    // Create buffer for data
    HmlBuffer *hbuf = hml_xcalloc(1, sizeof(HmlBuffer));
    hbuf->data = buf;
    hbuf->length = (int)received;
    hbuf->capacity = sz;
    hbuf->ref_count = 1;
    atomic_store(&hbuf->freed, 0);  // Not freed
    hbuf->parent = NULL;

    // Get source address and port based on domain
    char addr_str[256];
    int src_port;
    if (sock->domain == AF_UNIX) {
        struct sockaddr_un *addr_un = (struct sockaddr_un *)&src_addr;
        if (addr_len > offsetof(struct sockaddr_un, sun_path) && addr_un->sun_path[0] != '\0') {
            strncpy(addr_str, addr_un->sun_path, sizeof(addr_str) - 1);
            addr_str[sizeof(addr_str) - 1] = '\0';
        } else {
            addr_str[0] = '\0';
        }
        src_port = 0;
    } else if (sock->domain == AF_INET6) {
        struct sockaddr_in6 *addr6 = (struct sockaddr_in6 *)&src_addr;
        inet_ntop(AF_INET6, &addr6->sin6_addr, addr_str, sizeof(addr_str));
        src_port = ntohs(addr6->sin6_port);
    } else {
        struct sockaddr_in *addr4 = (struct sockaddr_in *)&src_addr;
        inet_ntop(AF_INET, &addr4->sin_addr, addr_str, sizeof(addr_str));
        src_port = ntohs(addr4->sin_port);
    }

    // Create result object { data, address, port }
    HmlValue result = hml_val_object();
    HmlValue data_val;
    data_val.type = HML_VAL_BUFFER;
    data_val.as.as_buffer = hbuf;

    hml_object_set_field_owned(result, "data", data_val);
    hml_object_set_field_owned(result, "address", hml_val_string(addr_str));
    hml_object_set_field(result, "port", hml_val_i32(src_port));

    return result;
}

// socket.setsockopt(level, option, value)
void hml_socket_setsockopt(HmlValue socket_val, HmlValue level, HmlValue option, HmlValue value) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        hml_runtime_error("setsockopt() expects a socket");
    }
    HmlSocket *sock = socket_val.as.as_socket;

    if (sock->closed) {
        hml_runtime_error("Cannot setsockopt on closed socket");
    }

    int lvl = hml_to_i32(level);
    int opt = hml_to_i32(option);
    int val = hml_to_i32(value);

    if (setsockopt(sock->fd, lvl, opt, (const void *)&val, sizeof(val)) < 0) {
        hml_runtime_error("Failed to set socket option: %s", hml_sock_strerror(hml_sock_errno()));
    }
}

// socket.set_timeout(seconds)
void hml_socket_set_timeout(HmlValue socket_val, HmlValue seconds_val) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        hml_runtime_error("set_timeout() expects a socket");
    }
    HmlSocket *sock = socket_val.as.as_socket;

    if (sock->closed) {
        hml_runtime_error("Cannot set_timeout on closed socket");
    }

    double seconds = hml_to_f64(seconds_val);
    if (!(seconds >= 0)) {  // also rejects NaN; mirrors the interpreter
        hml_runtime_error("set_timeout() timeout must be non-negative");
    }
    if (seconds > HML_MAX_WAIT_SECONDS) seconds = HML_MAX_WAIT_SECONDS;

#ifdef _WIN32
    // Windows expects the timeout as a DWORD in milliseconds
    double timeout_ms = seconds * HML_MILLISECONDS_PER_SECOND;
    DWORD timeout = timeout_ms >= 4294967295.0 ? 0xFFFFFFFFu : (DWORD)timeout_ms;
#else
    struct timeval timeout;
    timeout.tv_sec = (long)seconds;
    timeout.tv_usec = (long)((seconds - timeout.tv_sec) * 1000000);
#endif

    // Set both recv and send timeouts
    if (setsockopt(sock->fd, SOL_SOCKET, SO_RCVTIMEO, (const void *)&timeout, sizeof(timeout)) < 0) {
        hml_runtime_error("Failed to set receive timeout: %s", hml_sock_strerror(hml_sock_errno()));
    }

    if (setsockopt(sock->fd, SOL_SOCKET, SO_SNDTIMEO, (const void *)&timeout, sizeof(timeout)) < 0) {
        hml_runtime_error("Failed to set send timeout: %s", hml_sock_strerror(hml_sock_errno()));
    }
}

// socket.set_nonblocking(enable: bool)
void hml_socket_set_nonblocking(HmlValue socket_val, HmlValue enable_val) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        hml_runtime_error("set_nonblocking() expects a socket");
    }
    HmlSocket *sock = socket_val.as.as_socket;

    if (sock->closed) {
        hml_runtime_error("Cannot set_nonblocking on closed socket");
    }

    int enable = hml_to_bool(enable_val);

#ifdef _WIN32
    u_long nonblocking_mode = enable ? 1 : 0;
    if (ioctlsocket(sock->fd, FIONBIO, &nonblocking_mode) != 0) {
        hml_runtime_error("Failed to set socket flags: %s", hml_sock_strerror(hml_sock_errno()));
    }
#else
    int flags = fcntl(sock->fd, F_GETFL, 0);
    if (flags < 0) {
        hml_runtime_error("Failed to get socket flags: %s", strerror(errno));
    }

    if (enable) {
        flags |= O_NONBLOCK;
    } else {
        flags &= ~O_NONBLOCK;
    }

    if (fcntl(sock->fd, F_SETFL, flags) < 0) {
        hml_runtime_error("Failed to set socket flags: %s", strerror(errno));
    }
#endif

    sock->nonblocking = enable;
}

// socket.close()
void hml_socket_close(HmlValue socket_val) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        hml_runtime_error("close() expects a socket");
    }
    socket_close_fd(socket_val.as.as_socket);
}

// Socket property getters
HmlValue hml_socket_get_fd(HmlValue socket_val) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        return hml_val_i32(-1);
    }
    return hml_val_i32(socket_val.as.as_socket->fd);
}

HmlValue hml_socket_get_address(HmlValue socket_val) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        return hml_val_null();
    }
    HmlSocket *sock = socket_val.as.as_socket;
    if (sock->address) {
        return hml_val_string(sock->address);
    }
    return hml_val_null();
}

HmlValue hml_socket_get_port(HmlValue socket_val) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        return hml_val_i32(0);
    }
    return hml_val_i32(socket_val.as.as_socket->port);
}

HmlValue hml_socket_get_closed(HmlValue socket_val) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        return hml_val_bool(1);
    }
    return hml_val_bool(socket_val.as.as_socket->closed);
}

HmlValue hml_socket_get_nonblocking(HmlValue socket_val) {
    if (socket_val.type != HML_VAL_SOCKET || !socket_val.as.as_socket) {
        return hml_val_bool(0);
    }
    return hml_val_bool(socket_val.as.as_socket->nonblocking);
}

// ========== DNS/NETWORKING OPERATIONS ==========

// Resolve a hostname to IP address string
HmlValue hml_dns_resolve(HmlValue hostname_val) {
    // SANDBOX: Block DNS resolution when network access is restricted
    if (hml_sandbox_check(HML_SANDBOX_RESTRICT_NETWORK)) {
        hml_sandbox_error("DNS resolution");
    }

    if (hostname_val.type != HML_VAL_STRING) {
        hml_runtime_error("dns_resolve() requires a string hostname");
    }

    const char *hostname = hml_to_string_ptr(hostname_val);

    hml_platform_init();  // WSAStartup on Windows; no-op elsewhere

    // getaddrinfo + inet_ntop into a local buffer (both thread-safe), not
    // gethostbyname + inet_ntoa, which share process-wide static storage
    // (issue #694). Mirrors the interpreter's builtin_dns_resolve: first
    // IPv4 address, same error messages.
    struct addrinfo hints, *result = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int gai_err = getaddrinfo(hostname, NULL, &hints, &result);
    if (gai_err != 0 || !result) {
        if (result) freeaddrinfo(result);
        hml_runtime_error("Failed to resolve hostname '%s': %s",
                hostname, gai_err != 0 ? gai_strerror(gai_err) : "no addresses");
    }

    char ip[INET_ADDRSTRLEN];
    struct sockaddr_in *addr = (struct sockaddr_in *)result->ai_addr;
    if (!inet_ntop(AF_INET, &addr->sin_addr, ip, sizeof(ip))) {
        freeaddrinfo(result);
        hml_runtime_error("Failed to resolve hostname '%s'", hostname);
    }
    freeaddrinfo(result);

    return hml_val_string(ip);
}

// ========== BUILTIN WRAPPERS ==========

HmlValue hml_builtin_dns_resolve(HmlClosureEnv *env, HmlValue hostname) {
    (void)env;
    return hml_dns_resolve(hostname);
}

HmlValue hml_builtin_socket_create(HmlClosureEnv *env, HmlValue domain, HmlValue sock_type, HmlValue protocol) {
    (void)env;
    return hml_socket_create(domain, sock_type, protocol);
}

HmlValue hml_builtin_socket_bind(HmlClosureEnv *env, HmlValue socket_val, HmlValue address, HmlValue port) {
    (void)env;
    hml_socket_bind(socket_val, address, port);
    return hml_val_null();
}

HmlValue hml_builtin_socket_listen(HmlClosureEnv *env, HmlValue socket_val, HmlValue backlog) {
    (void)env;
    hml_socket_listen(socket_val, backlog);
    return hml_val_null();
}

HmlValue hml_builtin_socket_accept(HmlClosureEnv *env, HmlValue socket_val) {
    (void)env;
    return hml_socket_accept(socket_val);
}

HmlValue hml_builtin_socket_connect(HmlClosureEnv *env, HmlValue socket_val, HmlValue address, HmlValue port) {
    (void)env;
    hml_socket_connect(socket_val, address, port);
    return hml_val_null();
}

HmlValue hml_builtin_socket_close(HmlClosureEnv *env, HmlValue socket_val) {
    (void)env;
    hml_socket_close(socket_val);
    return hml_val_null();
}

HmlValue hml_builtin_socket_send(HmlClosureEnv *env, HmlValue socket_val, HmlValue data) {
    (void)env;
    return hml_socket_send(socket_val, data);
}

HmlValue hml_builtin_socket_recv(HmlClosureEnv *env, HmlValue socket_val, HmlValue size) {
    (void)env;
    return hml_socket_recv(socket_val, size);
}

HmlValue hml_builtin_socket_sendto(HmlClosureEnv *env, HmlValue socket_val, HmlValue address, HmlValue port, HmlValue data) {
    (void)env;
    return hml_socket_sendto(socket_val, address, port, data);
}

HmlValue hml_builtin_socket_recvfrom(HmlClosureEnv *env, HmlValue socket_val, HmlValue size) {
    (void)env;
    return hml_socket_recvfrom(socket_val, size);
}

HmlValue hml_builtin_socket_setsockopt(HmlClosureEnv *env, HmlValue socket_val, HmlValue level, HmlValue option, HmlValue value) {
    (void)env;
    hml_socket_setsockopt(socket_val, level, option, value);
    return hml_val_null();
}

HmlValue hml_builtin_socket_get_fd(HmlClosureEnv *env, HmlValue socket_val) {
    (void)env;
    return hml_socket_get_fd(socket_val);
}

HmlValue hml_builtin_socket_get_address(HmlClosureEnv *env, HmlValue socket_val) {
    (void)env;
    return hml_socket_get_address(socket_val);
}

HmlValue hml_builtin_socket_get_port(HmlClosureEnv *env, HmlValue socket_val) {
    (void)env;
    return hml_socket_get_port(socket_val);
}

HmlValue hml_builtin_socket_get_closed(HmlClosureEnv *env, HmlValue socket_val) {
    (void)env;
    return hml_socket_get_closed(socket_val);
}

#endif // !__EMSCRIPTEN__
