/*
 * op_hints.h - Shared wording for "wrong operand type" errors
 *
 * Used by the interpreter, the compiled runtime, and the static type checker
 * so that `"3" * "4"` produces the same message, with the same hint, no
 * matter which tool catches it.
 *
 * Hemlock never converts strings or runes to numbers implicitly. The most
 * common way to hit these errors is forgetting to parse input
 * (`line.split(" ")[0] * 2`) or treating a rune as its digit value
 * (`c - '0'`), so the hints point at the explicit conversion instead.
 *
 * Header-only: the runtime library includes ../src/shared but does not link
 * the shared .c files.
 */

#ifndef HEMLOCK_OP_HINTS_H
#define HEMLOCK_OP_HINTS_H

#include <stdio.h>
#include <string.h>

typedef enum {
    HML_OPERAND_OTHER,
    HML_OPERAND_STRING,
    HML_OPERAND_RUNE,
    HML_OPERAND_INT,
    HML_OPERAND_FLOAT,
} HmlOperandKind;

static inline int hml_op_is_comparison(const char *op) {
    return strcmp(op, "<") == 0 || strcmp(op, "<=") == 0 ||
           strcmp(op, ">") == 0 || strcmp(op, ">=") == 0;
}

static inline int hml_op_is_bitwise(const char *op) {
    return strcmp(op, "&") == 0 || strcmp(op, "|") == 0 || strcmp(op, "^") == 0 ||
           strcmp(op, "<<") == 0 || strcmp(op, ">>") == 0;
}

/*
 * Hint for a binary operator applied to operands it does not accept, or NULL
 * when there is nothing more useful to say than the error itself.
 */
static inline const char *hml_binary_operand_hint(const char *op,
                                                   HmlOperandKind l,
                                                   HmlOperandKind r) {
    int l_str = l == HML_OPERAND_STRING, r_str = r == HML_OPERAND_STRING;
    int l_int = l == HML_OPERAND_INT,    r_int = r == HML_OPERAND_INT;

    if (strcmp(op, "*") == 0 && ((l_str && r_int) || (l_int && r_str))) {
        return "did you mean s.repeat(n) to repeat the string, "
               "or i32(s) / f64(s) to parse it as a number first?";
    }
    if (l_str && r_str) {
        return "strings are never converted to numbers implicitly; "
               "did you mean to parse them first with i32(...) or f64(...)?";
    }
    if (l_str || r_str) {
        return "strings are never converted to numbers implicitly; "
               "did you mean to parse it first with i32(...) or f64(...)?";
    }
    if (l == HML_OPERAND_RUNE || r == HML_OPERAND_RUNE) {
        return "runes are not numbers; use i32(c) for the codepoint, "
               "e.g. i32(c) - i32('0') for a digit's value";
    }
    return NULL;
}

/*
 * Format the full error for `lname op rname`, e.g.
 *   cannot multiply 'string' and 'string' (strings are never converted ...)
 * The base wording matches what the static type checker has always printed.
 */
static inline void hml_format_binary_operand_error(char *buf, size_t size,
                                                   const char *op,
                                                   const char *lname, const char *rname,
                                                   HmlOperandKind l, HmlOperandKind r) {
    int n;
    if (strcmp(op, "+") == 0) {
        n = snprintf(buf, size, "cannot add '%s' and '%s'", lname, rname);
    } else if (strcmp(op, "-") == 0) {
        n = snprintf(buf, size, "cannot subtract '%s' and '%s'", lname, rname);
    } else if (strcmp(op, "*") == 0) {
        n = snprintf(buf, size, "cannot multiply '%s' and '%s'", lname, rname);
    } else if (strcmp(op, "/") == 0) {
        n = snprintf(buf, size, "cannot divide '%s' by '%s'", lname, rname);
    } else if (strcmp(op, "%") == 0) {
        n = snprintf(buf, size, "cannot modulo '%s' and '%s'", lname, rname);
    } else if (hml_op_is_bitwise(op)) {
        n = snprintf(buf, size, "bitwise operation requires integer operands, got '%s' and '%s'",
                     lname, rname);
    } else if (hml_op_is_comparison(op)) {
        n = snprintf(buf, size, "cannot compare '%s' and '%s' with '%s'", lname, rname, op);
    } else {
        n = snprintf(buf, size, "operator '%s' cannot be applied to '%s' and '%s'", op, lname, rname);
    }

    const char *hint = hml_binary_operand_hint(op, l, r);
    if (hint && n >= 0 && (size_t)n < size) {
        snprintf(buf + n, size - (size_t)n, " (%s)", hint);
    }
}

/* Unary minus on a non-number, e.g. -"5". */
static inline void hml_format_negate_operand_error(char *buf, size_t size,
                                                   const char *name, HmlOperandKind k) {
    if (k == HML_OPERAND_STRING) {
        snprintf(buf, size, "cannot negate '%s' (did you mean -i32(s) or -f64(s)?)", name);
    } else if (k == HML_OPERAND_RUNE) {
        snprintf(buf, size, "cannot negate '%s' (runes are not numbers; use -i32(c) for the codepoint)", name);
    } else {
        snprintf(buf, size, "cannot negate '%s'", name);
    }
}

#endif /* HEMLOCK_OP_HINTS_H */
