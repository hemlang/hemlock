#include "hemlock_alloc.h"
#include "internal.h"
#ifndef _WIN32
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#endif
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdatomic.h>

// ========== SOCKET BUILTINS ==========

// Note: SocketHandle is defined in runtime/types.h

// ========== RUNTIME ERROR HELPER ==========

static Value throw_runtime_error(ExecutionContext *ctx, const char *format, ...) {
    char buffer[512];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);

    ctx->exception_state.exception_value = val_string(buffer);
    ctx->exception_state.is_throwing = 1;
    return val_null();
}

// ========== SOCKET VALUE CONSTRUCTOR ==========

Value val_socket(SocketHandle *sock) {
    Value val;
    val.type = VAL_SOCKET;
    val.as.as_socket = sock;
    return val;
}

// ========== SOCKET CLEANUP ==========

void socket_free(SocketHandle *sock) {
    if (!sock) return;

    // Close socket if still open
    if (!sock->closed && sock->fd >= 0) {
        hml_closesocket(sock->fd);
    }

    // Free allocated strings
    if (sock->address) {
        free(sock->address);
    }

    free(sock);
}

void socket_retain(SocketHandle *sock) {
    if (!sock) return;
    __atomic_add_fetch(&sock->ref_count, 1, __ATOMIC_SEQ_CST);
}

void socket_release(SocketHandle *sock) {
    if (!sock) return;
    if (__atomic_sub_fetch(&sock->ref_count, 1, __ATOMIC_SEQ_CST) == 0) {
        socket_free(sock);
    }
}

// ========== SOCKET CREATION ==========

// socket_create(domain: i32, type: i32, protocol: i32) -> Socket
Value builtin_socket_create(Value *args, int num_args, ExecutionContext *ctx) {
    // SANDBOX: Check if network is allowed
    if (sandbox_is_restricted(ctx, HML_SANDBOX_RESTRICT_NETWORK)) {
        sandbox_error(ctx, "network socket creation");
        return val_null();
    }

    if (num_args != 3) {
        return throw_runtime_error(ctx, "socket_create() expects 3 arguments (domain, type, protocol)");
    }

    if (!is_integer(args[0]) || !is_integer(args[1]) || !is_integer(args[2])) {
        return throw_runtime_error(ctx, "socket_create() arguments must be integers");
    }

    int domain = value_to_int(args[0]);
    int type = value_to_int(args[1]);
    int protocol = value_to_int(args[2]);

    // Normalize protocol=0 to appropriate protocol for socket type
    // This is required on macOS where protocol=0 creates broken sockets
    // Only for inet domains - AF_UNIX must use protocol=0
    if (protocol == 0 && (domain == AF_INET || domain == AF_INET6)) {
        if (type == SOCK_STREAM) {
            protocol = IPPROTO_TCP;
        } else if (type == SOCK_DGRAM) {
            protocol = IPPROTO_UDP;
        }
    }

    hml_platform_init();  // WSAStartup on Windows; no-op elsewhere
    int fd = socket(domain, type, protocol);
    if (fd < 0) {
        return throw_runtime_error(ctx, "Failed to create socket: %s", hml_sock_strerror(hml_sock_errno()));
    }

    SocketHandle *sock = malloc(sizeof(SocketHandle));
    if (!sock) {
        hml_closesocket(fd);
        return throw_runtime_error(ctx, "Memory allocation failed");
    }

    sock->fd = fd;
    sock->address = NULL;
    sock->port = 0;
    sock->domain = domain;
    sock->type = type;
    sock->closed = 0;
    sock->listening = 0;
    sock->nonblocking = 0;
    sock->ref_count = 1;

    return val_socket(sock);
}

// ========== SERVER OPERATIONS ==========

// socket.bind(address: string, port: i32) -> null
static Value socket_method_bind(SocketHandle *sock, Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 2) {
        return throw_runtime_error(ctx, "bind() expects 2 arguments (address, port)");
    }

    if (args[0].type != VAL_STRING || !is_integer(args[1])) {
        return throw_runtime_error(ctx, "bind() expects (string address, integer port)");
    }

    if (sock->closed) {
        return throw_runtime_error(ctx, "Cannot bind closed socket");
    }

    const char *address = args[0].as.as_string->data;
    int port = value_to_int(args[1]);

    if (sock->domain == AF_INET) {
        // IPv4
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);

        // Handle "0.0.0.0" and other special addresses
        if (strcmp(address, "0.0.0.0") == 0) {
            addr.sin_addr.s_addr = INADDR_ANY;
        } else if (inet_pton(AF_INET, address, &addr.sin_addr) != 1) {
            return throw_runtime_error(ctx, "Invalid IPv4 address: %s", address);
        }

        if (bind(sock->fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            return throw_runtime_error(ctx, "bind() failed: %s", hml_sock_strerror(hml_sock_errno()));
        }
    } else if (sock->domain == AF_INET6) {
        // IPv6
        struct sockaddr_in6 addr6;
        memset(&addr6, 0, sizeof(addr6));
        addr6.sin6_family = AF_INET6;
        addr6.sin6_port = htons(port);

        // Handle "::" (all interfaces) and other addresses
        if (strcmp(address, "::") == 0 || strcmp(address, "::0") == 0) {
            addr6.sin6_addr = in6addr_any;
        } else if (inet_pton(AF_INET6, address, &addr6.sin6_addr) != 1) {
            return throw_runtime_error(ctx, "Invalid IPv6 address: %s", address);
        }

        if (bind(sock->fd, (struct sockaddr *)&addr6, sizeof(addr6)) < 0) {
            return throw_runtime_error(ctx, "bind() failed: %s", hml_sock_strerror(hml_sock_errno()));
        }
    } else if (sock->domain == AF_UNIX) {
        // Unix domain socket - address is the socket path, port is ignored
        struct sockaddr_un addr_un;
        memset(&addr_un, 0, sizeof(addr_un));
        addr_un.sun_family = AF_UNIX;

        if (strlen(address) >= sizeof(addr_un.sun_path)) {
            return throw_runtime_error(ctx, "Unix socket path too long (max %zu): %s",
                    sizeof(addr_un.sun_path) - 1, address);
        }
        strncpy(addr_un.sun_path, address, sizeof(addr_un.sun_path) - 1);

        if (bind(sock->fd, (struct sockaddr *)&addr_un, sizeof(addr_un)) < 0) {
            return throw_runtime_error(ctx, "bind() failed: %s", hml_sock_strerror(hml_sock_errno()));
        }
    } else {
        return throw_runtime_error(ctx, "Unsupported socket domain (use AF_INET, AF_INET6, or AF_UNIX)");
    }

    // Store address and port
    if (sock->address) free(sock->address);
    sock->address = strdup(address);
    if (!sock->address) {
        return throw_runtime_error(ctx, "Memory allocation failed for address");
    }
    sock->port = port;

    return val_null();
}

// socket.listen(backlog: i32) -> null
static Value socket_method_listen(SocketHandle *sock, Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 1) {
        return throw_runtime_error(ctx, "listen() expects 1 argument (backlog)");
    }

    if (!is_integer(args[0])) {
        return throw_runtime_error(ctx, "listen() backlog must be integer");
    }

    if (sock->closed) {
        return throw_runtime_error(ctx, "Cannot listen on closed socket");
    }

    int backlog = value_to_int(args[0]);

    if (listen(sock->fd, backlog) < 0) {
        return throw_runtime_error(ctx, "Failed to listen on socket: %s", hml_sock_strerror(hml_sock_errno()));
    }

    sock->listening = 1;
    return val_null();
}

// socket.accept() -> Socket
static Value socket_method_accept(SocketHandle *sock, Value *args, int num_args, ExecutionContext *ctx) {
    (void)args;  // Unused parameter
    if (num_args != 0) {
        return throw_runtime_error(ctx, "accept() expects no arguments");
    }

    if (sock->closed) {
        return throw_runtime_error(ctx, "Cannot accept on closed socket");
    }

    if (!sock->listening) {
        return throw_runtime_error(ctx, "Socket must be listening before accept()");
    }

    // Use sockaddr_storage to handle both IPv4 and IPv6
    struct sockaddr_storage client_addr;
    socklen_t client_len = sizeof(client_addr);

    int client_fd;
    do {
        client_fd = accept(sock->fd, (struct sockaddr *)&client_addr, &client_len);
    } while (client_fd < 0 && hml_sock_errno() == HML_SOCK_EINTR);
    if (client_fd < 0) {
        // In non-blocking mode, EAGAIN/EWOULDBLOCK means no pending connections
        if (sock->nonblocking && HML_SOCK_WOULDBLOCK(hml_sock_errno())) {
            return val_null();  // No connection available
        }
        return throw_runtime_error(ctx, "Failed to accept connection: %s", hml_sock_strerror(hml_sock_errno()));
    }

    // Create new socket for client connection
    SocketHandle *client_sock = malloc(sizeof(SocketHandle));
    if (!client_sock) {
        hml_closesocket(client_fd);
        return throw_runtime_error(ctx, "Memory allocation failed");
    }

    client_sock->fd = client_fd;
    client_sock->domain = sock->domain;
    client_sock->type = sock->type;
    client_sock->closed = 0;
    client_sock->listening = 0;
    client_sock->nonblocking = 0;
    client_sock->ref_count = 1;

    // Get client address and port based on address family
    if (sock->domain == AF_UNIX) {
        struct sockaddr_un *addr_un = (struct sockaddr_un *)&client_addr;
        if (client_len > offsetof(struct sockaddr_un, sun_path) && addr_un->sun_path[0] != '\0') {
            client_sock->address = strdup(addr_un->sun_path);
        } else {
            client_sock->address = strdup("");
        }
        if (!client_sock->address) {
            hml_closesocket(client_fd);
            free(client_sock);
            return throw_runtime_error(ctx, "Memory allocation failed for client address");
        }
        client_sock->port = 0;
    } else if (sock->domain == AF_INET6) {
        struct sockaddr_in6 *addr6 = (struct sockaddr_in6 *)&client_addr;
        char addr_str[INET6_ADDRSTRLEN];
        inet_ntop(AF_INET6, &addr6->sin6_addr, addr_str, sizeof(addr_str));
        client_sock->address = strdup(addr_str);
        if (!client_sock->address) {
            hml_closesocket(client_fd);
            free(client_sock);
            return throw_runtime_error(ctx, "Memory allocation failed for client address");
        }
        client_sock->port = ntohs(addr6->sin6_port);
    } else {
        struct sockaddr_in *addr4 = (struct sockaddr_in *)&client_addr;
        char addr_str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &addr4->sin_addr, addr_str, sizeof(addr_str));
        client_sock->address = strdup(addr_str);
        if (!client_sock->address) {
            hml_closesocket(client_fd);
            free(client_sock);
            return throw_runtime_error(ctx, "Memory allocation failed for client address");
        }
        client_sock->port = ntohs(addr4->sin_port);
    }

    return val_socket(client_sock);
}

// ========== CLIENT OPERATIONS ==========

// socket.connect(address: string, port: i32) -> null
static Value socket_method_connect(SocketHandle *sock, Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 2) {
        return throw_runtime_error(ctx, "connect() expects 2 arguments (address, port)");
    }

    if (args[0].type != VAL_STRING || !is_integer(args[1])) {
        return throw_runtime_error(ctx, "connect() expects (string address, integer port)");
    }

    if (sock->closed) {
        return throw_runtime_error(ctx, "Cannot connect closed socket");
    }

    const char *address = args[0].as.as_string->data;
    int port = value_to_int(args[1]);

    if (sock->domain == AF_UNIX) {
        // Unix domain socket - address is the socket path, port is ignored
        struct sockaddr_un addr_un;
        memset(&addr_un, 0, sizeof(addr_un));
        addr_un.sun_family = AF_UNIX;

        if (strlen(address) >= sizeof(addr_un.sun_path)) {
            return throw_runtime_error(ctx, "Unix socket path too long (max %zu): %s",
                    sizeof(addr_un.sun_path) - 1, address);
        }
        strncpy(addr_un.sun_path, address, sizeof(addr_un.sun_path) - 1);

        if (connect(sock->fd, (struct sockaddr *)&addr_un, sizeof(addr_un)) < 0) {
            return throw_runtime_error(ctx, "Failed to connect to unix socket '%s': %s",
                    address, hml_sock_strerror(hml_sock_errno()));
        }
    } else {
        // Use getaddrinfo for both IPv4 and IPv6 resolution
        struct addrinfo hints, *result;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = sock->domain;  // AF_INET or AF_INET6
        hints.ai_socktype = sock->type;

        char port_str[16];
        snprintf(port_str, sizeof(port_str), "%d", port);

        int gai_err = getaddrinfo(address, port_str, &hints, &result);
        if (gai_err != 0) {
            return throw_runtime_error(ctx, "Failed to resolve '%s': %s", address, gai_strerror(gai_err));
        }

        int connect_result = connect(sock->fd, result->ai_addr, result->ai_addrlen);
        freeaddrinfo(result);

        if (connect_result < 0) {
            return throw_runtime_error(ctx, "Failed to connect to %s:%d: %s",
                    address, port, hml_sock_strerror(hml_sock_errno()));
        }
    }

    // Store address and port
    if (sock->address) free(sock->address);
    sock->address = hml_xstrdup(address);
    sock->port = port;

    return val_null();
}

// ========== I/O OPERATIONS ==========

// socket.send(data: string | buffer) -> i32 (bytes sent)
static Value socket_method_send(SocketHandle *sock, Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 1) {
        return throw_runtime_error(ctx, "send() expects 1 argument (data)");
    }

    if (sock->closed) {
        return throw_runtime_error(ctx, "Cannot send on closed socket");
    }

    const void *data;
    size_t len;

    if (args[0].type == VAL_STRING) {
        String *str = args[0].as.as_string;
        data = str->data;
        len = str->length;
    } else if (args[0].type == VAL_BUFFER) {
        Buffer *buf = args[0].as.as_buffer;
        data = buf->data;
        len = buf->length;
    } else {
        return throw_runtime_error(ctx, "send() expects string or buffer argument");
    }

    ssize_t sent;
    do {
        sent = send(sock->fd, data, len, 0);
    } while (sent < 0 && hml_sock_errno() == HML_SOCK_EINTR);
    if (sent < 0) {
        // In non-blocking mode, EAGAIN/EWOULDBLOCK means socket buffer is full
        if (sock->nonblocking && HML_SOCK_WOULDBLOCK(hml_sock_errno())) {
            return val_i32(0);  // No bytes sent (would block)
        }
        return throw_runtime_error(ctx, "Failed to send data: %s", hml_sock_strerror(hml_sock_errno()));
    }

    return val_i32((int32_t)sent);
}

// socket.recv(size: i32) -> buffer | null (null if non-blocking and no data)
static Value socket_method_recv(SocketHandle *sock, Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 1) {
        return throw_runtime_error(ctx, "recv() expects 1 argument (size)");
    }

    if (!is_integer(args[0])) {
        return throw_runtime_error(ctx, "recv() size must be integer");
    }

    if (sock->closed) {
        return throw_runtime_error(ctx, "Cannot recv on closed socket");
    }

    int size = value_to_int(args[0]);
    if (size <= 0) {
        // Return empty buffer
        Buffer *buf = calloc(1, sizeof(Buffer));
        if (!buf) {
            return throw_runtime_error(ctx, "Memory allocation failed for buffer");
        }
        buf->data = malloc(1);
        if (!buf->data) {
            free(buf);
            return throw_runtime_error(ctx, "Memory allocation failed for buffer data");
        }
        buf->length = 0;
        buf->capacity = 0;
        buf->ref_count = 1;  // Start with 1 - caller owns the first reference
        atomic_store(&buf->freed, 0);  // Not freed
        return (Value){ .type = VAL_BUFFER, .as.as_buffer = buf };
    }

    void *data = malloc(size);
    if (!data) {
        return throw_runtime_error(ctx, "Memory allocation failed");
    }

    ssize_t received;
    do {
        received = recv(sock->fd, data, size, 0);
    } while (received < 0 && hml_sock_errno() == HML_SOCK_EINTR);
    if (received < 0) {
        // In non-blocking mode, EAGAIN/EWOULDBLOCK means no data available (not an error)
        if (sock->nonblocking && HML_SOCK_WOULDBLOCK(hml_sock_errno())) {
            free(data);
            return val_null();  // No data available
        }
        free(data);
        return throw_runtime_error(ctx, "Failed to receive data: %s", hml_sock_strerror(hml_sock_errno()));
    }

    // received == 0 means connection closed by peer
    if (received == 0) {
        free(data);
        // Return empty buffer to indicate EOF
        Buffer *buf = calloc(1, sizeof(Buffer));
        if (!buf) {
            return throw_runtime_error(ctx, "Memory allocation failed for buffer");
        }
        buf->data = malloc(1);
        if (!buf->data) {
            free(buf);
            return throw_runtime_error(ctx, "Memory allocation failed for buffer data");
        }
        buf->length = 0;
        buf->capacity = 0;
        buf->ref_count = 1;
        atomic_store(&buf->freed, 0);  // Not freed
        return (Value){ .type = VAL_BUFFER, .as.as_buffer = buf };
    }

    Buffer *buf = calloc(1, sizeof(Buffer));
    if (!buf) {
        free(data);
        return throw_runtime_error(ctx, "Memory allocation failed for buffer");
    }
    buf->data = data;
    buf->length = (int)received;
    buf->capacity = size;
    buf->ref_count = 1;  // Start with 1 - caller owns the first reference
    atomic_store(&buf->freed, 0);  // Not freed

    return (Value){ .type = VAL_BUFFER, .as.as_buffer = buf };
}

// ========== UDP OPERATIONS ==========

// socket.sendto(address: string, port: i32, data: string | buffer) -> i32
static Value socket_method_sendto(SocketHandle *sock, Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 3) {
        return throw_runtime_error(ctx, "sendto() expects 3 arguments (address, port, data)");
    }

    if (args[0].type != VAL_STRING || !is_integer(args[1])) {
        return throw_runtime_error(ctx, "sendto() expects (string address, integer port, data)");
    }

    if (sock->closed) {
        return throw_runtime_error(ctx, "Cannot sendto on closed socket");
    }

    const char *address = args[0].as.as_string->data;
    int port = value_to_int(args[1]);

    const void *data;
    size_t len;

    if (args[2].type == VAL_STRING) {
        String *str = args[2].as.as_string;
        data = str->data;
        len = str->length;
    } else if (args[2].type == VAL_BUFFER) {
        Buffer *buf = args[2].as.as_buffer;
        data = buf->data;
        len = buf->length;
    } else {
        return throw_runtime_error(ctx, "sendto() data must be string or buffer");
    }

    ssize_t sent;
    if (sock->domain == AF_UNIX) {
        struct sockaddr_un dest_un;
        memset(&dest_un, 0, sizeof(dest_un));
        dest_un.sun_family = AF_UNIX;

        if (strlen(address) >= sizeof(dest_un.sun_path)) {
            return throw_runtime_error(ctx, "Unix socket path too long (max %zu): %s",
                    sizeof(dest_un.sun_path) - 1, address);
        }
        strncpy(dest_un.sun_path, address, sizeof(dest_un.sun_path) - 1);

        do {
            sent = sendto(sock->fd, data, len, 0,
                    (struct sockaddr *)&dest_un, sizeof(dest_un));
        } while (sent < 0 && hml_sock_errno() == HML_SOCK_EINTR);
    } else if (sock->domain == AF_INET) {
        struct sockaddr_in dest_addr;
        memset(&dest_addr, 0, sizeof(dest_addr));
        dest_addr.sin_family = AF_INET;
        dest_addr.sin_port = htons(port);

        if (inet_pton(AF_INET, address, &dest_addr.sin_addr) != 1) {
            return throw_runtime_error(ctx, "Invalid IPv4 address: %s", address);
        }

        do {
            sent = sendto(sock->fd, data, len, 0,
                    (struct sockaddr *)&dest_addr, sizeof(dest_addr));
        } while (sent < 0 && hml_sock_errno() == HML_SOCK_EINTR);
    } else if (sock->domain == AF_INET6) {
        struct sockaddr_in6 dest_addr6;
        memset(&dest_addr6, 0, sizeof(dest_addr6));
        dest_addr6.sin6_family = AF_INET6;
        dest_addr6.sin6_port = htons(port);

        if (inet_pton(AF_INET6, address, &dest_addr6.sin6_addr) != 1) {
            return throw_runtime_error(ctx, "Invalid IPv6 address: %s", address);
        }

        do {
            sent = sendto(sock->fd, data, len, 0,
                    (struct sockaddr *)&dest_addr6, sizeof(dest_addr6));
        } while (sent < 0 && hml_sock_errno() == HML_SOCK_EINTR);
    } else {
        return throw_runtime_error(ctx, "Unsupported socket domain (use AF_INET, AF_INET6, or AF_UNIX)");
    }

    if (sent < 0) {
        return throw_runtime_error(ctx, "Failed to sendto %s:%d: %s",
                address, port, hml_sock_strerror(hml_sock_errno()));
    }

    return val_i32((int32_t)sent);
}

// socket.recvfrom(size: i32) -> { data: buffer, address: string, port: i32 }
static Value socket_method_recvfrom(SocketHandle *sock, Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 1) {
        return throw_runtime_error(ctx, "recvfrom() expects 1 argument (size)");
    }

    if (!is_integer(args[0])) {
        return throw_runtime_error(ctx, "recvfrom() size must be integer");
    }

    if (sock->closed) {
        return throw_runtime_error(ctx, "Cannot recvfrom on closed socket");
    }

    int size = value_to_int(args[0]);
    if (size <= 0) {
        return throw_runtime_error(ctx, "recvfrom() size must be positive");
    }

    void *data = malloc(size);
    if (!data) {
        return throw_runtime_error(ctx, "Memory allocation failed");
    }

    // Use sockaddr_storage to handle both IPv4 and IPv6
    struct sockaddr_storage src_addr;
    socklen_t addr_len = sizeof(src_addr);

    ssize_t received = recvfrom(sock->fd, data, size, 0,
            (struct sockaddr *)&src_addr, &addr_len);

    if (received < 0) {
        free(data);
        return throw_runtime_error(ctx, "Failed to recvfrom: %s", hml_sock_strerror(hml_sock_errno()));
    }

    // Create buffer with received data
    Buffer *buf = hml_xcalloc(1, sizeof(Buffer));
    buf->data = data;
    buf->length = (int)received;
    buf->capacity = size;
    buf->ref_count = 1;  // Start with 1 - caller owns the first reference
    atomic_store(&buf->freed, 0);  // Not freed

    // Get source address and port based on address family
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
    Object *result = object_new(NULL, 3);
    if (!result) {
        free(buf->data);
        free(buf);
        return throw_runtime_error(ctx, "Memory allocation failed for result object");
    }

    // Add data field
    Value data_val;
    data_val.type = VAL_BUFFER;
    data_val.as.as_buffer = buf;
    result->fields[result->num_fields].name = strdup("data");
    if (!result->fields[result->num_fields].name) {
        free(buf->data);
        free(buf);
        object_free(result);
        return throw_runtime_error(ctx, "Memory allocation failed for field name");
    }
    result->fields[result->num_fields].value = data_val;
    result->num_fields++;

    // Add address field
    result->fields[result->num_fields].name = strdup("address");
    if (!result->fields[result->num_fields].name) {
        free(buf->data);
        free(buf);
        object_free(result);
        return throw_runtime_error(ctx, "Memory allocation failed for field name");
    }
    result->fields[result->num_fields].value = val_string(addr_str);
    result->num_fields++;

    // Add port field
    result->fields[result->num_fields].name = strdup("port");
    if (!result->fields[result->num_fields].name) {
        free(buf->data);
        free(buf);
        object_free(result);
        return throw_runtime_error(ctx, "Memory allocation failed for field name");
    }
    result->fields[result->num_fields].value = val_i32(src_port);
    result->num_fields++;

    return val_object(result);
}

// ========== DNS RESOLUTION ==========

// dns_resolve(hostname: string) -> string (IP address)
Value builtin_dns_resolve(Value *args, int num_args, ExecutionContext *ctx) {
    // SANDBOX: Block DNS resolution when network access is restricted
    if (sandbox_is_restricted(ctx, HML_SANDBOX_RESTRICT_NETWORK)) {
        sandbox_error(ctx, "DNS resolution");
        return val_null();
    }

    hml_platform_init();  // WSAStartup on Windows; no-op elsewhere
    if (num_args != 1) {
        return throw_runtime_error(ctx, "dns_resolve() expects 1 argument (hostname)");
    }

    if (args[0].type != VAL_STRING) {
        return throw_runtime_error(ctx, "dns_resolve() hostname must be string");
    }

    const char *hostname = args[0].as.as_string->data;

    // Use getaddrinfo (thread-safe) instead of gethostbyname, which uses
    // static storage and can return entries with no addresses.
    struct addrinfo hints, *result = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int gai_err = getaddrinfo(hostname, NULL, &hints, &result);
    if (gai_err != 0 || !result) {
        if (result) freeaddrinfo(result);
        return throw_runtime_error(ctx, "Failed to resolve hostname '%s': %s",
                hostname, gai_err != 0 ? gai_strerror(gai_err) : "no addresses");
    }

    char ip[INET_ADDRSTRLEN];
    struct sockaddr_in *addr = (struct sockaddr_in *)result->ai_addr;
    if (!inet_ntop(AF_INET, &addr->sin_addr, ip, sizeof(ip))) {
        freeaddrinfo(result);
        return throw_runtime_error(ctx, "Failed to resolve hostname '%s'", hostname);
    }
    freeaddrinfo(result);

    return val_string(ip);
}

// ========== SOCKET OPTIONS ==========

// socket.setsockopt(level: i32, option: i32, value: i32) -> null
static Value socket_method_setsockopt(SocketHandle *sock, Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 3) {
        return throw_runtime_error(ctx, "setsockopt() expects 3 arguments (level, option, value)");
    }

    if (!is_integer(args[0]) || !is_integer(args[1]) || !is_integer(args[2])) {
        return throw_runtime_error(ctx, "setsockopt() arguments must be integers");
    }

    if (sock->closed) {
        return throw_runtime_error(ctx, "Cannot setsockopt on closed socket");
    }

    int level = value_to_int(args[0]);
    int option = value_to_int(args[1]);
    int value = value_to_int(args[2]);

    // winsock declares optval as const char *
    if (setsockopt(sock->fd, level, option, (const void *)&value, sizeof(value)) < 0) {
        return throw_runtime_error(ctx, "Failed to set socket option: %s", hml_sock_strerror(hml_sock_errno()));
    }

    return val_null();
}

// socket.set_timeout(seconds: f64) -> null
static Value socket_method_set_timeout(SocketHandle *sock, Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 1) {
        return throw_runtime_error(ctx, "set_timeout() expects 1 argument (seconds)");
    }

    if (!is_numeric(args[0])) {
        return throw_runtime_error(ctx, "set_timeout() timeout must be numeric");
    }

    if (sock->closed) {
        return throw_runtime_error(ctx, "Cannot set_timeout on closed socket");
    }

    double seconds = value_to_float(args[0]);
    if (!(seconds >= 0)) {  // also rejects NaN
        return throw_runtime_error(ctx, "set_timeout() timeout must be non-negative");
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
        return throw_runtime_error(ctx, "Failed to set receive timeout: %s", hml_sock_strerror(hml_sock_errno()));
    }

    if (setsockopt(sock->fd, SOL_SOCKET, SO_SNDTIMEO, (const void *)&timeout, sizeof(timeout)) < 0) {
        return throw_runtime_error(ctx, "Failed to set send timeout: %s", hml_sock_strerror(hml_sock_errno()));
    }

    return val_null();
}

// socket.set_nonblocking(enable: bool) -> null
static Value socket_method_set_nonblocking(SocketHandle *sock, Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 1) {
        return throw_runtime_error(ctx, "set_nonblocking() expects 1 argument (bool)");
    }

    if (args[0].type != VAL_BOOL) {
        return throw_runtime_error(ctx, "set_nonblocking() argument must be boolean");
    }

    if (sock->closed) {
        return throw_runtime_error(ctx, "Cannot set_nonblocking on closed socket");
    }

    int enable = args[0].as.as_bool;

#ifdef _WIN32
    u_long nonblocking_mode = enable ? 1 : 0;
    if (ioctlsocket(sock->fd, FIONBIO, &nonblocking_mode) != 0) {
        return throw_runtime_error(ctx, "Failed to set socket flags: %s", hml_sock_strerror(hml_sock_errno()));
    }
#else
    int flags = fcntl(sock->fd, F_GETFL, 0);
    if (flags < 0) {
        return throw_runtime_error(ctx, "Failed to get socket flags: %s", hml_sock_strerror(hml_sock_errno()));
    }

    if (enable) {
        flags |= O_NONBLOCK;
    } else {
        flags &= ~O_NONBLOCK;
    }

    if (fcntl(sock->fd, F_SETFL, flags) < 0) {
        return throw_runtime_error(ctx, "Failed to set socket flags: %s", hml_sock_strerror(hml_sock_errno()));
    }
#endif

    sock->nonblocking = enable;
    return val_null();
}

// ========== RESOURCE MANAGEMENT ==========

// socket.close() -> null (idempotent)
static Value socket_method_close(SocketHandle *sock, Value *args, int num_args, ExecutionContext *ctx) {
    (void)args;  // Unused parameter
    if (num_args != 0) {
        return throw_runtime_error(ctx, "close() expects no arguments");
    }

    // Idempotent - safe to call multiple times
    if (!sock->closed && sock->fd >= 0) {
        hml_closesocket(sock->fd);
        sock->fd = -1;
        sock->closed = 1;
    }

    return val_null();
}

// ========== SOCKET PROPERTY ACCESS ==========

// Get socket properties (read-only)
Value get_socket_property(SocketHandle *sock, const char *property, ExecutionContext *ctx) {
    if (strcmp(property, "address") == 0) {
        if (sock->address) {
            return val_string(sock->address);
        }
        return val_null();
    }

    if (strcmp(property, "port") == 0) {
        return val_i32(sock->port);
    }

    if (strcmp(property, "closed") == 0) {
        return val_bool(sock->closed);
    }

    if (strcmp(property, "fd") == 0) {
        return val_i32(sock->fd);
    }

    if (strcmp(property, "nonblocking") == 0) {
        return val_bool(sock->nonblocking);
    }

    return throw_runtime_error(ctx, "Socket has no property '%s'", property);
}

// ========== SOCKET METHOD DISPATCH ==========

Value call_socket_method(SocketHandle *sock, const char *method, Value *args, int num_args, ExecutionContext *ctx) {
    // Server operations
    if (strcmp(method, "bind") == 0) {
        return socket_method_bind(sock, args, num_args, ctx);
    }
    if (strcmp(method, "listen") == 0) {
        return socket_method_listen(sock, args, num_args, ctx);
    }
    if (strcmp(method, "accept") == 0) {
        return socket_method_accept(sock, args, num_args, ctx);
    }

    // Client operations
    if (strcmp(method, "connect") == 0) {
        return socket_method_connect(sock, args, num_args, ctx);
    }

    // I/O operations
    if (strcmp(method, "send") == 0) {
        return socket_method_send(sock, args, num_args, ctx);
    }
    if (strcmp(method, "recv") == 0) {
        return socket_method_recv(sock, args, num_args, ctx);
    }

    // UDP operations
    if (strcmp(method, "sendto") == 0) {
        return socket_method_sendto(sock, args, num_args, ctx);
    }
    if (strcmp(method, "recvfrom") == 0) {
        return socket_method_recvfrom(sock, args, num_args, ctx);
    }

    // Socket options
    if (strcmp(method, "setsockopt") == 0) {
        return socket_method_setsockopt(sock, args, num_args, ctx);
    }
    if (strcmp(method, "set_timeout") == 0) {
        return socket_method_set_timeout(sock, args, num_args, ctx);
    }
    if (strcmp(method, "set_nonblocking") == 0) {
        return socket_method_set_nonblocking(sock, args, num_args, ctx);
    }

    // Resource management
    if (strcmp(method, "close") == 0) {
        return socket_method_close(sock, args, num_args, ctx);
    }

    return throw_runtime_error(ctx, "Socket has no method '%s'", method);
}

// ========== POLL OPERATIONS ==========

// Helper to extract file descriptor from a value
static int get_fd_from_value(Value val) {
    if (val.type == VAL_SOCKET) {
        SocketHandle *s = val.as.as_socket;
        return (s && !s->closed) ? s->fd : -1;
    }
    if (val.type == VAL_FILE) {
        FileHandle *f = val.as.as_file;
        return (f && !f->closed && f->fp) ? fileno(f->fp) : -1;
    }
    return -1;
}

// poll(fds: array<{fd, events}>, timeout_ms: i32) -> array<{fd, revents}>
// Wait for I/O events on multiple file descriptors
Value builtin_poll(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 2) {
        ctx->exception_state.exception_value = val_string("poll() expects 2 arguments (fds, timeout_ms)");
        ctx->exception_state.is_throwing = 1;
        return val_null();
    }

    if (args[0].type != VAL_ARRAY) {
        ctx->exception_state.exception_value = val_string("poll() first argument must be array");
        ctx->exception_state.is_throwing = 1;
        return val_null();
    }

    if (!is_integer(args[1])) {
        ctx->exception_state.exception_value = val_string("poll() second argument must be integer (timeout_ms)");
        ctx->exception_state.is_throwing = 1;
        return val_null();
    }

    Array *fds_arr = args[0].as.as_array;
    int timeout_ms = value_to_int(args[1]);

    if (fds_arr->length == 0) {
        // Return empty array
        return val_array(array_new());
    }

    // Build pollfd array
    struct pollfd *pfds = malloc(sizeof(struct pollfd) * fds_arr->length);
    if (!pfds) {
        ctx->exception_state.exception_value = val_string("poll() memory allocation failed");
        ctx->exception_state.is_throwing = 1;
        return val_null();
    }

    // Store original values for return
    Value *original_fds = malloc(sizeof(Value) * fds_arr->length);
    if (!original_fds) {
        free(pfds);
        ctx->exception_state.exception_value = val_string("poll() memory allocation failed");
        ctx->exception_state.is_throwing = 1;
        return val_null();
    }

    for (int i = 0; i < fds_arr->length; i++) {
        Value item = fds_arr->elements[i];

        if (item.type != VAL_OBJECT) {
            free(pfds);
            free(original_fds);
            ctx->exception_state.exception_value = val_string("poll() array elements must be objects with 'fd' and 'events'");
            ctx->exception_state.is_throwing = 1;
            return val_null();
        }

        Object *obj = item.as.as_object;

        // Find fd field
        Value fd_val = val_null();
        Value events_val = val_null();
        for (int j = 0; j < obj->num_fields; j++) {
            if (strcmp(obj->fields[j].name, "fd") == 0) {
                fd_val = obj->fields[j].value;
            } else if (strcmp(obj->fields[j].name, "events") == 0) {
                events_val = obj->fields[j].value;
            }
        }

        int fd = get_fd_from_value(fd_val);
        if (fd < 0) {
            free(pfds);
            free(original_fds);
            ctx->exception_state.exception_value = val_string("poll() fd must be a socket or file");
            ctx->exception_state.is_throwing = 1;
            return val_null();
        }

        if (!is_integer(events_val)) {
            free(pfds);
            free(original_fds);
            ctx->exception_state.exception_value = val_string("poll() events must be an integer");
            ctx->exception_state.is_throwing = 1;
            return val_null();
        }

        pfds[i].fd = fd;
        pfds[i].events = (short)value_to_int(events_val);
        pfds[i].revents = 0;
        original_fds[i] = fd_val;
        value_retain(original_fds[i]);
    }

    // Call poll
    int result = poll(pfds, fds_arr->length, timeout_ms);

    if (result < 0) {
        for (int i = 0; i < fds_arr->length; i++) {
            value_release(original_fds[i]);
        }
        free(pfds);
        free(original_fds);
        char err_msg[256];
        snprintf(err_msg, sizeof(err_msg), "poll() failed: %s", hml_sock_strerror(hml_sock_errno()));
        ctx->exception_state.exception_value = val_string(err_msg);
        ctx->exception_state.is_throwing = 1;
        return val_null();
    }

    // Build result array with only fds that have events
    Array *result_arr = array_new();

    for (int i = 0; i < fds_arr->length; i++) {
        if (pfds[i].revents != 0) {
            // Create result object { fd, revents }
            Object *res_obj = object_new(NULL, 2);
            if (!res_obj) {
                // Cleanup on allocation failure
                for (int j = 0; j < fds_arr->length; j++) {
                    value_release(original_fds[j]);
                }
                free(pfds);
                free(original_fds);
                array_free(result_arr);
                return throw_runtime_error(ctx, "Memory allocation failed for poll result");
            }

            res_obj->fields[0].name = strdup("fd");
            if (!res_obj->fields[0].name) {
                object_free(res_obj);
                for (int j = 0; j < fds_arr->length; j++) {
                    value_release(original_fds[j]);
                }
                free(pfds);
                free(original_fds);
                array_free(result_arr);
                return throw_runtime_error(ctx, "Memory allocation failed for field name");
            }
            res_obj->fields[0].value = original_fds[i];
            value_retain(original_fds[i]);
            res_obj->num_fields = 1;

            res_obj->fields[1].name = strdup("revents");
            if (!res_obj->fields[1].name) {
                object_free(res_obj);
                for (int j = 0; j < fds_arr->length; j++) {
                    value_release(original_fds[j]);
                }
                free(pfds);
                free(original_fds);
                array_free(result_arr);
                return throw_runtime_error(ctx, "Memory allocation failed for field name");
            }
            res_obj->fields[1].value = val_i32(pfds[i].revents);
            res_obj->num_fields = 2;

            Value obj_val = val_object(res_obj);
            array_push(result_arr, obj_val);
            value_release(obj_val);  // array_push retains, so release our reference
        }
    }

    // Cleanup
    for (int i = 0; i < fds_arr->length; i++) {
        value_release(original_fds[i]);
    }
    free(pfds);
    free(original_fds);

    // Ownership of array transfers to caller via return value
    return val_array(result_arr);
}
