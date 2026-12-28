#include "internal.h"
#include "json_string.h"
#include <stdarg.h>
#include <stdatomic.h>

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

static Value throw_runtime_error_at(ExecutionContext *ctx, int line, const char *format, ...) {
    char buffer[512];
    char full_buffer[600];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);

    if (line > 0) {
        snprintf(full_buffer, sizeof(full_buffer), "[line %d] %s", line, buffer);
    } else {
        snprintf(full_buffer, sizeof(full_buffer), "%s", buffer);
    }

    ctx->exception_state.exception_value = val_string(full_buffer);
    ctx->exception_state.is_throwing = 1;
    return val_null();
}

// Line number for error reporting (set by caller)
static __thread int current_line = 0;

static Value string_to_upper(String *str, ExecutionContext *ctx, const char *method) {
    char *upper = malloc(str->length + 1);
    if (upper == NULL) {
        return throw_runtime_error(ctx, "%s() out of memory", method);
    }
    for (int i = 0; i < str->length; i++) {
        char c = str->data[i];
        if (c >= 'a' && c <= 'z') {
            upper[i] = c - HML_ASCII_CASE_OFFSET;  // Convert to uppercase
        } else {
            upper[i] = c;
        }
    }
    upper[str->length] = '\0';

    return val_string_take(upper, str->length, str->length + 1);
}

static Value string_to_lower(String *str, ExecutionContext *ctx, const char *method) {
    char *lower = malloc(str->length + 1);
    if (lower == NULL) {
        return throw_runtime_error(ctx, "%s() out of memory", method);
    }
    for (int i = 0; i < str->length; i++) {
        char c = str->data[i];
        if (c >= 'A' && c <= 'Z') {
            lower[i] = c + HML_ASCII_CASE_OFFSET;  // Convert to lowercase
        } else {
            lower[i] = c;
        }
    }
    lower[str->length] = '\0';

    return val_string_take(lower, str->length, str->length + 1);
}

// ========== STRING METHOD HANDLING ==========

Value call_string_method(String *str, const char *method, Value *args, int num_args, int line, ExecutionContext *ctx) {
    current_line = line;  // Store for potential use in nested error messages
    // Fast dispatch by first character to reduce strcmp calls
    switch (method[0]) {
    case 'b':
        // byte_at(index) - get byte at index (returns u8)
        if (method[1] == 'y' && method[2] == 't' && method[3] == 'e' && method[4] == '_' && strcmp(method, "byte_at") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "byte_at() expects 1 argument (index)");
            }
            if (!is_integer(args[0])) {
                return throw_runtime_error(ctx, "byte_at() index must be an integer");
            }

            int32_t index = value_to_int(args[0]);
            if (index < 0 || index >= str->length) {
                return throw_runtime_error(ctx, "byte_at() index %d out of bounds (byte_length=%d)",
                        index, str->length);
            }

            return val_u8((uint8_t)str->data[index]);
        }
        // byte_ptr() - get raw pointer to string bytes (no allocation)
        if (method[1] == 'y' && method[2] == 't' && method[3] == 'e' && method[4] == '_' && strcmp(method, "byte_ptr") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "byte_ptr() expects no arguments");
            }
            if (sandbox_deny_unsafe_mem(ctx, "byte_ptr()")) return val_null();

            return val_ptr(str->data);
        }
        // bytes() - convert string to array of bytes (u8)
        if (method[1] == 'y' && method[2] == 't' && method[3] == 'e' && method[4] == 's' && strcmp(method, "bytes") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "bytes() expects no arguments");
            }

            Array *arr = array_new();
            for (int i = 0; i < str->length; i++) {
                array_push(arr, val_u8((uint8_t)str->data[i]));
            }

            return val_array(arr);
        }
        break;

    case 'c':
        // contains(needle) - check if string contains substring
        if (method[1] == 'o' && strcmp(method, "contains") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "contains() expects 1 argument (substring)");
            }
            if (args[0].type != VAL_STRING) {
                return throw_runtime_error(ctx, "contains() argument must be a string");
            }

            String *needle = args[0].as.as_string;
            if (needle->length == 0) {
                return val_bool(1);  // Empty string is always contained
            }
            if (needle->length > str->length) {
                return val_bool(0);
            }

            // Search for needle
            for (int i = 0; i <= str->length - needle->length; i++) {
                if (memcmp(str->data + i, needle->data, needle->length) == 0) {
                    return val_bool(1);
                }
            }
            return val_bool(0);
        }
        // char_at(index) - get character at index (returns rune)
        if (method[1] == 'h' && method[2] == 'a' && method[3] == 'r' && method[4] == '_' && strcmp(method, "char_at") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "char_at() expects 1 argument (index)");
            }
            if (!is_integer(args[0])) {
                return throw_runtime_error(ctx, "char_at() index must be an integer");
            }

            // Compute character length if not cached
            int char_len = atomic_load_explicit(&str->char_length, memory_order_relaxed);
            if (char_len < 0) {
                char_len = utf8_count_codepoints(str->data, str->length);
                atomic_store_explicit(&str->char_length, char_len, memory_order_relaxed);
            }

            int32_t index = value_to_int(args[0]);
            if (index < 0 || index >= char_len) {
                return throw_runtime_error(ctx, "char_at() index %d out of bounds (length=%d)",
                        index, char_len);
            }

            // O(1) fast path for ASCII bytes (malformed high bytes with
            // char_len == str->length must still decode to U+FFFD)
            if (char_len == str->length && (unsigned char)str->data[index] < 0x80) {
                return val_rune((uint32_t)(unsigned char)str->data[index]);
            }

            // Find byte offset and decode codepoint
            int byte_pos = utf8_byte_offset(str->data, str->length, index);
            uint32_t codepoint = utf8_decode_at(str->data, byte_pos);

            return val_rune(codepoint);
        }
        // chars() - convert string to array of runes
        if (method[1] == 'h' && method[2] == 'a' && method[3] == 'r' && method[4] == 's' && strcmp(method, "chars") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "chars() expects no arguments");
            }

            // Compute character length if not cached
            if (str->char_length < 0) {
                str->char_length = utf8_count_codepoints(str->data, str->length);
            }

            Array *arr = array_new();
            // One rune per codepoint as .length counts them, so chars() agrees
            // with s[i] and for-in on malformed input too
            int byte_pos = utf8_byte_offset(str->data, str->length, 0);

            while (byte_pos < str->length) {
                uint32_t codepoint = utf8_decode_at(str->data, byte_pos);
                array_push(arr, val_rune(codepoint));
                byte_pos = utf8_next_start(str->data, str->length, byte_pos);
            }

            return val_array(arr);
        }
        break;

    case 'd':
        // deserialize() - parse JSON string to value
        if (strcmp(method, "deserialize") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "deserialize() expects no arguments");
            }

            JSONParser parser;
            parser.input = str->data;
            parser.len = (size_t)str->length;
            parser.pos = 0;
            parser.depth = 0;

            Value result = json_parse_value(&parser, ctx);

            // Check if parsing threw an error
            if (ctx->exception_state.is_throwing) {
                return val_null();  // Error already set in ctx
            }

            // Check that we consumed all the input
            json_skip_whitespace(&parser);
            if (parser.input[parser.pos] != '\0') {
                VALUE_RELEASE(result);
                return throw_runtime_error(ctx, "Unexpected trailing characters in JSON");
            }

            return result;
        }
        break;

    case 'e':
        // ends_with(suffix) - check if string ends with suffix
        if (strcmp(method, "ends_with") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "ends_with() expects 1 argument (suffix)");
            }
            if (args[0].type != VAL_STRING) {
                return throw_runtime_error(ctx, "ends_with() argument must be a string");
            }

            String *suffix = args[0].as.as_string;
            if (suffix->length > str->length) {
                return val_bool(0);
            }
            int offset = str->length - suffix->length;
            return val_bool(memcmp(str->data + offset, suffix->data, suffix->length) == 0);
        }
        break;

    case 'f':
        // find(needle) - find first occurrence, returns codepoint index or -1
        if (strcmp(method, "find") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "find() expects 1 argument (substring)");
            }
            if (args[0].type != VAL_STRING) {
                return throw_runtime_error(ctx, "find() argument must be a string");
            }

            String *needle = args[0].as.as_string;
            if (needle->length == 0) {
                return val_i32(0);  // Empty string found at position 0
            }
            if (needle->length > str->length) {
                return val_i32(-1);  // Needle longer than haystack
            }

            // Search for needle in haystack; report the codepoint index so
            // the result composes with substr()/slice()/char_at()
            for (int i = 0; i <= str->length - needle->length; i++) {
                if (memcmp(str->data + i, needle->data, needle->length) == 0) {
                    return val_i32(utf8_count_codepoints(str->data, i));
                }
            }
            return val_i32(-1);  // Not found
        }
        break;

    case 'r':
        // rfind(needle) - find last occurrence, returns codepoint index or -1
        if (method[1] == 'f' && strcmp(method, "rfind") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "rfind() expects 1 argument (substring)");
            }
            if (args[0].type != VAL_STRING) {
                return throw_runtime_error(ctx, "rfind() argument must be a string");
            }

            String *needle = args[0].as.as_string;
            if (needle->length == 0) {
                // Empty string found at end (Python/JS behavior)
                if (str->char_length < 0) {
                    str->char_length = utf8_count_codepoints(str->data, str->length);
                }
                return val_i32(str->char_length);
            }
            if (needle->length > str->length) {
                return val_i32(-1);  // Needle longer than haystack
            }

            // Search backwards for needle in haystack; report the codepoint
            // index so the result composes with substr()/slice()/char_at()
            for (int i = str->length - needle->length; i >= 0; i--) {
                if (memcmp(str->data + i, needle->data, needle->length) == 0) {
                    return val_i32(utf8_count_codepoints(str->data, i));
                }
            }
            return val_i32(-1);  // Not found
        }
        // replace(old, new) - replace first occurrence
        if (method[1] == 'e' && method[2] == 'p' && method[3] == 'l' && strcmp(method, "replace") == 0) {
            if (num_args != 2) {
                return throw_runtime_error(ctx, "replace() expects 2 arguments (old, new)");
            }
            if (args[0].type != VAL_STRING || args[1].type != VAL_STRING) {
                return throw_runtime_error(ctx, "replace() arguments must be strings");
            }

            String *old = args[0].as.as_string;
            String *new = args[1].as.as_string;

            // Empty search string is a no-op (parity with replace_all and compiler runtime)
            if (old->length == 0) {
                return val_string(str->data);
            }

            // Find first occurrence
            int pos = -1;
            for (int i = 0; i <= str->length - old->length; i++) {
                if (memcmp(str->data + i, old->data, old->length) == 0) {
                    pos = i;
                    break;
                }
            }

            // If not found, return original string
            if (pos == -1) {
                return val_string(str->data);
            }

            // Build new string with replacement (64-bit math to avoid overflow)
            int64_t new_len64 = (int64_t)str->length - old->length + new->length;
            if (new_len64 > INT32_MAX) {
                return throw_runtime_error(ctx, "replace() result string too large");
            }
            int new_len = (int)new_len64;
            char *result = malloc((size_t)new_len + 1);
            if (result == NULL) {
                return throw_runtime_error(ctx, "replace() out of memory");
            }

            memcpy(result, str->data, pos);
            memcpy(result + pos, new->data, new->length);
            memcpy(result + pos + new->length, str->data + pos + old->length, str->length - pos - old->length);
            result[new_len] = '\0';

            return val_string_take(result, new_len, new_len + 1);
        }
        // replace_all(old, new) - replace all occurrences
        if (method[1] == 'e' && method[2] == 'p' && method[3] == 'l' && strcmp(method, "replace_all") == 0) {
            if (num_args != 2) {
                return throw_runtime_error(ctx, "replace_all() expects 2 arguments (old, new)");
            }
            if (args[0].type != VAL_STRING || args[1].type != VAL_STRING) {
                return throw_runtime_error(ctx, "replace_all() arguments must be strings");
            }

            String *old = args[0].as.as_string;
            String *new = args[1].as.as_string;

            // Empty search string is a no-op (parity with replace_all and compiler runtime)
            if (old->length == 0) {
                return val_string(str->data);
            }

            if (old->length == 0) {
                return val_string(str->data);  // Cannot replace empty string
            }

            // Count occurrences
            int count = 0;
            for (int i = 0; i <= str->length - old->length; i++) {
                if (memcmp(str->data + i, old->data, old->length) == 0) {
                    count++;
                    i += old->length - 1;  // Skip past this occurrence
                }
            }

            if (count == 0) {
                return val_string(str->data);  // No replacements needed
            }

            // Build new string (64-bit math: count * length products can
            // overflow int, which would undersize the allocation and turn the
            // copy loop below into a heap buffer overflow)
            int64_t new_len64 = (int64_t)str->length +
                                (int64_t)count * ((int64_t)new->length - old->length);
            if (new_len64 > INT32_MAX) {
                return throw_runtime_error(ctx, "replace_all() result string too large");
            }
            int new_len = (int)new_len64;
            char *result = malloc((size_t)new_len + 1);
            if (result == NULL) {
                return throw_runtime_error(ctx, "replace_all() out of memory");
            }
            int result_pos = 0;

            for (int i = 0; i < str->length; ) {
                // Check for match
                if (i <= str->length - old->length && memcmp(str->data + i, old->data, old->length) == 0) {
                    memcpy(result + result_pos, new->data, new->length);
                    result_pos += new->length;
                    i += old->length;
                } else {
                    result[result_pos++] = str->data[i++];
                }
            }
            result[new_len] = '\0';

            return val_string_take(result, new_len, new_len + 1);
        }
        // repeat(count) - repeat string n times
        if (method[1] == 'e' && method[2] == 'p' && method[3] == 'e' && strcmp(method, "repeat") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "repeat() expects 1 argument (count)");
            }
            if (!is_integer(args[0])) {
                return throw_runtime_error(ctx, "repeat() count must be an integer");
            }

            int32_t count = value_to_int(args[0]);
            if (count < 0) {
                return throw_runtime_error(ctx, "repeat() count cannot be negative");
            }
            if (count == 0) {
                return val_string("");
            }

            // Check for integer overflow before multiplication
            if (str->length > 0 && count > (INT32_MAX / str->length)) {
                return throw_runtime_error(ctx, "repeat() would overflow: string too long");
            }

            int new_len = str->length * count;
            char *result = malloc(new_len + 1);
            if (result == NULL) {
                return throw_runtime_error(ctx, "repeat() out of memory");
            }

            for (int i = 0; i < count; i++) {
                memcpy(result + (i * str->length), str->data, str->length);
            }
            result[new_len] = '\0';

            return val_string_take(result, new_len, new_len + 1);
        }
        break;

    case 's':
        // Serialize a standalone string without allocating a cycle detector.
        if (strcmp(method, "serialize") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "serialize() expects no arguments");
            }
            HmlJsonBuffer buf = {0};
            if (!hml_json_append_quoted(&buf, str->data, str->length, 1) ||
                !hml_json_reserve(&buf, 1)) {
                free(buf.data);
                return throw_runtime_error(ctx, "Memory allocation failed during serialization");
            }
            buf.data[buf.len] = '\0';
            return val_string_take(buf.data, (int)buf.len, (int)buf.capacity);
        }
        // substr(start[, length]) - extract substring by codepoint positions
        // One-argument form takes everything from start to the end of the string
        if (method[1] == 'u' && strcmp(method, "substr") == 0) {
            if (num_args < 1 || num_args > 2) {
                return throw_runtime_error(ctx, "substr() expects 1-2 arguments (start[, length])");
            }
            if (!is_integer(args[0]) || (num_args == 2 && !is_integer(args[1]))) {
                return throw_runtime_error(ctx, "substr() arguments must be integers");
            }

            // Compute character length if not cached
            int char_len = atomic_load_explicit(&str->char_length, memory_order_relaxed);
            if (char_len < 0) {
                char_len = utf8_count_codepoints(str->data, str->length);
                atomic_store_explicit(&str->char_length, char_len, memory_order_relaxed);
            }

            int32_t start = value_to_int(args[0]);

            // Clamp bounds to valid range
            if (start < 0) start = 0;
            if (start >= char_len) {
                // Start beyond string length - return empty string
                return val_string("");
            }

            int32_t char_length = (num_args == 2) ? value_to_int(args[1])
                                                  : char_len - start;
            if (char_length < 0) char_length = 0;

            // Clamp length to available characters
            if (char_length > char_len - start) {
                char_length = char_len - start;
            }

            // Convert codepoint positions to byte offsets (O(1) for ASCII)
            int start_byte, end_byte;
            if (char_len == str->length) {
                start_byte = start;
                end_byte = start + char_length;
            } else {
                start_byte = utf8_byte_offset(str->data, str->length, start);
                end_byte = start_byte + utf8_byte_offset(str->data + start_byte, str->length - start_byte, char_length);
            }
            int byte_length = end_byte - start_byte;

            // Create new string
            char *new_data = malloc(byte_length + 1);
            if (new_data == NULL) {
                return throw_runtime_error(ctx, "substr() out of memory");
            }
            memcpy(new_data, str->data + start_byte, byte_length);
            new_data[byte_length] = '\0';

            return val_string_take(new_data, byte_length, byte_length + 1);
        }
        // slice(start, end) - Python-style slicing by codepoint (end is exclusive)
        if (method[1] == 'l' && strcmp(method, "slice") == 0) {
            if (num_args < 1 || num_args > 2) {
                return throw_runtime_error(ctx, "slice() expects 1-2 arguments (start[, end])");
            }
            if (!is_integer(args[0]) || (num_args == 2 && !is_integer(args[1]))) {
                return throw_runtime_error(ctx, "slice() arguments must be integers");
            }

            // Compute character length if not cached
            int char_len = atomic_load_explicit(&str->char_length, memory_order_relaxed);
            if (char_len < 0) {
                char_len = utf8_count_codepoints(str->data, str->length);
                atomic_store_explicit(&str->char_length, char_len, memory_order_relaxed);
            }

            int32_t start = value_to_int(args[0]);
            int32_t end = (num_args == 2) ? value_to_int(args[1]) : char_len;

            // Clamp bounds to valid range (Python/JS/Rust behavior)
            if (start < 0) start = 0;
            if (start > char_len) start = char_len;
            if (end < start) end = start;  // Empty slice if end < start
            if (end > char_len) end = char_len;

            // Convert codepoint positions to byte offsets (O(1) for ASCII)
            int start_byte, end_byte;
            if (char_len == str->length) {
                start_byte = start;
                end_byte = end;
            } else {
                start_byte = utf8_byte_offset(str->data, str->length, start);
                end_byte = start_byte + utf8_byte_offset(str->data + start_byte, str->length - start_byte, end - start);
            }
            int byte_length = end_byte - start_byte;

            // Create new string
            char *new_data = malloc(byte_length + 1);
            if (new_data == NULL) {
                return throw_runtime_error(ctx, "slice() out of memory");
            }
            memcpy(new_data, str->data + start_byte, byte_length);
            new_data[byte_length] = '\0';

            return val_string_take(new_data, byte_length, byte_length + 1);
        }
        // split(delimiter) - split string into array
        if (method[1] == 'p' && strcmp(method, "split") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "split() expects 1 argument (delimiter)");
            }
            if (args[0].type != VAL_STRING) {
                return throw_runtime_error(ctx, "split() delimiter must be a string");
            }

            String *delim = args[0].as.as_string;
            Array *result = array_new();

            if (delim->length == 0) {
                // Empty delimiter: split into individual characters
                for (int i = 0; i < str->length; i++) {
                    char *char_str = malloc(2);
                    if (char_str == NULL) {
                        // Clean up already allocated array elements
                        array_release(result);
                        return throw_runtime_error(ctx, "split() out of memory");
                    }
                    char_str[0] = str->data[i];
                    char_str[1] = '\0';
                    Value str_val = val_string_take(char_str, 1, 2);
                    array_push(result, str_val);
                    value_release(str_val);  // array_push retains, release our reference
                }
                // Ownership of array transfers to caller via return value
                return val_array(result);
            }

            // Split by delimiter
            int start = 0;
            for (int i = 0; i <= str->length - delim->length; i++) {
                if (memcmp(str->data + i, delim->data, delim->length) == 0) {
                    // Found delimiter, extract substring
                    int len = i - start;
                    char *part = malloc(len + 1);
                    if (part == NULL) {
                        array_release(result);
                        return throw_runtime_error(ctx, "split() out of memory");
                    }
                    memcpy(part, str->data + start, len);
                    part[len] = '\0';
                    Value str_val = val_string_take(part, len, len + 1);
                    array_push(result, str_val);
                    value_release(str_val);  // array_push retains, release our reference
                    i += delim->length - 1;  // Skip past delimiter
                    start = i + 1;
                }
            }

            // Add remaining part
            int len = str->length - start;
            char *part = malloc(len + 1);
            if (part == NULL) {
                array_release(result);
                return throw_runtime_error(ctx, "split() out of memory");
            }
            memcpy(part, str->data + start, len);
            part[len] = '\0';
            Value str_val = val_string_take(part, len, len + 1);
            array_push(result, str_val);
            value_release(str_val);  // array_push retains, release our reference

            // Ownership of array transfers to caller via return value
            return val_array(result);
        }
        // starts_with(prefix) - check if string starts with prefix
        if (method[1] == 't' && strcmp(method, "starts_with") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "starts_with() expects 1 argument (prefix)");
            }
            if (args[0].type != VAL_STRING) {
                return throw_runtime_error(ctx, "starts_with() argument must be a string");
            }

            String *prefix = args[0].as.as_string;
            if (prefix->length > str->length) {
                return val_bool(0);
            }
            return val_bool(memcmp(str->data, prefix->data, prefix->length) == 0);
        }
        break;

    case 'l':
        // lower() - alias for to_lower()
        if (method[1] == 'o' && method[2] == 'w' && strcmp(method, "lower") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "lower() expects no arguments");
            }

            return string_to_lower(str, ctx, method);
        }
        break;

    case 'u':
        // upper() - alias for to_upper()
        if (method[1] == 'p' && method[2] == 'p' && strcmp(method, "upper") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "upper() expects no arguments");
            }

            return string_to_upper(str, ctx, method);
        }
        break;

    case 't':
        // trim() - remove whitespace from both ends
        if (method[1] == 'r' && strcmp(method, "trim") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "trim() expects no arguments");
            }

            int start = 0;
            int end = str->length - 1;

            // Find first non-whitespace
            while (start < str->length && (str->data[start] == ' ' || str->data[start] == '\t' ||
                                           str->data[start] == '\n' || str->data[start] == '\r')) {
                start++;
            }

            // Find last non-whitespace
            while (end >= start && (str->data[end] == ' ' || str->data[end] == '\t' ||
                                    str->data[end] == '\n' || str->data[end] == '\r')) {
                end--;
            }

            int len = end - start + 1;
            if (len <= 0) {
                return val_string("");  // All whitespace
            }

            char *trimmed = malloc(len + 1);
            if (trimmed == NULL) {
                return throw_runtime_error(ctx, "trim() out of memory");
            }
            memcpy(trimmed, str->data + start, len);
            trimmed[len] = '\0';

            return val_string_take(trimmed, len, len + 1);
        }
        // trim_start() - remove whitespace from beginning
        if (method[1] == 'r' && method[2] == 'i' && strcmp(method, "trim_start") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "trim_start() expects no arguments");
            }

            int start = 0;
            while (start < str->length && (str->data[start] == ' ' || str->data[start] == '\t' ||
                                           str->data[start] == '\n' || str->data[start] == '\r')) {
                start++;
            }

            int len = str->length - start;
            if (len <= 0) {
                return val_string("");
            }

            char *trimmed = malloc(len + 1);
            if (trimmed == NULL) {
                return throw_runtime_error(ctx, "trim_start() out of memory");
            }
            memcpy(trimmed, str->data + start, len);
            trimmed[len] = '\0';

            return val_string_take(trimmed, len, len + 1);
        }
        // trim_end() - remove whitespace from end
        if (method[1] == 'r' && method[2] == 'i' && strcmp(method, "trim_end") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "trim_end() expects no arguments");
            }

            int end = str->length - 1;
            while (end >= 0 && (str->data[end] == ' ' || str->data[end] == '\t' ||
                                str->data[end] == '\n' || str->data[end] == '\r')) {
                end--;
            }

            int len = end + 1;
            if (len <= 0) {
                return val_string("");
            }

            char *trimmed = malloc(len + 1);
            if (trimmed == NULL) {
                return throw_runtime_error(ctx, "trim_end() out of memory");
            }
            memcpy(trimmed, str->data, len);
            trimmed[len] = '\0';

            return val_string_take(trimmed, len, len + 1);
        }
        // to_upper() - convert to uppercase
        if (method[1] == 'o' && method[2] == '_' && method[3] == 'u' && strcmp(method, "to_upper") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "to_upper() expects no arguments");
            }

            return string_to_upper(str, ctx, method);
        }
        // to_lower() - convert to lowercase
        if (method[1] == 'o' && method[2] == '_' && method[3] == 'l' && strcmp(method, "to_lower") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "to_lower() expects no arguments");
            }

            return string_to_lower(str, ctx, method);
        }
        // to_bytes() - convert string to buffer
        if (method[1] == 'o' && method[2] == '_' && method[3] == 'b' && strcmp(method, "to_bytes") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "to_bytes() expects no arguments");
            }

            Buffer *buf = calloc(1, sizeof(Buffer));
            if (buf == NULL) {
                return throw_runtime_error(ctx, "to_bytes() out of memory");
            }
            buf->data = malloc(str->length);
            if (buf->data == NULL) {
                free(buf);
                return throw_runtime_error(ctx, "to_bytes() out of memory");
            }
            memcpy(buf->data, str->data, str->length);
            buf->length = str->length;
            buf->capacity = str->length;
            buf->ref_count = 1;  // Start with 1 - caller owns the first reference
            atomic_store(&buf->freed, 0);  // Not freed

            return (Value){ .type = VAL_BUFFER, .as.as_buffer = buf };
        }
        break;

    default:
        break;
    }

    return throw_runtime_error_at(ctx, line, "String has no method '%s'", method);
}
