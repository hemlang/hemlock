#include "frontend/annotations.h"
#include "frontend/ast.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

// Known annotations with their specifications
static const AnnotationSpec known_annotations[] = {
    // Safety (for Tricycle)
    {"safe",       ANNOT_TARGET_FN, 0, 0, 0},
    {"unsafe",     ANNOT_TARGET_FN, 0, 0, 0},
    {"trusted",    ANNOT_TARGET_FN, 0, 0, 0},

    // Compiler hints
    {"inline",     ANNOT_TARGET_FN, 0, 0, 0},
    {"noinline",   ANNOT_TARGET_FN, 0, 0, 0},
    {"cold",       ANNOT_TARGET_FN, 0, 0, 0},
    {"hot",        ANNOT_TARGET_FN, 0, 0, 0},
    {"pure",       ANNOT_TARGET_FN, 0, 0, 0},
    {"const",      ANNOT_TARGET_FN, 0, 0, 0},
    {"flatten",    ANNOT_TARGET_FN, 0, 0, 0},
    {"optimize",   ANNOT_TARGET_FN, 1, 1, 1},  // Requires 1 argument (level)
    {"overflow",   ANNOT_TARGET_FN, 1, 1, 1},  // Requires 1 argument (wrap or checked)
    {"warn_unused", ANNOT_TARGET_FN, 0, 0, 0},  // Warn if return value is ignored
    {"budget",     ANNOT_TARGET_FN, 1, 1, 1},  // Allocation budget: @budget(max_allocs = N) or @budget(N)

    // Memory/FFI annotations
    {"aligned",    ANNOT_TARGET_LET, 1, 1, 1},     // Requires 1 argument (alignment)
    {"packed",     ANNOT_TARGET_DEFINE, 0, 0, 0},  // No struct padding
    {"section",    ANNOT_TARGET_FN | ANNOT_TARGET_LET, 1, 1, 1},  // Custom ELF section

    // Loop hints (compiler backend emits GCC pragmas; interpreter ignores them)
    {"unroll",     ANNOT_TARGET_LOOP, 1, 1, 1},  // Requires 1 argument (unroll factor)
    {"nounroll",   ANNOT_TARGET_LOOP, 0, 0, 0},  // Disable unrolling
    {"simd",       ANNOT_TARGET_LOOP, 0, 0, 0},  // Hint loop is vectorizable

    // Branch hints (compiler backend emits __builtin_expect; interpreter ignores)
    {"likely",     ANNOT_TARGET_COND, 0, 0, 0},  // Condition is usually true
    {"unlikely",   ANNOT_TARGET_COND, 0, 0, 0},  // Condition is usually false

    // Deprecation
    {"deprecated", ANNOT_TARGET_ALL, 1, 0, 2},

    // Testing
    {"test",       ANNOT_TARGET_FN, 1, 0, 1},
    {"skip",       ANNOT_TARGET_FN, 1, 0, 1},
    {"timeout",    ANNOT_TARGET_FN, 1, 1, 1},

    // Documentation
    {"author",     ANNOT_TARGET_ALL, 1, 1, 1},
    {"since",      ANNOT_TARGET_ALL, 1, 1, 1},
    {"see",        ANNOT_TARGET_ALL, 1, 1, 1},

    {NULL, 0, 0, 0, 0}  // Sentinel
};

const AnnotationSpec *annotation_get_spec(const char *name) {
    for (int i = 0; known_annotations[i].name != NULL; i++) {
        if (strcmp(known_annotations[i].name, name) == 0) {
            return &known_annotations[i];
        }
    }
    return NULL;
}

static const char *target_name(AnnotationTarget target) {
    switch (target) {
        case ANNOT_TARGET_FN: return "function";
        case ANNOT_TARGET_DEFINE: return "type definition";
        case ANNOT_TARGET_ENUM: return "enum";
        case ANNOT_TARGET_LET: return "variable";
        case ANNOT_TARGET_CONST: return "constant";
        case ANNOT_TARGET_LOOP: return "loop";
        case ANNOT_TARGET_COND: return "conditional";
        default: return "declaration";
    }
}

static AnnotationTarget stmt_to_target(Stmt *stmt) {
    switch (stmt->type) {
        case STMT_LET:
            // Check if it's a function (let name = fn(...) { })
            if (stmt->as.let.value && stmt->as.let.value->type == EXPR_FUNCTION) {
                return ANNOT_TARGET_FN;
            }
            return ANNOT_TARGET_LET;
        case STMT_CONST:
            return ANNOT_TARGET_CONST;
        case STMT_DEFINE_OBJECT:
            return ANNOT_TARGET_DEFINE;
        case STMT_ENUM:
            return ANNOT_TARGET_ENUM;
        case STMT_WHILE:
        case STMT_LOOP:
        case STMT_FOR:
        case STMT_FOR_IN:
            return ANNOT_TARGET_LOOP;
        case STMT_IF:
            return ANNOT_TARGET_COND;
        default:
            return 0;
    }
}

static Annotation **get_annotations_from_stmt(Stmt *stmt, int *count) {
    *count = 0;
    switch (stmt->type) {
        case STMT_LET:
            *count = stmt->as.let.annotation_count;
            return stmt->as.let.annotations;
        case STMT_CONST:
            *count = stmt->as.const_stmt.annotation_count;
            return stmt->as.const_stmt.annotations;
        case STMT_DEFINE_OBJECT:
            *count = stmt->as.define_object.annotation_count;
            return stmt->as.define_object.annotations;
        case STMT_ENUM:
            *count = stmt->as.enum_decl.annotation_count;
            return stmt->as.enum_decl.annotations;
        case STMT_WHILE:
            *count = stmt->as.while_stmt.annotation_count;
            return stmt->as.while_stmt.annotations;
        case STMT_LOOP:
            *count = stmt->as.loop_stmt.annotation_count;
            return stmt->as.loop_stmt.annotations;
        case STMT_FOR:
            *count = stmt->as.for_loop.annotation_count;
            return stmt->as.for_loop.annotations;
        case STMT_FOR_IN:
            *count = stmt->as.for_in.annotation_count;
            return stmt->as.for_in.annotations;
        case STMT_IF:
            *count = stmt->as.if_stmt.annotation_count;
            return stmt->as.if_stmt.annotations;
        default:
            return NULL;
    }
}

int validate_annotations(Stmt *stmt) {
    int annotation_count = 0;
    Annotation **annotations = get_annotations_from_stmt(stmt, &annotation_count);

    if (!annotations || annotation_count == 0) {
        return 1;  // No annotations to validate
    }

    AnnotationTarget stmt_target = stmt_to_target(stmt);
    int has_error = 0;

    for (int i = 0; i < annotation_count; i++) {
        Annotation *a = annotations[i];
        const AnnotationSpec *spec = annotation_get_spec(a->name);

        // Check if annotation is known
        if (spec == NULL) {
            fprintf(stderr, "[line %d:%d] Warning: unknown annotation '@%s'\n",
                    a->line, a->column, a->name);
            continue;
        }

        // Check if annotation is valid on this target
        if (!(spec->valid_targets & stmt_target)) {
            fprintf(stderr, "[line %d:%d] Error: @%s is not valid on %s declarations\n",
                    a->line, a->column, a->name, target_name(stmt_target));
            has_error = 1;
        }

        // Check argument count
        if (!spec->allows_args && a->arg_count > 0) {
            fprintf(stderr, "[line %d:%d] Error: @%s does not accept arguments\n",
                    a->line, a->column, a->name);
            has_error = 1;
        } else if (spec->allows_args) {
            if (a->arg_count < spec->min_args) {
                fprintf(stderr, "[line %d:%d] Error: @%s expects at least %d argument(s), got %d\n",
                        a->line, a->column, a->name, spec->min_args, a->arg_count);
                has_error = 1;
            }
            if (spec->max_args != -1 && a->arg_count > spec->max_args) {
                fprintf(stderr, "[line %d:%d] Error: @%s expects at most %d argument(s), got %d\n",
                        a->line, a->column, a->name, spec->max_args, a->arg_count);
                has_error = 1;
            }
        }

        // Annotation-specific argument validation
        if (strcmp(a->name, "budget") == 0 && a->arg_count == 1) {
            AnnotationArg *arg = &a->args[0];
            if (arg->name != NULL && strcmp(arg->name, "max_allocs") != 0) {
                fprintf(stderr, "[line %d:%d] Error: @budget unknown argument '%s' (expected 'max_allocs')\n",
                        a->line, a->column, arg->name);
                has_error = 1;
            } else if (arg->kind != ANNOT_ARG_NUMBER || !isfinite(arg->value.number_val) ||
                       arg->value.number_val < 0.0 ||
                       arg->value.number_val != floor(arg->value.number_val)) {
                fprintf(stderr, "[line %d:%d] Error: @budget 'max_allocs' must be a non-negative integer\n",
                        a->line, a->column);
                has_error = 1;
            }
        }

        // Validate @overflow argument value
        if (strcmp(a->name, "overflow") == 0 && a->arg_count == 1) {
            AnnotationArg *arg = &a->args[0];
            const char *mode = NULL;
            if (arg->kind == ANNOT_ARG_STRING) {
                mode = arg->value.string_val;
            } else if (arg->kind == ANNOT_ARG_IDENT) {
                mode = arg->value.ident_val;
            }
            if (!mode || (strcmp(mode, "wrap") != 0 && strcmp(mode, "checked") != 0)) {
                fprintf(stderr, "[line %d:%d] Error: @overflow argument must be 'wrap' or 'checked'\n",
                        a->line, a->column);
                has_error = 1;
            }
        }

        // Check for duplicates
        for (int j = 0; j < i; j++) {
            if (strcmp(annotations[j]->name, a->name) == 0) {
                fprintf(stderr, "[line %d:%d] Warning: duplicate annotation '@%s'\n",
                        a->line, a->column, a->name);
            }
        }
    }

    return !has_error;
}

int is_deprecated(Annotation **annotations, int count) {
    return annotation_has(annotations, count, "deprecated");
}

const char *get_deprecation_message(Annotation **annotations, int count) {
    Annotation *deprecated = annotation_get(annotations, count, "deprecated");
    if (!deprecated) {
        return NULL;
    }

    // Try to get the first argument (positional or named "message")
    const char *msg = annotation_get_string_arg(deprecated, NULL, NULL);
    if (msg) {
        return msg;
    }

    return "this declaration is deprecated";
}

int has_inline_annotation(Annotation **annotations, int count) {
    return annotation_has(annotations, count, "inline");
}

int has_noinline_annotation(Annotation **annotations, int count) {
    return annotation_has(annotations, count, "noinline");
}

int64_t get_budget_max_allocs(Annotation **annotations, int count) {
    Annotation *budget = annotation_get(annotations, count, "budget");
    if (!budget || budget->arg_count < 1) {
        return -1;
    }
    AnnotationArg *arg = &budget->args[0];
    if (arg->name != NULL && strcmp(arg->name, "max_allocs") != 0) {
        return -1;
    }
    if (arg->kind != ANNOT_ARG_NUMBER || !isfinite(arg->value.number_val) ||
        arg->value.number_val < 0.0) {
        return -1;
    }
    return (int64_t)arg->value.number_val;
}

int get_overflow_mode(Annotation **annotations, int count) {
    Annotation *ovf = annotation_get(annotations, count, "overflow");
    if (!ovf || ovf->arg_count < 1) {
        return 0;
    }
    AnnotationArg *arg = &ovf->args[0];
    const char *mode = NULL;
    if (arg->kind == ANNOT_ARG_STRING) {
        mode = arg->value.string_val;
    } else if (arg->kind == ANNOT_ARG_IDENT) {
        mode = arg->value.ident_val;
    }
    if (mode && strcmp(mode, "wrap") == 0) {
        return 1;
    }
    return 0;
}
