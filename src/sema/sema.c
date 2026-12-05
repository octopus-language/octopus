#include "sema/sema_internal.h"
#include "sema/comptime.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

/* --- Context Lifecycle --- */

void oc_sema_env_init(OcSemaEnv *env, const OcProgram *prog, OcDiagEngine *diag, OcSemaResult *res) {
    OC_ASSERT(env != NULL && res != NULL);
    memset(env, 0, sizeof(*env));
    env->prog = prog;
    env->diag = diag;
    env->res = res;
    oc_ptrmap_init(&env->body_state, &res->arena, 256u);
    oc_ptrmap_init(&env->inst_fn_seen, &res->arena, 64u);
    oc_hash_index_init(&env->concrete_impl_index);
    oc_ptrmap_init(&env->impls_by_target, &res->arena, 64u);
    oc_ptrmap_init(&env->generic_impls_by_iface, &res->arena, 32u);
}

void oc_sema_env_destroy(OcSemaEnv *env) {
    if (env == NULL) return;
    oc_generic_cache_free(&env->generic_cache);
    oc_hash_index_free(&env->concrete_impl_index);
    free(env->generic_impls);
    env->generic_impls = NULL;
    env->generic_impl_count = 0;
    env->generic_impl_cap = 0;
}

void oc_fn_ctx_init(OcFnCtx *fn) {
    OC_ASSERT(fn != NULL);
    memset(fn, 0, sizeof(*fn));
    oc_narrow_state_init(&fn->narrow);
    oc_flow_init(&fn->flow);
}

void oc_fn_ctx_free(OcFnCtx *fn) {
    if (fn == NULL) return;
    oc_narrow_state_free(&fn->narrow);
    for (size_t i = 0; i < fn->type_loop_count; i++) {
        oc_narrow_state_free(&fn->type_loops[i].break_narrow);
    }
    free(fn->type_loops);
    oc_flow_free(&fn->flow);
    free(fn->locals);
    for (size_t i = 0; i < fn->loop_stack_count; i++) {
        oc_flow_free(&fn->loop_stack[i].break_flow);
        oc_flow_free(&fn->loop_stack[i].continue_flow);
    }
    free(fn->loop_stack);
    memset(fn, 0, sizeof(*fn));
}

OcSemaCtx oc_sema_ctx_make(OcSemaEnv *env, OcModCtx mod, OcScope *scope) {
    OcSemaCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.env = env;
    ctx.mod = mod;
    ctx.scope = scope != NULL ? scope : mod.scope;
    oc_fn_ctx_init(&ctx.fn);
    return ctx;
}

void oc_sema_ctx_destroy(OcSemaCtx *ctx) {
    if (ctx == NULL) return;
    oc_fn_ctx_free(&ctx->fn);
}

OcExprRes *oc_sema_expr_res_mut(OcSemaResult *res, const OcExpr *expr) {
    if (res == NULL || expr == NULL) return NULL;
    OcExprRes *r = (OcExprRes *)oc_ptrmap_get(&res->exprs, expr);
    if (r == NULL) {
        r = (OcExprRes *)oc_arena_alloc_zero(&res->arena, sizeof(OcExprRes));
        OC_ASSERT(r != NULL);
        oc_ptrmap_put(&res->exprs, &res->arena, expr, r);
    }
    return r;
}

OcStmtRes *oc_sema_stmt_res_mut(OcSemaResult *res, const OcStmt *stmt) {
    if (res == NULL || stmt == NULL) return NULL;
    OcStmtRes *r = (OcStmtRes *)oc_ptrmap_get(&res->stmts, stmt);
    if (r == NULL) {
        r = (OcStmtRes *)oc_arena_alloc_zero(&res->arena, sizeof(OcStmtRes));
        OC_ASSERT(r != NULL);
        oc_ptrmap_put(&res->stmts, &res->arena, stmt, r);
    }
    return r;
}

OcItemRes *oc_sema_item_res_mut(OcSemaResult *res, const OcItem *item) {
    if (res == NULL || item == NULL) return NULL;
    OcItemRes *r = (OcItemRes *)oc_ptrmap_get(&res->items, item);
    if (r == NULL) {
        r = (OcItemRes *)oc_arena_alloc_zero(&res->arena, sizeof(OcItemRes));
        OC_ASSERT(r != NULL);
        oc_ptrmap_put(&res->items, &res->arena, item, r);
    }
    return r;
}

/* --- Symbol & Local Helpers --- */

OcSymbol *oc_sema_alloc_symbol(OcSemaCtx *ctx, OcSymbolKind kind, OcStr name, OcSpan span) {
    OcSymbol *sym = (OcSymbol *)oc_arena_alloc_zero(&ctx->env->res->arena, sizeof(OcSymbol));
    OC_ASSERT(sym != NULL);
    sym->kind = kind;
    sym->name = name;
    sym->span = span;
    sym->local_id = UINT32_MAX;
    return sym;
}

uint32_t oc_sema_register_local(OcSemaCtx *ctx, OcSymbol *sym, OcInitState init) {
    OC_UNUSED(init);
    if (ctx->fn.local_count >= ctx->fn.local_cap) {
        size_t new_cap = ctx->fn.local_cap == 0 ? 32u : ctx->fn.local_cap * 2u;
        OcSymbol **next = (OcSymbol **)realloc(ctx->fn.locals, new_cap * sizeof(OcSymbol *));
        OC_ASSERT(next != NULL);
        ctx->fn.locals = next;
        ctx->fn.local_cap = new_cap;
    }
    uint32_t id = (uint32_t)ctx->fn.local_count++;
    ctx->fn.locals[id] = sym;
    sym->local_id = id;

    oc_narrow_state_ensure(&ctx->fn.narrow, ctx->fn.local_count);
    ctx->fn.narrow.narrowed[id] = NULL;
    return id;
}

/* --- Multi-Pass Module Analysis --- */

static void predeclare_primitives(OcSemaCtx *ctx) {
    OcTypeTable *tt = &ctx->env->res->types;
    struct {
        const char *name;
        OcType *type;
    } prims[] = {
        { "void",     tt->ty_void },
        { "noreturn", tt->ty_noreturn },
        { "bool",     tt->ty_bool },
        { "str",      tt->ty_str },
        { "i8",       tt->ty_i8 },
        { "i16",      tt->ty_i16 },
        { "i32",      tt->ty_i32 },
        { "i64",      tt->ty_i64 },
        { "isize",    tt->ty_isize },
        { "u8",       tt->ty_u8 },
        { "u16",      tt->ty_u16 },
        { "u32",      tt->ty_u32 },
        { "u64",      tt->ty_u64 },
        { "usize",    tt->ty_usize },
        { "f32",      tt->ty_f32 },
        { "f64",      tt->ty_f64 },
        { "anyerror", tt->ty_any_error }
    };

    for (size_t i = 0; i < OC_ARRAY_LEN(prims); i++) {
        OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE,
                                             oc_str_from_cstr(prims[i].name),
                                             oc_span_make(0, 0));
        sym->type = prims[i].type;
        sym->is_resolved = true;
        oc_scope_insert(ctx->env->res->root_scope, sym);
    }
}

void oc_sema_insert_top_symbol(OcSemaCtx *ctx, OcSymbol *sym) {
    OcScope *mscope = ctx->mod.scope;
    OcSymbol *existing = oc_scope_lookup_local(mscope, sym->name);
    if (existing != NULL) {
        oc_sema_error(ctx, sym->span, "duplicate declaration of '" OC_STR_FMT "'",
                      OC_STR_ARG(sym->name));
        oc_sema_note(ctx, existing->span, "previous declaration of '" OC_STR_FMT "' is here",
                     OC_STR_ARG(existing->name));
        return;
    }
    sym->module_prefix = ctx->mod.prefix;
    sym->def_source = ctx->mod.source;
    sym->def_module_scope = mscope;
    oc_scope_insert(mscope, sym);
}

static void insert_top_symbol(OcSemaCtx *ctx, OcSymbol *sym) {
    oc_sema_insert_top_symbol(ctx, sym);
}

void oc_sema_collect_interface(OcSemaCtx *ctx, const OcItem *item) {
    const OcIdent *name = &item->as.interface_decl.name;
    OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE, name->name, name->span);
    sym->is_pub = item->is_pub;
    sym->is_resolved = true;
    sym->item_decl = item;
    if (item->as.interface_decl.generic_param_count > 0) {
        oc_sema_validate_generic_params(ctx, item, item->as.interface_decl.generic_params,
                                        item->as.interface_decl.generic_param_count);
        sym->is_generic = true;
    } else {
        sym->type = oc_sema_new_interface_type(ctx, item, item, name->name, name->name, name->name,
                                               ctx->mod.prefix, item->is_pub, ctx->mod.source,
                                               ctx->mod.scope, NULL, NULL, 0);
        oc_sema_item_res_mut(ctx->env->res, item)->type = sym->type;
    }
    insert_top_symbol(ctx, sym);
}

/* Numbers a new error set's variants after every code given so far: codes are unique in the
 * program (modules are analyzed together), so errors of different sets stay distinct in `!T` */
static void register_error_set(OcSemaResult *res, OcErrorSetInfo *info) {
    info->first_code = res->error_code_count + 1u;
    res->error_code_count += (uint32_t)info->variant_count;
    if (res->error_set_count >= res->error_set_cap) {
        size_t nc = res->error_set_cap == 0 ? 16u : res->error_set_cap * 2u;
        const OcErrorSetInfo **next = (const OcErrorSetInfo **)realloc((void *)res->error_sets,
                                                                        nc * sizeof(*next));
        OC_ASSERT(next != NULL);
        res->error_sets = next;
        res->error_set_cap = nc;
    }
    res->error_sets[res->error_set_count++] = info;
}

/* `@link("m")` on an extern declaration links the C library `m` (`-lm`) */
static bool link_name_ok(OcStr name) {
    if (name.len == 0 || name.len > 64u || name.data[0] == '-') return false;
    for (size_t i = 0; i < name.len; i++) {
        char ch = name.data[i];
        bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                  ch == '_' || ch == '-' || ch == '.' || ch == '+';
        if (!ok) return false;
    }
    return true;
}

static void check_fn_attrs(OcSemaCtx *ctx, const OcItem *item) {
    for (size_t a = 0; a < item->attr_count; a++) {
        const OcAttr *attr = &item->attrs[a];
        if (oc_str_eq_cstr(attr->name.name, "format") || oc_str_eq_cstr(attr->name.name, "test")) {
            continue; /* `@format`: calls have their format string checked; `@test`: `oc test` */
        }
        if (!oc_str_eq_cstr(attr->name.name, "link")) {
            oc_sema_warning(ctx, attr->span, "unknown attribute '@" OC_STR_FMT "'",
                            OC_STR_ARG(attr->name.name));
            continue;
        }
        if (item->kind != OC_ITEM_EXTERN_FN) {
            oc_sema_error(ctx, attr->span, "'@link' belongs on an 'extern' declaration");
            continue;
        }
        if (attr->arg_count != 1 || attr->args[0]->kind != OC_EXPR_STRING_LIT) {
            oc_sema_error(ctx, attr->span, "'@link' takes one string: the library name, as in '@link(\"m\")'");
            continue;
        }
        OcStr lib = oc_comptime_decode_str_lit(&ctx->env->res->arena, attr->args[0]->as.lit_text);
        if (!link_name_ok(lib)) {
            oc_sema_error(ctx, attr->args[0]->span,
                          "invalid library name '" OC_STR_FMT "' (letters, digits, '_', '-', '.' and '+')",
                          OC_STR_ARG(lib));
        }
    }
}

static void pass1_collect_decls(OcSemaCtx *ctx) {
    OcArena *arena = &ctx->env->res->arena;
    OcTypeTable *tt = &ctx->env->res->types;

    for (size_t i = 0; i < ctx->mod.ast->item_count; i++) {
        const OcItem *item = ctx->mod.ast->items[i];
        switch (item->kind) {
            case OC_ITEM_IMPORT: {
                OcIdent bind = item->as.import_decl.has_alias
                    ? item->as.import_decl.alias
                    : item->as.import_decl.path[item->as.import_decl.path_count - 1u];
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_IMPORT, bind.name, bind.span);
                sym->type = oc_type_new_module(tt, bind.name);
                sym->is_pub = item->is_pub;
                sym->is_resolved = true;
                sym->item_decl = item;
                if (ctx->env->prog != NULL && ctx->mod.index < ctx->env->prog->module_count) {
                    const OcLoadedModule *lm = &ctx->env->prog->modules[ctx->mod.index];
                    if (lm->item_import_mod != NULL && lm->item_import_mod[i] < ctx->env->res->module_scope_count) {
                        size_t dep_idx = lm->item_import_mod[i];
                        sym->module_scope = ctx->env->res->module_scopes[dep_idx];
                        sym->module_prefix = oc_str_from_cstr(ctx->env->prog->modules[dep_idx].symbol_prefix);
                    }
                }
                insert_top_symbol(ctx, sym);
                break;
            }

            case OC_ITEM_STRUCT: {
                if (item->as.struct_decl.generic_param_count > 0) {
                    oc_sema_validate_generic_params(ctx, item,
                                                    item->as.struct_decl.generic_params,
                                                    item->as.struct_decl.generic_param_count);
                    OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE,
                                                         item->as.struct_decl.name.name,
                                                         item->as.struct_decl.name.span);
                    sym->is_pub = item->is_pub;
                    sym->is_generic = true;
                    sym->is_resolved = true;
                    sym->item_decl = item;
                    insert_top_symbol(ctx, sym);
                    break;
                }

                OcStructInfo *info = (OcStructInfo *)oc_arena_alloc_zero(arena, sizeof(OcStructInfo));
                OC_ASSERT(info != NULL);
                info->name = item->as.struct_decl.name.name;
                info->base_name = info->name;
                info->mangled_name = info->name;
                info->module_prefix = ctx->mod.prefix;
                info->span = item->as.struct_decl.name.span;
                info->item = item;
                info->def_source = ctx->mod.source;
                info->def_module_scope = ctx->mod.scope;
                info->type_scope = ctx->mod.scope;
                info->is_extern = item->as.struct_decl.is_extern;
                info->is_union = item->as.struct_decl.is_union;

                OcType *ty = oc_type_new_struct(tt, info);
                info->self_type = ty;
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE, info->name, info->span);
                sym->type = ty;
                sym->is_pub = item->is_pub;
                sym->is_extern = info->is_extern;
                sym->is_resolved = true;
                sym->item_decl = item;
                insert_top_symbol(ctx, sym);
                oc_sema_item_res_mut(ctx->env->res, item)->type = ty;

                if (info->is_extern) {
                    oc_sema_add_unsafe_entry(ctx, OC_UNSAFE_EXTERN_STRUCT, item->span,
                                             OC_STR_LIT(""), info->name);
                }
                break;
            }

            case OC_ITEM_ENUM: {
                if (item->as.enum_decl.generic_param_count > 0) {
                    oc_sema_validate_generic_params(ctx, item,
                                                    item->as.enum_decl.generic_params,
                                                    item->as.enum_decl.generic_param_count);
                    OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE,
                                                         item->as.enum_decl.name.name,
                                                         item->as.enum_decl.name.span);
                    sym->is_pub = item->is_pub;
                    sym->is_generic = true;
                    sym->is_resolved = true;
                    sym->item_decl = item;
                    insert_top_symbol(ctx, sym);
                    break;
                }

                OcEnumInfo *info = (OcEnumInfo *)oc_arena_alloc_zero(arena, sizeof(OcEnumInfo));
                OC_ASSERT(info != NULL);
                info->name = item->as.enum_decl.name.name;
                info->base_name = info->name;
                info->mangled_name = info->name;
                info->module_prefix = ctx->mod.prefix;
                info->span = item->as.enum_decl.name.span;
                info->item = item;

                OcType *ty = oc_type_new_enum(tt, info);
                info->self_type = ty;
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE, info->name, info->span);
                sym->type = ty;
                sym->is_pub = item->is_pub;
                sym->is_resolved = true;
                sym->item_decl = item;
                insert_top_symbol(ctx, sym);
                oc_sema_item_res_mut(ctx->env->res, item)->type = ty;
                break;
            }

            case OC_ITEM_ERROR: {
                OcErrorSetInfo *info = (OcErrorSetInfo *)oc_arena_alloc_zero(arena, sizeof(OcErrorSetInfo));
                OC_ASSERT(info != NULL);
                info->name = item->as.error_decl.name.name;
                info->span = item->as.error_decl.name.span;
                info->item = item;
                info->variants = item->as.error_decl.variants;
                info->variant_count = item->as.error_decl.variant_count;
                register_error_set(ctx->env->res, info);

                /* Check duplicate error variants */
                for (size_t a = 0; a < info->variant_count; a++) {
                    for (size_t b = a + 1u; b < info->variant_count; b++) {
                        if (oc_str_eq(info->variants[a].name, info->variants[b].name)) {
                            oc_sema_error(ctx, info->variants[b].span,
                                          "duplicate error variant '" OC_STR_FMT "' in error set '" OC_STR_FMT "'",
                                          OC_STR_ARG(info->variants[b].name), OC_STR_ARG(info->name));
                        }
                    }
                }

                OcType *ty = oc_type_new_error_set(tt, info);
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE, info->name, info->span);
                sym->type = ty;
                sym->is_pub = item->is_pub;
                sym->is_resolved = true;
                sym->item_decl = item;
                insert_top_symbol(ctx, sym);
                oc_sema_item_res_mut(ctx->env->res, item)->type = ty;
                break;
            }

            case OC_ITEM_INTERFACE:
                oc_sema_collect_interface(ctx, item);
                break;

            case OC_ITEM_IMPL:
                oc_sema_collect_impl(ctx, item);
                break;

            case OC_ITEM_TYPE_ALIAS: {
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE,
                                                     item->as.type_alias.name.name,
                                                     item->as.type_alias.name.span);
                sym->is_pub = item->is_pub;
                sym->item_decl = item;
                insert_top_symbol(ctx, sym);
                break;
            }

            case OC_ITEM_CONST: {
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_CONST,
                                                     item->as.const_decl.name.name,
                                                     item->as.const_decl.name.span);
                sym->is_pub = item->is_pub;
                sym->item_decl = item;
                insert_top_symbol(ctx, sym);
                break;
            }

            case OC_ITEM_VAR: {
                /* A global variable: a mutable place with static storage (local_id stays unset) */
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_VAR,
                                                     item->as.const_decl.name.name,
                                                     item->as.const_decl.name.span);
                sym->is_pub = item->is_pub;
                sym->is_mut = true;
                sym->item_decl = item;
                insert_top_symbol(ctx, sym);
                break;
            }

            case OC_ITEM_FN:
            case OC_ITEM_EXTERN_FN: {
                if (item->as.fn_decl.generic_param_count > 0) {
                    oc_sema_validate_generic_params(ctx, item,
                                                    item->as.fn_decl.generic_params,
                                                    item->as.fn_decl.generic_param_count);
                }
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_FN,
                                                     item->as.fn_decl.name.name,
                                                     item->as.fn_decl.name.span);
                sym->is_pub = item->is_pub;
                sym->is_extern = (item->kind == OC_ITEM_EXTERN_FN);
                sym->is_export = item->as.fn_decl.is_export;
                sym->is_generic = (item->as.fn_decl.generic_param_count > 0);
                sym->item_decl = item;
                insert_top_symbol(ctx, sym);
                check_fn_attrs(ctx, item);
                if (sym->is_export && sym->is_generic) {
                    oc_sema_error(ctx, item->as.fn_decl.name.span,
                                  "an 'export fn' cannot have generic parameters");
                }
                if (sym->is_export && oc_str_eq_cstr(sym->name, "main")) {
                    oc_sema_error(ctx, item->as.fn_decl.name.span,
                                  "'main' is the program entry point and cannot be an 'export fn'");
                }

                if (sym->is_extern) {
                    OcStrBuf det;
                    oc_strbuf_init(&det);
                    oc_strbuf_push_cstr(&det, "extern");
                    if (item->as.fn_decl.abi.len > 0) {
                        oc_strbuf_push_char(&det, ' ');
                        oc_strbuf_push_str(&det, item->as.fn_decl.abi);
                    }
                    oc_strbuf_push_cstr(&det, " fn ");
                    oc_strbuf_push_str(&det, sym->name);
                    char *copy = oc_arena_strdup_n(arena, oc_strbuf_cstr(&det), det.len);
                    OcStr detail = copy != NULL ? oc_str_from_parts(copy, det.len) : sym->name;
                    oc_strbuf_free(&det);
                    oc_sema_add_unsafe_entry(ctx, OC_UNSAFE_EXTERN_FN, item->span,
                                             OC_STR_LIT(""), detail);
                }
                break;
            }
        }
    }

    /* `@derive(...)` impls are generated once every declaration of the module is known */
    for (size_t i = 0; i < ctx->mod.ast->item_count; i++) {
        const OcItem *item = ctx->mod.ast->items[i];
        if (item->kind == OC_ITEM_STRUCT || item->kind == OC_ITEM_ENUM ||
            item->kind == OC_ITEM_FN || item->kind == OC_ITEM_CONST) {
            for (size_t a = 0; a < item->attr_count; a++) {
                if (oc_str_eq_cstr(item->attrs[a].name.name, "derive")) {
                    oc_sema_collect_derives(ctx, item);
                    break;
                }
            }
        }
    }
}

/* Checks a top-level constant's initializer in its module scope and records its type and value */
static void resolve_const_item(OcSemaCtx *ctx, OcSymbol *sym) {
    OcTypeTable *tt = &ctx->env->res->types;
    const OcItem *item = sym->item_decl;
    const OcExpr *value = item->as.const_decl.value;
    OcScope *saved_scope = ctx->scope;
    ctx->scope = ctx->mod.scope;
    sym->is_resolving = true;

    OcType *ann_ty = item->as.const_decl.type_ann != NULL
        ? oc_sema_resolve_type(ctx, item->as.const_decl.type_ann)
        : NULL;
    OcExprInfo init_info = oc_sema_check_expr_rvalue(ctx, value, ann_ty);
    OcType *final_ty = NULL;
    if (ann_ty != NULL) {
        oc_sema_check_coerce(ctx, value, &init_info, ann_ty, "constant declaration");
        final_ty = ann_ty;
    } else {
        final_ty = oc_sema_default_type(ctx, init_info.type);
        if (final_ty->kind == OC_TY_NULL) {
            oc_sema_error(ctx, value->span,
                          "cannot infer type of 'null' constant without an explicit optional type");
            final_ty = tt->ty_error;
        }
    }

    if (!oc_type_is_error(final_ty) && oc_type_is_owning(final_ty)) {
        oc_sema_error(ctx, item->as.const_decl.name.span,
                      "constant '" OC_STR_FMT "' cannot have owning type '%s'",
                      OC_STR_ARG(sym->name),
                      oc_type_to_cstr(&ctx->env->res->arena, final_ty));
    } else if (init_info.is_const && oc_sema_const_val_fits(final_ty, init_info.const_val)) {
        sym->const_val = init_info.const_val;
    } else if (!oc_type_is_error(final_ty) && !init_info.is_const) {
        oc_sema_check_const_initializer(ctx, value, sym->name);
    }
    /* A self-referential cycle has already reported and marked the symbol */
    if (sym->type == NULL || !oc_type_is_error(sym->type)) {
        sym->type = final_ty;
    }
    sym->is_resolving = false;
    sym->is_resolved = true;
    oc_sema_item_res_mut(ctx->env->res, item)->type = sym->type;
    ctx->scope = saved_scope;
}

/* Checks a global `var`'s type and initializer, which must be a compile-time constant: globals
 * are laid out in the program's data before it starts */
static void resolve_global_var(OcSemaCtx *ctx, OcSymbol *sym) {
    OcTypeTable *tt = &ctx->env->res->types;
    const OcItem *item = sym->item_decl;
    const OcExpr *value = item->as.const_decl.value;
    OcScope *saved_scope = ctx->scope;
    ctx->scope = ctx->mod.scope;

    OcType *ann_ty = item->as.const_decl.type_ann != NULL
        ? oc_sema_resolve_type(ctx, item->as.const_decl.type_ann)
        : NULL;
    OcExprInfo init_info = oc_sema_check_expr_rvalue(ctx, value, ann_ty);
    OcType *final_ty = NULL;
    if (ann_ty != NULL) {
        oc_sema_check_coerce(ctx, value, &init_info, ann_ty, "global variable declaration");
        final_ty = ann_ty;
    } else {
        final_ty = oc_sema_default_type(ctx, init_info.type);
        if (final_ty->kind == OC_TY_NULL) {
            oc_sema_error(ctx, value->span,
                          "cannot infer type of 'null' global without an explicit optional type");
            final_ty = tt->ty_error;
        }
    }
    if (!oc_type_is_error(final_ty) && oc_type_is_owning(final_ty)) {
        oc_sema_error(ctx, item->as.const_decl.name.span,
                      "global variable '" OC_STR_FMT "' cannot have owning type '%s'",
                      OC_STR_ARG(sym->name), oc_type_to_cstr(&ctx->env->res->arena, final_ty));
        oc_sema_note(ctx, item->as.const_decl.name.span,
                     "a global is never destroyed, so nothing would call its 'deinit'; keep the "
                     "resource in 'main' and pass it down, or store a pointer to it");
    } else if (!oc_type_is_error(final_ty) && !init_info.is_const) {
        oc_sema_check_static_initializer(ctx, value, sym->name, true);
    }
    sym->type = final_ty;
    sym->is_resolved = true;
    oc_sema_item_res_mut(ctx->env->res, item)->type = sym->type;
    ctx->scope = saved_scope;
}

void oc_sema_resolve_const_sym(OcSemaCtx *ctx, OcSymbol *sym) {
    if (sym == NULL || sym->kind != OC_SYM_CONST || sym->is_resolved) return;
    const OcItem *item = sym->item_decl;
    if (item == NULL || item->kind != OC_ITEM_CONST || item->as.const_decl.value == NULL) return;
    /* Constants of other modules were resolved when their module was analyzed */
    if (!oc_str_eq(sym->module_prefix, ctx->mod.prefix)) return;
    if (sym->is_resolving) {
        oc_sema_error(ctx, item->as.const_decl.name.span,
                      "constant '" OC_STR_FMT "' depends on its own value", OC_STR_ARG(sym->name));
        sym->type = ctx->env->res->types.ty_error;
        return;
    }
    /* `comptime` initializers may call functions, so they wait until signatures are known */
    if (!ctx->mod.comptime_consts_ready && item->as.const_decl.value->kind == OC_EXPR_COMPTIME) return;
    resolve_const_item(ctx, sym);
}

/* Whether the program loaded `std.os`, which the entry needs for `args` and error reports */
static bool program_has_os_module(const OcSemaCtx *ctx) {
    const OcProgram *prog = ctx->env->prog;
    for (size_t m = 0; prog != NULL && m < prog->module_count; m++) {
        if (strcmp(prog->modules[m].module_name, "std.os") == 0) return true;
    }
    return false;
}

/* The root module's `main` is the program entry point: `fn main()` or `fn main(args: []str)`,
 * returning nothing, an `i32` exit status, or an error union of either (an error prints
 * "error: Name" and exits with status 1) */
static void check_main_decl(OcSemaCtx *ctx) {
    if (ctx->env->prog != NULL && ctx->mod.index != ctx->env->prog->root_index) return;
    for (size_t i = 0; i < ctx->mod.ast->item_count; i++) {
        const OcItem *item = ctx->mod.ast->items[i];
        if ((item->kind != OC_ITEM_FN && item->kind != OC_ITEM_EXTERN_FN) ||
            !oc_str_eq_cstr(item->as.fn_decl.name.name, "main")) {
            continue;
        }
        OcSpan span = item->as.fn_decl.name.span;
        if (item->kind == OC_ITEM_EXTERN_FN) {
            oc_sema_error(ctx, span, "the program entry point 'main' cannot be an 'extern' declaration");
            continue;
        }
        if (item->as.fn_decl.generic_param_count > 0) {
            oc_sema_error(ctx, span, "the program entry point 'main' cannot have generic parameters");
            continue;
        }
        const OcType *fty = oc_sema_item_type(ctx->env->res, item);
        if (fty == NULL || fty->kind != OC_TY_FN) continue;
        OcArena *ar = &ctx->env->res->arena;
        bool needs_os = false;
        if (item->as.fn_decl.param_count > 1u) {
            oc_sema_error(ctx, item->as.fn_decl.params[1].name.span,
                          "the program entry point 'main' takes at most one parameter, 'args: []str'");
        } else if (item->as.fn_decl.param_count == 1u) {
            const OcType *pt = fty->as.fn_type.params[0];
            bool ok = pt != NULL && (oc_type_is_error(pt) ||
                                     (pt->kind == OC_TY_SLICE && !pt->as.ptr.is_mut &&
                                      pt->as.ptr.elem->kind == OC_TY_STR));
            if (!ok) {
                oc_sema_error(ctx, item->as.fn_decl.params[0].name.span,
                              "the parameter of the program entry point 'main' must have type '[]str', not '%s'",
                              oc_type_to_cstr(ar, pt));
            }
            needs_os = true;
        }
        const OcType *ret = fty->as.fn_type.ret_type;
        const OcType *base = ret;
        if (ret != NULL && ret->kind == OC_TY_ERROR_UNION) {
            base = ret->as.error_union.ok_type;
            needs_os = true;
        }
        if (base != NULL && !oc_type_is_error(base) && base->kind != OC_TY_VOID && base->kind != OC_TY_I32) {
            oc_sema_error(ctx, span,
                          "the program entry point 'main' must return 'i32' (the exit status), nothing, or an "
                          "error union of those, not '%s'",
                          oc_type_to_cstr(ar, ret));
        }
        if (needs_os && !program_has_os_module(ctx)) {
            oc_sema_error(ctx, span, "this form of 'main' needs the standard library module 'std.os', "
                          "which was not found on the import path");
        }
    }
}

static void pass2_resolve_signatures(OcSemaCtx *ctx) {
    /* 2a: Resolve type aliases */
    for (size_t i = 0; i < ctx->mod.ast->item_count; i++) {
        const OcItem *item = ctx->mod.ast->items[i];
        if (item->kind != OC_ITEM_TYPE_ALIAS) continue;
        OcSymbol *sym = oc_scope_lookup_local(ctx->mod.scope, item->as.type_alias.name.name);
        if (sym == NULL || sym->item_decl != item) continue;
        OcType *resolved = oc_sema_resolve_type_alias_sym(ctx, sym);
        oc_sema_item_res_mut(ctx->env->res, item)->type = resolved;
    }

    /* 2a': Interface declarations and the bounds of generic declarations */
    oc_sema_resolve_interfaces(ctx);

    /* 2a'': Impl headers, before struct fields and signatures whose generic arguments must
     * satisfy bounds (`Store[NodeId, T]` with `impl Id for NodeId` in the same module) */
    oc_sema_resolve_impl_headers(ctx);

    /* 2b: Resolve structs (fields + method signatures), enums, and functions */
    for (size_t i = 0; i < ctx->mod.ast->item_count; i++) {
        const OcItem *item = ctx->mod.ast->items[i];
        switch (item->kind) {
            case OC_ITEM_STRUCT: {
                if (item->as.struct_decl.generic_param_count > 0) break;
                OcSymbol *sym = oc_scope_lookup_local(ctx->mod.scope, item->as.struct_decl.name.name);
                if (sym == NULL || sym->item_decl != item || sym->type == NULL ||
                    sym->type->kind != OC_TY_STRUCT) break;
                oc_sema_populate_struct_members(ctx, item, sym->type->as.struct_info);
                break;
            }

            case OC_ITEM_ENUM: {
                if (item->as.enum_decl.generic_param_count > 0) break;
                OcSymbol *sym = oc_scope_lookup_local(ctx->mod.scope, item->as.enum_decl.name.name);
                if (sym == NULL || sym->item_decl != item || sym->type == NULL ||
                    sym->type->kind != OC_TY_ENUM) break;
                oc_sema_populate_enum_variants(ctx, item, sym->type->as.enum_info);
                break;
            }

            case OC_ITEM_FN:
            case OC_ITEM_EXTERN_FN: {
                if (item->as.fn_decl.generic_param_count > 0) break;
                OcSymbol *sym = oc_scope_lookup_local(ctx->mod.scope, item->as.fn_decl.name.name);
                if (sym == NULL || sym->item_decl != item) break;
                sym->type = oc_sema_resolve_fn_signature(ctx, item, NULL, NULL);
                sym->is_resolved = true;
                oc_sema_item_res_mut(ctx->env->res, item)->type = sym->type;
                break;
            }

            default:
                break;
        }
    }

    /* 2c: Validate struct/enum layouts (catches infinite recursive value types!) */
    for (size_t i = 0; i < ctx->mod.ast->item_count; i++) {
        const OcItem *item = ctx->mod.ast->items[i];
        if (item->kind == OC_ITEM_STRUCT && item->as.struct_decl.generic_param_count == 0) {
            OcSymbol *sym = oc_scope_lookup_local(ctx->mod.scope, item->as.struct_decl.name.name);
            if (sym != NULL && sym->item_decl == item && sym->type != NULL && sym->type->kind == OC_TY_STRUCT) {
                uint64_t sz = 0, al = 1;
                if (!oc_type_layout(sym->type, &sz, &al)) {
                    oc_sema_error(ctx, item->as.struct_decl.name.span,
                                  "recursive struct '" OC_STR_FMT "' has infinite size; "
                                  "use a pointer or optional pointer to break the cycle",
                                  OC_STR_ARG(item->as.struct_decl.name.name));
                }
            }
        } else if (item->kind == OC_ITEM_ENUM && item->as.enum_decl.generic_param_count == 0) {
            OcSymbol *sym = oc_scope_lookup_local(ctx->mod.scope, item->as.enum_decl.name.name);
            if (sym != NULL && sym->item_decl == item && sym->type != NULL && sym->type->kind == OC_TY_ENUM) {
                uint64_t sz = 0, al = 1;
                if (!oc_type_layout(sym->type, &sz, &al)) {
                    oc_sema_error(ctx, item->as.enum_decl.name.span,
                                  "recursive enum '" OC_STR_FMT "' has infinite size; "
                                  "use a pointer to break the cycle",
                                  OC_STR_ARG(item->as.enum_decl.name.name));
                }
            }
        }
    }
    /* 2c': Field defaults are constants of the field's type */
    for (size_t i = 0; i < ctx->mod.ast->item_count; i++) {
        const OcItem *item = ctx->mod.ast->items[i];
        if (item->kind != OC_ITEM_STRUCT || item->as.struct_decl.generic_param_count > 0) continue;
        OcSymbol *sym = oc_scope_lookup_local(ctx->mod.scope, item->as.struct_decl.name.name);
        if (sym != NULL && sym->item_decl == item && sym->type != NULL && sym->type->kind == OC_TY_STRUCT) {
            oc_sema_check_field_defaults(ctx, item, sym->type->as.struct_info);
        }
    }

    /* 2c'': Impl members (against their interface) */
    oc_sema_resolve_impls(ctx);

    /* 2d: Resolve top-level constants in declaration order, after struct and enum members exist
     * (so struct, enum and `sizeof` constants work). A constant needed earlier, such as an
     * array length in a struct field or a constant declared later, is resolved on first use. */
    ctx->mod.comptime_consts_ready = true;
    for (size_t i = 0; i < ctx->mod.ast->item_count; i++) {
        const OcItem *item = ctx->mod.ast->items[i];
        if (item->kind != OC_ITEM_CONST) continue;
        OcSymbol *sym = oc_scope_lookup_local(ctx->mod.scope, item->as.const_decl.name.name);
        if (sym == NULL || sym->item_decl != item) continue;
        oc_sema_resolve_const_sym(ctx, sym);
    }
    ctx->mod.comptime_consts_ready = false;

    /* 2e: Global variables, whose initializers may use the constants */
    for (size_t i = 0; i < ctx->mod.ast->item_count; i++) {
        const OcItem *item = ctx->mod.ast->items[i];
        if (item->kind != OC_ITEM_VAR) continue;
        OcSymbol *sym = oc_scope_lookup_local(ctx->mod.scope, item->as.const_decl.name.name);
        if (sym == NULL || sym->item_decl != item) continue;
        resolve_global_var(ctx, sym);
    }

    check_main_decl(ctx);
}

#define OC_BODY_IN_PROGRESS ((const void *)&oc_body_state_tags[0])
#define OC_BODY_DONE        ((const void *)&oc_body_state_tags[1])
static const char oc_body_state_tags[2] = { 0, 0 };

bool oc_sema_ensure_fn_body_checked_in_scope(OcSemaCtx *ctx, const OcItem *fn_item, OcType *fn_type,
                                             OcStructInfo *owner_struct, OcScope *fn_parent_scope) {
    if (fn_item == NULL || fn_type == NULL || fn_type->kind != OC_TY_FN) return true;
    const void *state = oc_ptrmap_get(&ctx->env->body_state, fn_item);
    if (state == OC_BODY_DONE) return true;
    if (state == OC_BODY_IN_PROGRESS) return false;
    oc_ptrmap_put(&ctx->env->body_state, &ctx->env->res->arena, fn_item, OC_BODY_IN_PROGRESS);

    /* Check with a fresh per-function context at `fn_parent_scope` so caller state is isolated */
    OcSemaCtx sub = oc_sema_ctx_make(ctx->env, ctx->mod,
                                     fn_parent_scope != NULL ? fn_parent_scope : ctx->mod.scope);
    oc_sema_check_fn_body(&sub, fn_item, fn_type, owner_struct);
    oc_sema_ctx_destroy(&sub);

    oc_ptrmap_put(&ctx->env->body_state, &ctx->env->res->arena, fn_item, OC_BODY_DONE);
    return true;
}

bool oc_sema_ensure_fn_body_checked(OcSemaCtx *ctx, const OcItem *fn_item, OcType *fn_type,
                                    OcStructInfo *owner_struct) {
    return oc_sema_ensure_fn_body_checked_in_scope(ctx, fn_item, fn_type, owner_struct,
                                                   ctx->mod.scope);
}

static void pass3_check_bodies(OcSemaCtx *ctx) {
    for (size_t i = 0; i < ctx->mod.ast->item_count; i++) {
        const OcItem *item = ctx->mod.ast->items[i];
        if (item->kind == OC_ITEM_FN && item->as.fn_decl.generic_param_count == 0) {
            OcSymbol *sym = oc_scope_lookup_local(ctx->mod.scope, item->as.fn_decl.name.name);
            if (sym == NULL || sym->item_decl != item || sym->type == NULL ||
                sym->type->kind != OC_TY_FN) {
                continue;
            }
            (void)oc_sema_ensure_fn_body_checked(ctx, item, sym->type, NULL);
        } else if (item->kind == OC_ITEM_STRUCT && item->as.struct_decl.generic_param_count == 0) {
            OcSymbol *sym = oc_scope_lookup_local(ctx->mod.scope, item->as.struct_decl.name.name);
            if (sym == NULL || sym->item_decl != item || sym->type == NULL ||
                sym->type->kind != OC_TY_STRUCT) {
                continue;
            }
            OcStructInfo *info = sym->type->as.struct_info;
            for (size_t m = 0; m < info->method_count; m++) {
                if (info->methods[m].is_generic) continue;
                (void)oc_sema_ensure_fn_body_checked(ctx, info->methods[m].item, info->methods[m].fn_type, info);
            }
        }
    }
    oc_sema_check_impl_bodies(ctx);
}

/* The built-in prelude: `Ordering`, `Eq`, `Ord`, `Hash`, `Iterator` and the impls for primitive
 * types. It is analyzed into the root scope, so every module sees it; impl bodies are checked
 * (and lowered) only when used. */
static void load_prelude(OcSemaEnv *env) {
    OcModCtx prelude_mod = {
        .ast = NULL,
        .source = NULL,
        .index = SIZE_MAX,
        .prefix = OC_STR_LIT("core__"),
        .scope = env->res->root_scope,
        .comptime_consts_ready = false
    };
    OcSemaCtx ctx = oc_sema_ctx_make(env, prelude_mod, env->res->root_scope);

    OcStrBuf text;
    oc_strbuf_init(&text);
    oc_sema_prelude_text(&text);
    OcGenModule *gm = oc_sema_compile_generated(&ctx, "<prelude>", &text);
    oc_strbuf_free(&text);
    if (gm != NULL) {
        ctx.mod.ast = &gm->module;
        ctx.mod.source = &gm->source;
        pass1_collect_decls(&ctx);
        pass2_resolve_signatures(&ctx);

        OcScope *root = env->res->root_scope;
        OcSymbol *ord = oc_scope_lookup_local(root, OC_STR_LIT("Ordering"));
        if (ord != NULL) env->res->ty_ordering = ord->type;
        OcSymbol *eq = oc_scope_lookup_local(root, OC_STR_LIT("Eq"));
        if (eq != NULL && eq->type != NULL) env->res->iface_eq = eq->type->as.iface_info;
        OcSymbol *cmp = oc_scope_lookup_local(root, OC_STR_LIT("Ord"));
        if (cmp != NULL && cmp->type != NULL) env->res->iface_ord = cmp->type->as.iface_info;
        OcSymbol *hash = oc_scope_lookup_local(root, OC_STR_LIT("Hash"));
        if (hash != NULL && hash->type != NULL) env->res->iface_hash = hash->type->as.iface_info;
        OcSymbol *iter = oc_scope_lookup_local(root, OC_STR_LIT("Iterator"));
        if (iter != NULL) env->res->iface_iterator_item = iter->item_decl;
    }

    oc_sema_ctx_destroy(&ctx);
}

/* --- Public Entry Points --- */

static void init_sema_result_base(OcSemaResult *out_result, const OcModule *root_mod) {
    memset(out_result, 0, sizeof(*out_result));
    oc_arena_init(&out_result->arena, OC_ARENA_DEFAULT_BLOCK_SIZE);
    out_result->module = root_mod;

    oc_type_table_init(&out_result->types, &out_result->arena);
    out_result->root_scope = oc_scope_new(&out_result->arena, NULL, OC_SCOPE_ROOT);

    oc_ptrmap_init(&out_result->exprs, &out_result->arena, 512u);
    oc_ptrmap_init(&out_result->stmts, &out_result->arena, 256u);
    oc_ptrmap_init(&out_result->items, &out_result->arena, 128u);
    oc_ptrmap_init(&out_result->derive_origins, &out_result->arena, 32u);
    oc_ptrmap_init(&out_result->pattern_error_sets, &out_result->arena, 16u);
}

bool oc_sema_analyze(const OcModule *mod, OcDiagEngine *diag, OcSemaResult *out_result) {
    OC_ASSERT(mod != NULL);
    OC_ASSERT(out_result != NULL);

    init_sema_result_base(out_result, mod);
    out_result->module_scope = oc_scope_new(&out_result->arena, out_result->root_scope, OC_SCOPE_MODULE);

    OcSemaEnv env;
    oc_sema_env_init(&env, NULL, diag, out_result);

    OcModCtx mod_ctx = {
        .ast = mod,
        .source = mod->source,
        .index = 0u,
        .prefix = OC_STR_LIT(""),
        .scope = out_result->module_scope,
        .comptime_consts_ready = false
    };
    OcSemaCtx ctx = oc_sema_ctx_make(&env, mod_ctx, out_result->module_scope);

    predeclare_primitives(&ctx);
    load_prelude(&env);
    pass1_collect_decls(&ctx);
    pass2_resolve_signatures(&ctx);
    pass3_check_bodies(&ctx);

    oc_sema_ctx_destroy(&ctx);
    oc_sema_env_destroy(&env);

    out_result->ok = !env.had_error;
    return out_result->ok;
}

bool oc_sema_analyze_program(const OcProgram *prog, OcDiagEngine *diag, OcSemaResult *out_result) {
    OC_ASSERT(prog != NULL && prog->module_count > 0 && out_result != NULL);

    const OcModule *root_mod = &prog->modules[prog->root_index].ast;
    init_sema_result_base(out_result, root_mod);

    out_result->module_scope_count = prog->module_count;
    out_result->module_scopes = OC_ARENA_NEW_ARRAY(&out_result->arena, OcScope *, prog->module_count);
    OC_ASSERT(out_result->module_scopes != NULL);
    for (size_t m = 0; m < prog->module_count; m++) {
        out_result->module_scopes[m] = oc_scope_new(&out_result->arena, out_result->root_scope, OC_SCOPE_MODULE);
    }
    out_result->module_scope = out_result->module_scopes[prog->root_index];

    OcSemaEnv env;
    oc_sema_env_init(&env, prog, diag, out_result);

    OcModCtx root_init_mod = {
        .ast = NULL,
        .source = NULL,
        .index = SIZE_MAX,
        .prefix = OC_STR_LIT(""),
        .scope = out_result->root_scope,
        .comptime_consts_ready = false
    };
    OcSemaCtx init_ctx = oc_sema_ctx_make(&env, root_init_mod, out_result->root_scope);
    predeclare_primitives(&init_ctx);
    oc_sema_ctx_destroy(&init_ctx);
    load_prelude(&env);

    /* Analyze modules in topological order (dependencies before dependents) */
    for (size_t m = 0; m < prog->module_count; m++) {
        OcModCtx mod_ctx = {
            .ast = &prog->modules[m].ast,
            .source = prog->modules[m].source,
            .index = m,
            .prefix = oc_str_from_cstr(prog->modules[m].symbol_prefix),
            .scope = out_result->module_scopes[m],
            .comptime_consts_ready = false
        };
        OcSemaCtx ctx = oc_sema_ctx_make(&env, mod_ctx, mod_ctx.scope);

        pass1_collect_decls(&ctx);
        pass2_resolve_signatures(&ctx);
        pass3_check_bodies(&ctx);

        oc_sema_ctx_destroy(&ctx);
    }

    oc_sema_env_destroy(&env);

    out_result->ok = !env.had_error;
    return out_result->ok;
}

void oc_sema_result_destroy(OcSemaResult *res) {
    if (res == NULL) return;
    free(res->inst_fns);
    free(res->unsafe_entries);
    free(res->impls);
    free(res->vtables);
    for (size_t i = 0; i < res->gen_module_count; i++) {
        OcGenModule *gm = res->gen_modules[i];
        oc_module_destroy(&gm->module);
        oc_token_list_free(&gm->tokens);
        oc_source_free(&gm->source);
        free(gm);
    }
    free(res->gen_modules);
    free((void *)res->error_sets);
    free((void *)res->tuple_types);
    oc_arena_destroy(&res->arena);
    memset(res, 0, sizeof(*res));
}

const OcExprRes *oc_sema_expr_res(const OcSemaResult *res, const OcExpr *expr) {
    if (res == NULL || expr == NULL) return NULL;
    return (const OcExprRes *)oc_ptrmap_get(&res->exprs, expr);
}

const OcStmtRes *oc_sema_stmt_res(const OcSemaResult *res, const OcStmt *stmt) {
    if (res == NULL || stmt == NULL) return NULL;
    return (const OcStmtRes *)oc_ptrmap_get(&res->stmts, stmt);
}

const OcItemRes *oc_sema_item_res(const OcSemaResult *res, const OcItem *item) {
    if (res == NULL || item == NULL) return NULL;
    return (const OcItemRes *)oc_ptrmap_get(&res->items, item);
}

const OcType *oc_sema_expr_type(const OcSemaResult *res, const OcExpr *expr) {
    const OcExprRes *r = oc_sema_expr_res(res, expr);
    return r != NULL ? r->type : NULL;
}

const OcSymbol *oc_sema_expr_symbol(const OcSemaResult *res, const OcExpr *expr) {
    const OcExprRes *r = oc_sema_expr_res(res, expr);
    return r != NULL ? r->sym : NULL;
}

const OcType *oc_sema_item_type(const OcSemaResult *res, const OcItem *item) {
    const OcItemRes *r = oc_sema_item_res(res, item);
    return r != NULL ? r->type : NULL;
}

const OcType *oc_sema_stmt_type(const OcSemaResult *res, const OcStmt *stmt) {
    const OcStmtRes *r = oc_sema_stmt_res(res, stmt);
    return r != NULL ? r->type : NULL;
}

bool oc_sema_expr_const_u64(const OcSemaResult *res, const OcExpr *expr, uint64_t *out_val) {
    const OcExprRes *r = oc_sema_expr_res(res, expr);
    if (r == NULL || !r->has_const_u64) return false;
    if (out_val != NULL) *out_val = r->const_u64;
    return true;
}

bool oc_sema_expr_const_str(const OcSemaResult *res, const OcExpr *expr, OcStr *out_val) {
    const OcExprRes *r = oc_sema_expr_res(res, expr);
    if (r == NULL || !r->has_const_str) return false;
    if (out_val != NULL) *out_val = r->const_str;
    return true;
}

const OcMethodCall *oc_sema_method_call(const OcSemaResult *res, const OcExpr *call_expr) {
    const OcExprRes *r = oc_sema_expr_res(res, call_expr);
    return r != NULL ? r->method_call : NULL;
}

const OcOpCall *oc_sema_op_call(const OcSemaResult *res, const OcExpr *bin_expr) {
    const OcExprRes *r = oc_sema_expr_res(res, bin_expr);
    return r != NULL ? r->op_call : NULL;
}

const OcVtableInfo *oc_sema_dyn_coercion(const OcSemaResult *res, const OcExpr *expr) {
    const OcExprRes *r = oc_sema_expr_res(res, expr);
    return r != NULL ? r->dyn_vtable : NULL;
}

const OcForIter *oc_sema_for_iter(const OcSemaResult *res, const OcStmt *for_stmt) {
    const OcStmtRes *r = oc_sema_stmt_res(res, for_stmt);
    return r != NULL ? r->for_iter : NULL;
}

bool oc_sema_comptime_if_taken(const OcSemaResult *res, const OcStmt *stmt) {
    const OcStmtRes *r = oc_sema_stmt_res(res, stmt);
    return r != NULL && r->has_comptime_if && r->comptime_if_taken;
}

