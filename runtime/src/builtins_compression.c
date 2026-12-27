/* Hemlock runtime - zlib and gzip compression. WASM uses wasm_shim.c. */
#include "builtins_internal.h"

#ifndef __EMSCRIPTEN__
#ifdef HML_HAVE_ZLIB

#include <pthread.h>

enum { ZLIB_BITS = 15, GZIP_BITS = 15 + 16 };

// One pair per wrapper per thread. Keep only the last deflate level for
// each wrapper to bound memory use when callers vary compression levels.
typedef struct {
    z_stream deflater;
    z_stream inflater;
    int level;
} CompressionStreams;

static pthread_key_t streams_key;
static pthread_once_t streams_once = PTHREAD_ONCE_INIT;
static int streams_ready;

static void free_streams(void *ptr) {
    CompressionStreams *streams = ptr;
    for (int i = 0; i < 2; i++) {
        if (streams[i].deflater.state) deflateEnd(&streams[i].deflater);
        if (streams[i].inflater.state) inflateEnd(&streams[i].inflater);
    }
    free(streams);
}

// Returning from main skips POSIX thread-specific data destructors.
static void free_main_streams(void) {
    void *ptr = pthread_getspecific(streams_key);
    if (ptr) {
        pthread_setspecific(streams_key, NULL);
        free_streams(ptr);
    }
}

static void init_streams_key(void) {
    if (pthread_key_create(&streams_key, free_streams) != 0) return;
    if (atexit(free_main_streams) != 0) {
        pthread_key_delete(streams_key);
        return;
    }
    streams_ready = 1;
}

static CompressionStreams *get_streams(int window_bits) {
    pthread_once(&streams_once, init_streams_key);
    if (!streams_ready) hml_runtime_error("Cannot initialize compression cache");

    CompressionStreams *streams = pthread_getspecific(streams_key);
    if (!streams) {
        streams = calloc(2, sizeof(*streams));
        if (!streams || pthread_setspecific(streams_key, streams) != 0) {
            free(streams);
            hml_runtime_error("Cannot allocate compression cache");
        }
    }
    return &streams[window_bits == GZIP_BITS];
}

static z_stream *get_deflater(int window_bits, int level, const char *fn) {
    CompressionStreams *streams = get_streams(window_bits);
    z_stream *z = &streams->deflater;
    if (z->state) {
        if (streams->level == level && deflateReset(z) == Z_OK) return z;
        deflateEnd(z);
        memset(z, 0, sizeof(*z));
    }
    if (deflateInit2(z, level, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        hml_runtime_error("%s() initialization failed", fn);
    }
    streams->level = level;
    return z;
}

static z_stream *get_inflater(int window_bits, const char *fn) {
    z_stream *z = &get_streams(window_bits)->inflater;
    if (z->state) {
        if (inflateReset(z) == Z_OK) return z;
        inflateEnd(z);
        memset(z, 0, sizeof(*z));
    }
    if (inflateInit2(z, window_bits) != Z_OK) {
        hml_runtime_error("%s() initialization failed", fn);
    }
    return z;
}

static HmlValue compress_string(HmlValue data, HmlValue level_val, int window_bits) {
    const char *fn = window_bits == GZIP_BITS ? "gzip_compress" : "zlib_compress";
    if (data.type != HML_VAL_STRING || !data.as.as_string) {
        hml_runtime_error("%s() first argument must be string", fn);
    }
    int level = hml_to_i32(level_val);
    if (level < -1 || level > 9) hml_runtime_error("%s() level must be -1 to 9", fn);

    HmlString *str = data.as.as_string;
    if (str->length == 0) {
        // Match the interpreter's empty zlib buffer and fixed gzip member.
        if (window_bits == ZLIB_BITS) return hml_val_buffer(0);
        static const unsigned char empty_gzip[] = {
            0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff,
            0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
        };
        HmlValue buf = hml_val_buffer_uninit(sizeof(empty_gzip));
        if (buf.type != HML_VAL_BUFFER) hml_runtime_error("%s() memory allocation failed", fn);
        memcpy(buf.as.as_buffer->data, empty_gzip, sizeof(empty_gzip));
        return buf;
    }

    z_stream *z = get_deflater(window_bits, level, fn);
    uLong bound = deflateBound(z, str->length);
    if (bound > UINT_MAX) hml_runtime_error("%s() input too large", fn);
    Bytef *dest = malloc(bound);
    if (!dest) hml_runtime_error("%s() memory allocation failed", fn);

    z->next_in = (Bytef *)str->data;
    z->avail_in = str->length;
    z->next_out = dest;
    z->avail_out = (uInt)bound;
    int ret = deflate(z, Z_FINISH);
    z->next_in = NULL;
    z->next_out = NULL;
    if (ret != Z_STREAM_END || z->total_out > INT32_MAX) {
        free(dest);
        hml_runtime_error("%s() compression failed", fn);
    }

    // Only publish the bytes deflate actually produced.
    HmlValue result = hml_val_buffer_uninit((int32_t)z->total_out);
    if (result.type != HML_VAL_BUFFER) {
        free(dest);
        hml_runtime_error("%s() memory allocation failed", fn);
    }
    memcpy(result.as.as_buffer->data, dest, z->total_out);
    free(dest);
    return result;
}

static HmlValue decompress_buffer(HmlValue data, HmlValue max_size_val, int window_bits) {
    const char *fn = window_bits == GZIP_BITS ? "gzip_decompress" : "zlib_decompress";
    if (data.type != HML_VAL_BUFFER || !data.as.as_buffer) {
        hml_runtime_error("%s() first argument must be buffer", fn);
    }
    int64_t limit = hml_to_i64(max_size_val);
    if (limit <= 0) {
        hml_runtime_error("%s() max_size must be positive, got %lld", fn, (long long)limit);
    }
    // Leave room for the terminator in the signed string capacity.
    uInt max_size = limit >= INT32_MAX ? INT32_MAX - 1 : (uInt)limit;
    HmlBuffer *buf = data.as.as_buffer;
    if (buf->length == 0) {
        if (window_bits == ZLIB_BITS) return hml_val_string("");
        hml_runtime_error("gzip_decompress() requires non-empty input");
    }
    Bytef *src = buf->data;
    if (window_bits == GZIP_BITS && (buf->length < 10 || src[0] != 0x1f || src[1] != 0x8b)) {
        hml_runtime_error("gzip_decompress() invalid gzip data");
    }

    z_stream *z = get_inflater(window_bits, fn);
    // Grow on demand instead of allocating the default 10 MiB on every call.
    uInt capacity = max_size < 4096 ? max_size : 4096;
    char *dest = malloc(capacity + 1);
    if (!dest) hml_runtime_error("%s() memory allocation failed", fn);
    z->next_in = src;
    z->avail_in = buf->length;
    int ret;
    for (;;) {
        z->next_out = (Bytef *)dest + z->total_out;
        z->avail_out = capacity - z->total_out;
        ret = inflate(z, Z_FINISH);
        if ((ret != Z_OK && ret != Z_BUF_ERROR) || z->avail_out != 0 || capacity == max_size) break;

        capacity = capacity > max_size / 2 ? max_size : capacity * 2;
        char *larger = realloc(dest, capacity + 1);
        if (!larger) {
            ret = Z_MEM_ERROR;
            break;
        }
        dest = larger;
    }
    z->next_in = NULL;
    z->next_out = NULL;
    if (ret != Z_STREAM_END) {
        free(dest);
        if (ret == Z_MEM_ERROR) hml_runtime_error("%s() memory allocation failed", fn);
        hml_runtime_error("%s() decompression failed", fn);
    }

    int len = (int)z->total_out;
    dest[len] = '\0';
    if (len > HML_SSO_THRESHOLD && (uInt)len < capacity / 2) {
        char *smaller = realloc(dest, len + 1);
        if (smaller) {
            dest = smaller;
            capacity = len;
        }
    }
    return hml_val_string_owned(dest, len, capacity + 1);
}

HmlValue hml_zlib_compress(HmlValue data, HmlValue level) {
    return compress_string(data, level, ZLIB_BITS);
}

HmlValue hml_gzip_compress(HmlValue data, HmlValue level) {
    return compress_string(data, level, GZIP_BITS);
}

HmlValue hml_zlib_decompress(HmlValue data, HmlValue max_size) {
    return decompress_buffer(data, max_size, ZLIB_BITS);
}

HmlValue hml_gzip_decompress(HmlValue data, HmlValue max_size) {
    return decompress_buffer(data, max_size, GZIP_BITS);
}

// zlib_compress_bound(source_len: i64) -> i64
HmlValue hml_zlib_compress_bound(HmlValue source_len_val) {
    // Read through the type tag since callers also pass i32 literals.
    int64_t len = hml_to_i64(source_len_val);
    if (len < 0) {
        hml_runtime_error("zlib_compress_bound() source_len must not be negative, got %lld",
                          (long long)len);
    }
    uLong source_len = (uLong)len;
    uLong bound = compressBound(source_len);
    return hml_val_i64((int64_t)bound);
}

// crc32(data: buffer) -> u32
HmlValue hml_crc32_val(HmlValue data) {
    if (data.type != HML_VAL_BUFFER || !data.as.as_buffer) {
        hml_runtime_error("crc32() argument must be buffer");
    }

    HmlBuffer *buf = data.as.as_buffer;
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, (const Bytef *)buf->data, buf->length);

    return hml_val_u32((uint32_t)crc);
}

// adler32(data: buffer) -> u32
HmlValue hml_adler32_val(HmlValue data) {
    if (data.type != HML_VAL_BUFFER || !data.as.as_buffer) {
        hml_runtime_error("adler32() argument must be buffer");
    }

    HmlBuffer *buf = data.as.as_buffer;
    uLong adler = adler32(0L, Z_NULL, 0);
    adler = adler32(adler, (const Bytef *)buf->data, buf->length);

    return hml_val_u32((uint32_t)adler);
}

#else /* !HML_HAVE_ZLIB */

// Stub implementations when zlib is not available
HmlValue hml_zlib_compress(HmlValue data, HmlValue level_val) {
    (void)data; (void)level_val;
    hml_runtime_error("zlib_compress() not available - zlib not installed");
}

HmlValue hml_zlib_decompress(HmlValue data, HmlValue max_size_val) {
    (void)data; (void)max_size_val;
    hml_runtime_error("zlib_decompress() not available - zlib not installed");
}

HmlValue hml_gzip_compress(HmlValue data, HmlValue level_val) {
    (void)data; (void)level_val;
    hml_runtime_error("gzip_compress() not available - zlib not installed");
}

HmlValue hml_gzip_decompress(HmlValue data, HmlValue max_size_val) {
    (void)data; (void)max_size_val;
    hml_runtime_error("gzip_decompress() not available - zlib not installed");
}

HmlValue hml_zlib_compress_bound(HmlValue source_len_val) {
    (void)source_len_val;
    hml_runtime_error("zlib_compress_bound() not available - zlib not installed");
}

HmlValue hml_crc32_val(HmlValue data) {
    (void)data;
    hml_runtime_error("crc32() not available - zlib not installed");
}

HmlValue hml_adler32_val(HmlValue data) {
    (void)data;
    hml_runtime_error("adler32() not available - zlib not installed");
}

#endif /* HML_HAVE_ZLIB */

// Compression builtin wrappers
HmlValue hml_builtin_zlib_compress(HmlClosureEnv *env, HmlValue data, HmlValue level) {
    (void)env;
    return hml_zlib_compress(data, level);
}

HmlValue hml_builtin_zlib_decompress(HmlClosureEnv *env, HmlValue data, HmlValue max_size) {
    (void)env;
    return hml_zlib_decompress(data, max_size);
}

HmlValue hml_builtin_gzip_compress(HmlClosureEnv *env, HmlValue data, HmlValue level) {
    (void)env;
    return hml_gzip_compress(data, level);
}

HmlValue hml_builtin_gzip_decompress(HmlClosureEnv *env, HmlValue data, HmlValue max_size) {
    (void)env;
    return hml_gzip_decompress(data, max_size);
}

HmlValue hml_builtin_zlib_compress_bound(HmlClosureEnv *env, HmlValue source_len) {
    (void)env;
    return hml_zlib_compress_bound(source_len);
}

HmlValue hml_builtin_crc32(HmlClosureEnv *env, HmlValue data) {
    (void)env;
    return hml_crc32_val(data);
}

HmlValue hml_builtin_adler32(HmlClosureEnv *env, HmlValue data) {
    (void)env;
    return hml_adler32_val(data);
}

#endif /* !__EMSCRIPTEN__ */
