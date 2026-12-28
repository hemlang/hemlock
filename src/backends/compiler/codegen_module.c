/*
 * Hemlock Code Generator - Module Compilation
 *
 * Handles module resolution, caching, and compilation for the import system.
 */

#include "codegen_internal.h"

// ========== MODULE COMPILATION ==========

CompilerModuleCache* compiler_module_cache_new(const char *main_file_path) {
    CompilerModuleCache *cache = malloc(sizeof(CompilerModuleCache));
    if (!cache) {
        fprintf(stderr, "error: Memory allocation failed for module cache\n");
        exit(1);
    }
    cache->modules = NULL;
    cache->module_counter = 0;

    char cwd[PATH_MAX];
    const char *cwd_ptr = NULL;
    if (getcwd(cwd, sizeof(cwd))) {
        cwd_ptr = cwd;
    }

    cache->resolver = module_resolution_new(cwd_ptr, main_file_path);
    if (!cache->resolver) {
        fprintf(stderr, "error: Failed to initialize module resolution\n");
        free(cache);
        exit(1);
    }
    module_cache_map_init(&cache->cache_map);

    return cache;
}

void compiler_module_cache_free(CompilerModuleCache *cache) {
    if (!cache) return;

    CompiledModule *mod = cache->modules;
    while (mod) {
        CompiledModule *next = mod->next;
        free(mod->absolute_path);
        free(mod->module_prefix);

        // Free statements
        for (int i = 0; i < mod->num_statements; i++) {
            stmt_free(mod->statements[i]);
        }
        free(mod->statements);

        // Free exports
        for (int i = 0; i < mod->num_exports; i++) {
            free(mod->exports[i].name);
            free(mod->exports[i].mangled_name);
        }
        free(mod->exports);

        // Free imports
        for (int i = 0; i < mod->num_imports; i++) {
            free(mod->imports[i].local_name);
            free(mod->imports[i].original_name);
            free(mod->imports[i].module_prefix);
        }
        free(mod->imports);

        free(mod);
        mod = next;
    }

    module_cache_map_free(&cache->cache_map);
    module_resolution_free(cache->resolver);
    free(cache);
}

CompiledModule* module_get_cached(CompilerModuleCache *cache, const char *absolute_path) {
    return (CompiledModule *)module_cache_map_get(&cache->cache_map, absolute_path);
}

void module_add_export(CompiledModule *module, const char *name, const char *mangled_name, int is_function, int num_params, int has_rest) {
    if (module->num_exports >= module->export_capacity) {
        module->export_capacity = module->export_capacity == 0 ? 16 : module->export_capacity * 2;
        ExportedSymbol *new_exports = realloc(module->exports, sizeof(ExportedSymbol) * module->export_capacity);
        if (!new_exports) {
            return;  // Keep original data on allocation failure
        }
        module->exports = new_exports;
    }

    // Allocate name first
    char *name_copy = strdup(name);
    if (!name_copy) {
        fprintf(stderr, "error: Memory allocation failed for export name\n");
        return;
    }

    // Allocate mangled_name
    char *mangled_copy = strdup(mangled_name);
    if (!mangled_copy) {
        free(name_copy);  // Clean up previous allocation
        fprintf(stderr, "error: Memory allocation failed for export mangled name\n");
        return;
    }

    module->exports[module->num_exports].name = name_copy;
    module->exports[module->num_exports].mangled_name = mangled_copy;
    module->exports[module->num_exports].is_function = is_function;
    module->exports[module->num_exports].num_params = num_params;
    module->exports[module->num_exports].has_rest = has_rest;
    module->num_exports++;
}

ExportedSymbol* module_find_export(CompiledModule *module, const char *name) {
    for (int i = 0; i < module->num_exports; i++) {
        if (strcmp(module->exports[i].name, name) == 0) {
            return &module->exports[i];
        }
    }
    return NULL;
}

void module_add_import(CompiledModule *module, const char *local_name, const char *original_name, const char *module_prefix, int is_function, int num_params, int is_extern, int has_rest) {
    if (module->num_imports >= module->import_capacity) {
        module->import_capacity = module->import_capacity == 0 ? 16 : module->import_capacity * 2;
        ImportBinding *new_imports = realloc(module->imports, sizeof(ImportBinding) * module->import_capacity);
        if (!new_imports) {
            return;  // Keep original data on allocation failure
        }
        module->imports = new_imports;
    }

    // Allocate all strings, cleaning up on failure
    char *local_copy = strdup(local_name);
    if (!local_copy) {
        fprintf(stderr, "error: Memory allocation failed for import local name\n");
        return;
    }

    char *original_copy = strdup(original_name);
    if (!original_copy) {
        free(local_copy);
        fprintf(stderr, "error: Memory allocation failed for import original name\n");
        return;
    }

    char *prefix_copy = strdup(module_prefix);
    if (!prefix_copy) {
        free(local_copy);
        free(original_copy);
        fprintf(stderr, "error: Memory allocation failed for import module prefix\n");
        return;
    }

    module->imports[module->num_imports].local_name = local_copy;
    module->imports[module->num_imports].original_name = original_copy;
    module->imports[module->num_imports].module_prefix = prefix_copy;
    module->imports[module->num_imports].is_function = is_function;
    module->imports[module->num_imports].num_params = num_params;
    module->imports[module->num_imports].is_extern = is_extern;
    module->imports[module->num_imports].has_rest = has_rest;
    module->num_imports++;
}

ImportBinding* module_find_import(CompiledModule *module, const char *name) {
    if (!module) return NULL;
    for (int i = 0; i < module->num_imports; i++) {
        if (strcmp(module->imports[i].local_name, name) == 0) {
            return &module->imports[i];
        }
    }
    return NULL;
}

// Check if a name is an extern function in the given module
int module_is_extern_fn(CompiledModule *module, const char *name) {
    if (!module || !module->statements) return 0;
    for (int i = 0; i < module->num_statements; i++) {
        Stmt *stmt = module->statements[i];
        if (stmt->type == STMT_EXTERN_FN) {
            if (strcmp(stmt->as.extern_fn.function_name, name) == 0) {
                return 1;
            }
        }
        // Also check for export extern fn
        if (stmt->type == STMT_EXPORT && stmt->as.export_stmt.is_declaration &&
            stmt->as.export_stmt.declaration &&
            stmt->as.export_stmt.declaration->type == STMT_EXTERN_FN) {
            if (strcmp(stmt->as.export_stmt.declaration->as.extern_fn.function_name, name) == 0) {
                return 1;
            }
        }
    }
    return 0;
}

char* module_gen_prefix(CompilerModuleCache *cache) {
    char *prefix = malloc(32);
    if (!prefix) {
        fprintf(stderr, "error: Memory allocation failed for module prefix\n");
        return NULL;
    }
    snprintf(prefix, 32, "_mod%d_", cache->module_counter++);
    return prefix;
}

void codegen_set_module_cache(CodegenContext *ctx, CompilerModuleCache *cache) {
    ctx->module_cache = cache;
}

// Parse a module file - delegates to shared frontend utility
Stmt** parse_module_file(const char *path, int *stmt_count) {
    return parse_file_to_ast(path, stmt_count);
}

CompiledModule* module_compile(CodegenContext *ctx, const char *absolute_path) {
    CompilerModuleCache *cache = ctx->module_cache;

    // Check if already compiled
    CompiledModule *cached = module_get_cached(cache, absolute_path);
    if (cached) {
        if (cached->state == CMOD_LOADING) {
            fprintf(stderr, "error: Circular dependency detected when compiling '%s'\n", absolute_path);
            return NULL;
        }
        return cached;
    }

    // Create new module
    CompiledModule *module = malloc(sizeof(CompiledModule));
    if (!module) {
        fprintf(stderr, "error: Memory allocation failed for compiled module\n");
        return NULL;
    }
    module->absolute_path = strdup(absolute_path);
    if (!module->absolute_path) {
        fprintf(stderr, "error: Memory allocation failed for module path\n");
        free(module);
        return NULL;
    }
    module->module_prefix = module_gen_prefix(cache);
    if (!module->module_prefix) {
        free(module->absolute_path);
        free(module);
        return NULL;
    }
    module->state = CMOD_LOADING;
    module->exports = NULL;
    module->num_exports = 0;
    module->export_capacity = 0;
    module->imports = NULL;
    module->num_imports = 0;
    module->import_capacity = 0;

    // Add to cache (for cycle detection)
    module->next = cache->modules;
    cache->modules = module;
    if (module_cache_map_set(&cache->cache_map, absolute_path, module) != 0) {
        fprintf(stderr, "error: Failed to cache compiled module '%s'\n", absolute_path);
        cache->modules = module->next;
        free(module->absolute_path);
        free(module->module_prefix);
        free(module);
        return NULL;
    }

    // Parse the module
    module->statements = parse_module_file(absolute_path, &module->num_statements);
    if (!module->statements) {
        module->state = CMOD_UNLOADED;
        return NULL;
    }

    // First pass: recursively compile imported modules and re-export source modules,
    // and track import bindings
    for (int i = 0; i < module->num_statements; i++) {
        Stmt *stmt = module->statements[i];
        if (stmt->type == STMT_IMPORT) {
            char *import_path = stmt->as.import_stmt.module_path;
            char *resolved = resolve_module_path(cache->resolver, absolute_path, import_path);
            if (!resolved) {
                fprintf(stderr, "error: Could not resolve import '%s' in '%s'\n", import_path, absolute_path);
                return NULL;
            }

            CompiledModule *imported = module_compile(ctx, resolved);
            int is_time_mod = codegen_path_is_time_module(resolved);
            free(resolved);

            if (!imported) {
                fprintf(stderr, "error: Failed to compile imported module '%s'\n", import_path);
                return NULL;
            }

            // Track import bindings for this module
            if (stmt->as.import_stmt.is_namespace) {
                // Namespace imports don't need individual bindings - they're accessed via object
                if (is_time_mod) {
                    ctx->deps.asyncify = 1;
                }
            } else {
                // Named imports: track each import binding
                for (int j = 0; j < stmt->as.import_stmt.num_imports; j++) {
                    const char *import_name = stmt->as.import_stmt.import_names[j];
                    if (is_time_mod && strcmp(import_name, "sleep") == 0) {
                        ctx->deps.asyncify = 1;
                    }
                    const char *alias = stmt->as.import_stmt.import_aliases[j];
                    const char *bind_name = alias ? alias : import_name;

                    ExportedSymbol *exp = module_find_export(imported, import_name);
                    if (exp) {
                        // Determine the correct module prefix for this export.
                        // For re-exported symbols, the mangled_name belongs to a
                        // different module than `imported`; extract the real prefix
                        // from the mangled name (everything up to and including the
                        // last underscore before the symbol name).
                        const char *use_prefix = imported->module_prefix;
                        char re_prefix[CODEGEN_MANGLED_NAME_SIZE];
                        if (strncmp(exp->mangled_name, imported->module_prefix,
                                    strlen(imported->module_prefix)) != 0) {
                            // Re-exported symbol: extract prefix from mangled name
                            // mangled_name is like "_mod3_Server", prefix is "_mod3_"
                            size_t name_len = strlen(exp->name);
                            size_t mangled_len = strlen(exp->mangled_name);
                            if (mangled_len > name_len) {
                                size_t prefix_len = mangled_len - name_len;
                                if (prefix_len < sizeof(re_prefix)) {
                                    memcpy(re_prefix, exp->mangled_name, prefix_len);
                                    re_prefix[prefix_len] = '\0';
                                    use_prefix = re_prefix;
                                }
                            }
                        }
                        // Track this as an import binding with original name, module prefix, and func info
                        int is_extern = module_is_extern_fn(imported, import_name);
                        module_add_import(module, bind_name, import_name, use_prefix,
                                        exp->is_function, exp->num_params, is_extern, exp->has_rest);
                    }
                }
            }
        } else if (stmt->type == STMT_EXPORT && stmt->as.export_stmt.is_reexport) {
            // Re-export: export { X } from "./other.hml"
            // Compile the source module so its exports are available
            char *reexport_path = stmt->as.export_stmt.module_path;
            char *resolved = resolve_module_path(cache->resolver, absolute_path, reexport_path);
            if (!resolved) {
                fprintf(stderr, "error: Could not resolve re-export source '%s' in '%s'\n", reexport_path, absolute_path);
                return NULL;
            }

            CompiledModule *reexported = module_compile(ctx, resolved);
            free(resolved);

            if (!reexported) {
                fprintf(stderr, "error: Failed to compile re-export source '%s'\n", reexport_path);
                return NULL;
            }
        }
    }

    // Second pass: collect exports
    for (int i = 0; i < module->num_statements; i++) {
        Stmt *stmt = module->statements[i];
        if (stmt->type == STMT_EXPORT) {
            if (stmt->as.export_stmt.is_declaration) {
                Stmt *decl = stmt->as.export_stmt.declaration;
                const char *name = NULL;
                int is_function = 0;
                int num_params = 0;
                int has_rest = 0;
                if (decl->type == STMT_LET) {
                    name = decl->as.let.name;
                    // Check if value is a function expression
                    if (decl->as.let.value && decl->as.let.value->type == EXPR_FUNCTION) {
                        is_function = 1;
                        num_params = decl->as.let.value->as.function.num_params;
                        has_rest = decl->as.let.value->as.function.rest_param != NULL;
                    }
                } else if (decl->type == STMT_CONST) {
                    name = decl->as.const_stmt.name;
                    // Check if value is a function expression
                    if (decl->as.const_stmt.value && decl->as.const_stmt.value->type == EXPR_FUNCTION) {
                        is_function = 1;
                        num_params = decl->as.const_stmt.value->as.function.num_params;
                        has_rest = decl->as.const_stmt.value->as.function.rest_param != NULL;
                    }
                } else if (decl->type == STMT_EXTERN_FN) {
                    name = decl->as.extern_fn.function_name;
                    is_function = 1;
                    num_params = decl->as.extern_fn.num_params;
                }
                if (name) {
                    char mangled[CODEGEN_MANGLED_NAME_SIZE];
                    snprintf(mangled, sizeof(mangled), "%s%s", module->module_prefix, name);
                    module_add_export(module, name, mangled, is_function, num_params, has_rest);
                }
            } else if (stmt->as.export_stmt.is_reexport) {
                // Re-export: export { X } from "./other.hml"
                // Look up the source module (already compiled in first pass) and
                // re-export its symbols under this module's namespace.
                char *reexport_path = stmt->as.export_stmt.module_path;
                char *resolved = resolve_module_path(cache->resolver, absolute_path, reexport_path);
                CompiledModule *reexported = resolved ? module_get_cached(cache, resolved) : NULL;
                free(resolved);

                for (int j = 0; j < stmt->as.export_stmt.num_exports; j++) {
                    const char *name = stmt->as.export_stmt.export_names[j];
                    const char *alias = stmt->as.export_stmt.export_aliases[j];
                    const char *export_name = alias ? alias : name;

                    if (reexported) {
                        ExportedSymbol *src_exp = module_find_export(reexported, name);
                        if (src_exp) {
                            // Re-export using the source module's mangled name directly
                            module_add_export(module, export_name, src_exp->mangled_name,
                                            src_exp->is_function, src_exp->num_params, src_exp->has_rest);
                        } else {
                            fprintf(stderr, "error: '%s' is not exported from re-export source '%s'\n",
                                    name, reexport_path);
                        }
                    }
                }
            } else {
                // Export list - need to find the declaration to get function info
                for (int j = 0; j < stmt->as.export_stmt.num_exports; j++) {
                    const char *name = stmt->as.export_stmt.export_names[j];
                    const char *alias = stmt->as.export_stmt.export_aliases[j];
                    const char *export_name = alias ? alias : name;

                    // Look for the declaration to determine if it's a function
                    int is_function = 0;
                    int num_params = 0;
                    int has_rest = 0;
                    for (int k = 0; k < module->num_statements; k++) {
                        Stmt *s = module->statements[k];
                        if (s->type == STMT_LET && strcmp(s->as.let.name, name) == 0) {
                            if (s->as.let.value && s->as.let.value->type == EXPR_FUNCTION) {
                                is_function = 1;
                                num_params = s->as.let.value->as.function.num_params;
                                has_rest = s->as.let.value->as.function.rest_param != NULL;
                            }
                            break;
                        } else if (s->type == STMT_CONST && strcmp(s->as.const_stmt.name, name) == 0) {
                            if (s->as.const_stmt.value && s->as.const_stmt.value->type == EXPR_FUNCTION) {
                                is_function = 1;
                                num_params = s->as.const_stmt.value->as.function.num_params;
                                has_rest = s->as.const_stmt.value->as.function.rest_param != NULL;
                            }
                            break;
                        }
                    }

                    char mangled[CODEGEN_MANGLED_NAME_SIZE];
                    snprintf(mangled, sizeof(mangled), "%s%s", module->module_prefix, name);
                    module_add_export(module, export_name, mangled, is_function, num_params, has_rest);
                }
            }
        }
    }

    // Third pass: add implicit exports for top-level functions without explicit exports
    // This allows modules to work without explicit export statements (like @stdlib modules)
    for (int i = 0; i < module->num_statements; i++) {
        Stmt *stmt = module->statements[i];
        if (stmt->type == STMT_LET && stmt->as.let.value &&
            stmt->as.let.value->type == EXPR_FUNCTION) {
            const char *name = stmt->as.let.name;
            // Check if already exported
            if (!module_find_export(module, name)) {
                char mangled[CODEGEN_MANGLED_NAME_SIZE];
                snprintf(mangled, sizeof(mangled), "%s%s", module->module_prefix, name);
                int num_params = stmt->as.let.value->as.function.num_params;
                int has_rest = stmt->as.let.value->as.function.rest_param != NULL;
                module_add_export(module, name, mangled, 1, num_params, has_rest);
            }
        } else if (stmt->type == STMT_CONST && stmt->as.const_stmt.value &&
                   stmt->as.const_stmt.value->type == EXPR_FUNCTION) {
            const char *name = stmt->as.const_stmt.name;
            // Check if already exported
            if (!module_find_export(module, name)) {
                char mangled[CODEGEN_MANGLED_NAME_SIZE];
                snprintf(mangled, sizeof(mangled), "%s%s", module->module_prefix, name);
                int num_params = stmt->as.const_stmt.value->as.function.num_params;
                int has_rest = stmt->as.const_stmt.value->as.function.rest_param != NULL;
                module_add_export(module, name, mangled, 1, num_params, has_rest);
            }
        }
    }

    module->state = CMOD_LOADED;
    return module;
}
