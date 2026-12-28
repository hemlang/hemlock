/*
 * Hemlock Runtime Library - Crypto Operations
 *
 * Cryptographic functions (SHA, MD5, ECDSA).
 *
 * WASM: This entire file is excluded when building for Emscripten.
 * Stub implementations are provided in wasm_shim.c.
 */

#include "hemlock_alloc.h"
#include "builtins_internal.h"

// ========== CSPRNG (available on every build — not OpenSSL-gated) ==========

#ifdef _WIN32
#include "hemlock_compat.h"
#else
#include <fcntl.h>
#include <unistd.h>
#endif

// __random_bytes(n: i32) -> buffer
// Cryptographically secure random bytes: BCryptGenRandom on Windows,
// /dev/urandom elsewhere (Emscripten emulates it via getRandomValues).
HmlValue hml_random_bytes(HmlValue size_val) {
    int64_t size;
    if (size_val.type == HML_VAL_I32) {
        size = size_val.as.as_i32;
    } else if (size_val.type == HML_VAL_I64) {
        size = size_val.as.as_i64;
    } else {
        hml_runtime_error("__random_bytes() size must be an integer");
    }
    if (size <= 0 || size > INT32_MAX) {
        hml_runtime_error("__random_bytes() size must be positive");
    }

    HmlValue result = hml_val_buffer((int32_t)size);
    HmlBuffer *buf = result.as.as_buffer;

#ifdef _WIN32
    if (hml_win32_random(buf->data, (size_t)size) != 0) {
        hml_runtime_error("__random_bytes() failed to gather entropy");
    }
#else
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) {
        hml_runtime_error("__random_bytes() failed to open /dev/urandom");
    }
    size_t total = 0;
    while (total < (size_t)size) {
        ssize_t n = read(fd, (char *)buf->data + total, (size_t)size - total);
        if (n <= 0) {
            close(fd);
            hml_runtime_error("__random_bytes() failed to gather entropy");
        }
        total += (size_t)n;
    }
    close(fd);
#endif

    return result;
}

HmlValue hml_builtin_random_bytes(HmlClosureEnv *env, HmlValue size_val) {
    (void)env;
    return hml_random_bytes(size_val);
}

#ifndef __EMSCRIPTEN__

#include <stdatomic.h>

// ========== CRYPTOGRAPHIC HASH FUNCTIONS (OpenSSL / Windows CNG) ==========

#if !defined(HEMLOCK_NO_OPENSSL) || defined(_WIN32)

// Helper: Convert bytes to hexadecimal string
static HmlValue bytes_to_hex_string(const unsigned char *bytes, size_t len) {
    static const char hex_chars[] = "0123456789abcdef";
    char *hex = malloc(len * 2 + 1);
    if (!hex) return hml_val_string("");

    for (size_t i = 0; i < len; i++) {
        hex[i * 2] = hex_chars[(bytes[i] >> 4) & 0x0F];
        hex[i * 2 + 1] = hex_chars[bytes[i] & 0x0F];
    }
    hex[len * 2] = '\0';

    HmlValue result = hml_val_string(hex);
    free(hex);
    return result;
}

#endif /* !HEMLOCK_NO_OPENSSL || _WIN32 */

#ifndef HEMLOCK_NO_OPENSSL

// SHA-1 hash - returns hex string
// WARNING: SHA-1 is cryptographically weak, use only for legacy compatibility
HmlValue hml_hash_sha1(HmlValue input) {
    if (input.type != HML_VAL_STRING) {
        hml_runtime_error("sha1() requires string argument");
    }

    const char *data = input.as.as_string->data;
    size_t len = input.as.as_string->length;

    unsigned char hash[SHA_DIGEST_LENGTH];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    SHA1((const unsigned char *)data, len, hash);
#pragma GCC diagnostic pop

    return bytes_to_hex_string(hash, SHA_DIGEST_LENGTH);
}

// SHA-256 hash - returns hex string
HmlValue hml_hash_sha256(HmlValue input) {
    if (input.type != HML_VAL_STRING) {
        hml_runtime_error("sha256() requires string argument");
    }

    const char *data = input.as.as_string->data;
    size_t len = input.as.as_string->length;

    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256((const unsigned char *)data, len, hash);

    return bytes_to_hex_string(hash, SHA256_DIGEST_LENGTH);
}

// SHA-512 hash - returns hex string
HmlValue hml_hash_sha512(HmlValue input) {
    if (input.type != HML_VAL_STRING) {
        hml_runtime_error("sha512() requires string argument");
    }

    const char *data = input.as.as_string->data;
    size_t len = input.as.as_string->length;

    unsigned char hash[SHA512_DIGEST_LENGTH];
    SHA512((const unsigned char *)data, len, hash);

    return bytes_to_hex_string(hash, SHA512_DIGEST_LENGTH);
}

// MD5 hash - returns hex string
HmlValue hml_hash_md5(HmlValue input) {
    if (input.type != HML_VAL_STRING) {
        hml_runtime_error("md5() requires string argument");
    }

    const char *data = input.as.as_string->data;
    size_t len = input.as.as_string->length;

    unsigned char hash[MD5_DIGEST_LENGTH];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    MD5((const unsigned char *)data, len, hash);
#pragma GCC diagnostic pop

    return bytes_to_hex_string(hash, MD5_DIGEST_LENGTH);
}

#elif defined(_WIN32)

/* Windows without OpenSSL: hashes are backed by Windows CNG (bcrypt.dll)
   via hml_win32_hash() in src/shared/platform_win32.c (compiled into the
   runtime library). ECDSA stays stubbed below. */

#include "hemlock_compat.h"

static HmlValue cng_hash_value(const char *name, const char *alg, HmlValue input) {
    if (input.type != HML_VAL_STRING) {
        hml_runtime_error("%s() requires string argument", name);
    }

    HmlString *str = input.as.as_string;
    unsigned char hash[HML_WIN32_DIGEST_MAX];
    int digest_len = hml_win32_hash(alg, str->data, str->length, hash, sizeof(hash));
    if (digest_len < 0) {
        hml_runtime_error("%s() hashing failed", name);
    }

    return bytes_to_hex_string(hash, (size_t)digest_len);
}

HmlValue hml_hash_sha1(HmlValue input) {
    return cng_hash_value("sha1", "sha1", input);
}

HmlValue hml_hash_sha256(HmlValue input) {
    return cng_hash_value("sha256", "sha256", input);
}

HmlValue hml_hash_sha512(HmlValue input) {
    return cng_hash_value("sha512", "sha512", input);
}

HmlValue hml_hash_md5(HmlValue input) {
    return cng_hash_value("md5", "md5", input);
}

#else /* HEMLOCK_NO_OPENSSL && !_WIN32 */

// Stub implementations when OpenSSL is not available
HmlValue hml_hash_sha1(HmlValue input) {
    (void)input;
    hml_runtime_error("sha1() is not available in this build (no OpenSSL)");
}

HmlValue hml_hash_sha256(HmlValue input) {
    (void)input;
    hml_runtime_error("sha256() is not available in this build (no OpenSSL)");
}

HmlValue hml_hash_sha512(HmlValue input) {
    (void)input;
    hml_runtime_error("sha512() is not available in this build (no OpenSSL)");
}

HmlValue hml_hash_md5(HmlValue input) {
    (void)input;
    hml_runtime_error("md5() is not available in this build (no OpenSSL)");
}

#endif /* HEMLOCK_NO_OPENSSL */

// Builtin wrappers for function-as-value usage
HmlValue hml_builtin_hash_sha1(HmlClosureEnv *env, HmlValue input) {
    (void)env;
    return hml_hash_sha1(input);
}

HmlValue hml_builtin_hash_sha256(HmlClosureEnv *env, HmlValue input) {
    (void)env;
    return hml_hash_sha256(input);
}

HmlValue hml_builtin_hash_sha512(HmlClosureEnv *env, HmlValue input) {
    (void)env;
    return hml_hash_sha512(input);
}

HmlValue hml_builtin_hash_md5(HmlClosureEnv *env, HmlValue input) {
    (void)env;
    return hml_hash_md5(input);
}

// ========== ECDSA OPERATIONS ==========

#ifndef HEMLOCK_NO_OPENSSL

// Helper: Create an object with keypair fields
static HmlValue create_keypair_object(void *pkey) {
    HmlObject *obj = hml_xmalloc(sizeof(HmlObject));
    obj->type_name = NULL;
    obj->capacity = 2;
    obj->fields = hml_xmalloc(sizeof(HmlFieldEntry) * 2);
    obj->num_fields = 0;
    obj->ref_count = 1;
    atomic_store(&obj->freed, 0);
    obj->hash_table = NULL;  // Lazy initialization
    obj->hash_capacity = 0;
    obj->is_pooled = 0;
    obj->shape = NULL;

    obj->fields[0].name = hml_xstrdup("private_key");
    obj->fields[0].value = hml_val_ptr(pkey);
    obj->num_fields++;
    obj->fields[1].name = hml_xstrdup("public_key");
    obj->fields[1].value = hml_val_ptr(pkey);
    obj->num_fields++;

    HmlValue result;
    result.type = HML_VAL_OBJECT;
    result.as.as_object = obj;
    return result;
}

// Helper: Get field value from object
static HmlValue object_get_field_rt(HmlObject *obj, const char *name) {
    for (int i = 0; i < obj->num_fields; i++) {
        if (obj->fields[i].name && strcmp(obj->fields[i].name, name) == 0) {
            return obj->fields[i].value;
        }
    }
    return hml_val_null();
}

// Generate ECDSA key pair
HmlValue hml_ecdsa_generate_key(HmlValue curve_arg) {
    const char *curve_name = "prime256v1";  // Default P-256

    if (curve_arg.type == HML_VAL_STRING) {
        HmlString *s = curve_arg.as.as_string;
        curve_name = s->data;
    }

    // Use EVP_EC_gen (OpenSSL 3.0+ non-variadic API)
    EVP_PKEY *pkey = EVP_EC_gen(curve_name);

    if (!pkey) {
        ERR_clear_error();
        hml_runtime_error("__ecdsa_generate_key() failed for curve: %s", curve_name);
    }

    return create_keypair_object(pkey);
}

// Free ECDSA key pair
HmlValue hml_ecdsa_free_key(HmlValue keypair) {
    if (keypair.type != HML_VAL_OBJECT) {
        hml_runtime_error("__ecdsa_free_key() requires object argument");
    }

    HmlObject *obj = keypair.as.as_object;
    HmlValue pk_val = object_get_field_rt(obj, "private_key");

    if (pk_val.type == HML_VAL_PTR && pk_val.as.as_ptr != NULL) {
        EVP_PKEY_free((EVP_PKEY *)pk_val.as.as_ptr);
        // Clear both key fields to prevent double-free or UAF on subsequent calls
        for (int i = 0; i < obj->num_fields; i++) {
            if (obj->fields[i].name &&
                (strcmp(obj->fields[i].name, "private_key") == 0 ||
                 strcmp(obj->fields[i].name, "public_key") == 0)) {
                obj->fields[i].value = hml_val_null();
            }
        }
    }

    return hml_val_null();
}

// Sign data with ECDSA
HmlValue hml_ecdsa_sign(HmlValue data_val, HmlValue keypair) {
    if (data_val.type != HML_VAL_STRING) {
        hml_runtime_error("__ecdsa_sign() first argument must be string");
    }
    if (keypair.type != HML_VAL_OBJECT) {
        hml_runtime_error("__ecdsa_sign() second argument must be keypair object");
    }

    HmlString *data = data_val.as.as_string;
    HmlObject *obj = keypair.as.as_object;
    HmlValue pk_val = object_get_field_rt(obj, "private_key");

    if (pk_val.type != HML_VAL_PTR || pk_val.as.as_ptr == NULL) {
        hml_runtime_error("__ecdsa_sign() keypair must have valid private_key");
    }

    EVP_PKEY *pkey = (EVP_PKEY *)pk_val.as.as_ptr;

    // Create signing context
    EVP_MD_CTX *md_ctx = EVP_MD_CTX_new();
    if (!md_ctx) {
        hml_runtime_error("__ecdsa_sign() failed to create MD context");
    }

    // Initialize signing with SHA-256
    if (EVP_DigestSignInit(md_ctx, NULL, EVP_sha256(), NULL, pkey) != 1) {
        EVP_MD_CTX_free(md_ctx);
        ERR_clear_error();
        hml_runtime_error("__ecdsa_sign() DigestSignInit failed");
    }

    // Determine signature length
    size_t sig_len = 0;
    if (EVP_DigestSign(md_ctx, NULL, &sig_len, (const unsigned char *)data->data, data->length) != 1) {
        EVP_MD_CTX_free(md_ctx);
        ERR_clear_error();
        hml_runtime_error("__ecdsa_sign() failed to get signature length");
    }

    // Allocate signature buffer
    unsigned char *sig = malloc(sig_len);
    if (!sig) {
        EVP_MD_CTX_free(md_ctx);
        hml_runtime_error("__ecdsa_sign() memory allocation failed");
    }

    // Sign the data
    if (EVP_DigestSign(md_ctx, sig, &sig_len, (const unsigned char *)data->data, data->length) != 1) {
        free(sig);
        EVP_MD_CTX_free(md_ctx);
        ERR_clear_error();
        hml_runtime_error("__ecdsa_sign() signing failed");
    }

    EVP_MD_CTX_free(md_ctx);

    // Create buffer with signature
    HmlValue buf_val = hml_val_buffer((int)sig_len);
    HmlBuffer *buf = buf_val.as.as_buffer;
    memcpy(buf->data, sig, sig_len);
    free(sig);

    return buf_val;
}

// Verify ECDSA signature
HmlValue hml_ecdsa_verify(HmlValue data_val, HmlValue sig_val, HmlValue keypair) {
    if (data_val.type != HML_VAL_STRING) {
        hml_runtime_error("__ecdsa_verify() first argument must be string");
    }
    if (sig_val.type != HML_VAL_BUFFER) {
        hml_runtime_error("__ecdsa_verify() second argument must be buffer");
    }
    if (keypair.type != HML_VAL_OBJECT) {
        hml_runtime_error("__ecdsa_verify() third argument must be keypair object");
    }

    HmlString *data = data_val.as.as_string;
    HmlBuffer *sig_buf = sig_val.as.as_buffer;
    HmlObject *obj = keypair.as.as_object;
    HmlValue pk_val = object_get_field_rt(obj, "public_key");

    if (pk_val.type != HML_VAL_PTR || pk_val.as.as_ptr == NULL) {
        hml_runtime_error("__ecdsa_verify() keypair must have valid public_key");
    }

    EVP_PKEY *pkey = (EVP_PKEY *)pk_val.as.as_ptr;

    // Create verification context
    EVP_MD_CTX *md_ctx = EVP_MD_CTX_new();
    if (!md_ctx) {
        hml_runtime_error("__ecdsa_verify() failed to create MD context");
    }

    // Initialize verification with SHA-256
    if (EVP_DigestVerifyInit(md_ctx, NULL, EVP_sha256(), NULL, pkey) != 1) {
        EVP_MD_CTX_free(md_ctx);
        ERR_clear_error();
        hml_runtime_error("__ecdsa_verify() DigestVerifyInit failed");
    }

    // Verify the signature
    int result = EVP_DigestVerify(md_ctx, sig_buf->data, sig_buf->length,
                                   (const unsigned char *)data->data, data->length);

    EVP_MD_CTX_free(md_ctx);
    ERR_clear_error();

    // result == 1 means valid, 0 means invalid, < 0 means error
    return hml_val_bool(result == 1);
}

#else /* HEMLOCK_NO_OPENSSL */

// Stub implementations when OpenSSL is not available
HmlValue hml_ecdsa_generate_key(HmlValue curve_arg) {
    (void)curve_arg;
    hml_runtime_error("__ecdsa_generate_key() is not available in this build (no OpenSSL)");
}

HmlValue hml_ecdsa_free_key(HmlValue keypair) {
    (void)keypair;
    hml_runtime_error("__ecdsa_free_key() is not available in this build (no OpenSSL)");
}

HmlValue hml_ecdsa_sign(HmlValue data_val, HmlValue keypair) {
    (void)data_val; (void)keypair;
    hml_runtime_error("__ecdsa_sign() is not available in this build (no OpenSSL)");
}

HmlValue hml_ecdsa_verify(HmlValue data_val, HmlValue sig_val, HmlValue keypair) {
    (void)data_val; (void)sig_val; (void)keypair;
    hml_runtime_error("__ecdsa_verify() is not available in this build (no OpenSSL)");
}

#endif /* HEMLOCK_NO_OPENSSL */

// Builtin wrappers for function-as-value usage
HmlValue hml_builtin_ecdsa_generate_key(HmlClosureEnv *env, HmlValue curve) {
    (void)env;
    return hml_ecdsa_generate_key(curve);
}

HmlValue hml_builtin_ecdsa_free_key(HmlClosureEnv *env, HmlValue keypair) {
    (void)env;
    return hml_ecdsa_free_key(keypair);
}

HmlValue hml_builtin_ecdsa_sign(HmlClosureEnv *env, HmlValue data, HmlValue keypair) {
    (void)env;
    return hml_ecdsa_sign(data, keypair);
}

HmlValue hml_builtin_ecdsa_verify(HmlClosureEnv *env, HmlValue data, HmlValue sig, HmlValue keypair) {
    (void)env;
    return hml_ecdsa_verify(data, sig, keypair);
}

#endif // !__EMSCRIPTEN__
