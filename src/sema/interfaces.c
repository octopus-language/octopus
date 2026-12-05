#include "sema/sema_internal.h"

#include "frontend/lexer.h"
#include "frontend/parser.h"

#include <stdlib.h>
#include <string.h>

/* --- Small Helpers --- */

static OcStr arena_str_from_buf(OcSemaCtx *ctx, const OcStrBuf *buf) {
    char *copy = oc_arena_strdup_n(&ctx->env->res->arena, oc_strbuf_cstr(buf), buf->len);
    OC_ASSERT(copy != NULL);
    return oc_str_from_parts(copy, buf->len);
}

static uint64_t hash_concrete_impl(const OcType *target, const OcItem *iface_template) {
    return oc_hash_combine(oc_hash_ptr(target), oc_hash_ptr(iface_template));
}

static size_t push_impl(OcSemaCtx *ctx, OcImplInfo *impl) {
    OcSemaResult *res = ctx->env->res;
    if (res->impl_count >= res->impl_cap) {
        size_t nc = res->impl_cap == 0 ? 64u : res->impl_cap * 2u;
        OcImplInfo **next = (OcImplInfo **)realloc(res->impls, nc * sizeof(OcImplInfo *));
        OC_ASSERT(next != NULL);
        res->impls = next;
        res->impl_cap = nc;
    }
    size_t idx = res->impl_count++;
    res->impls[idx] = impl;
    return idx;
}

static void impl_list_append(OcPtrMap *map, OcArena *arena, const void *key, OcImplInfo *impl) {
    OcImplList *list = (OcImplList *)oc_ptrmap_get(map, key);
    if (list == NULL) {
        list = (OcImplList *)oc_arena_alloc_zero(arena, sizeof(OcImplList));
        OC_ASSERT(list != NULL);
        oc_ptrmap_put(map, arena, key, list);
    }
    OcImplListNode *node = OC_ARENA_NEW(arena, OcImplListNode);
    OC_ASSERT(node != NULL);
    node->impl = impl;
    node->next = NULL;
    if (list->tail != NULL) {
        list->tail->next = node;
    } else {
        list->head = node;
    }
    list->tail = node;
}

static void index_impl(OcSemaCtx *ctx, OcImplInfo *impl, size_t impl_idx) {
    if (impl == NULL || impl->bad || impl->iface_template == NULL) return;
    OcSemaEnv *env = ctx->env;
    OcArena *arena = &env->res->arena;
    if (impl->is_generic) {
        if (env->generic_impl_count >= env->generic_impl_cap) {
            size_t nc = env->generic_impl_cap == 0 ? 16u : env->generic_impl_cap * 2u;
            OcImplInfo **next = (OcImplInfo **)realloc(env->generic_impls, nc * sizeof(OcImplInfo *));
            OC_ASSERT(next != NULL);
            env->generic_impls = next;
            env->generic_impl_cap = nc;
        }
        env->generic_impls[env->generic_impl_count++] = impl;
        impl_list_append(&env->generic_impls_by_iface, arena, impl->iface_template, impl);
    } else if (impl->target != NULL) {
        oc_hash_index_insert(&env->concrete_impl_index,
                             hash_concrete_impl(impl->target, impl->iface_template), impl_idx);
        impl_list_append(&env->impls_by_target, arena, impl->target, impl);
    }
}

static OcSymbol *bind_type_name(OcSemaCtx *ctx, OcScope *scope, const char *name, OcType *ty, OcSpan span) {
    OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE, oc_str_from_cstr(name), span);
    sym->type = ty;
    sym->is_resolved = true;
    sym->is_pub = true;
    (void)oc_scope_insert(scope, sym);
    return sym;
}

/* Scope binding every generic parameter to the error type: lets a declaration's types be
 * resolved (and its unknown names reported) before any instantiation exists */
static OcScope *placeholder_scope(OcSemaCtx *ctx, OcScope *parent, const OcGenericParam *params,
                                  size_t count) {
    OcScope *sc = oc_scope_new(&ctx->env->res->arena, parent, OC_SCOPE_BLOCK);
    for (size_t i = 0; i < count; i++) {
        OcSymbol *sym = oc_sema_alloc_symbol(ctx, params[i].kind == OC_GPARAM_CONST ? OC_SYM_CONST : OC_SYM_TYPE,
                                             params[i].name.name, params[i].name.span);
        sym->type = ctx->env->res->types.ty_error;
        sym->is_resolved = true;
        (void)oc_scope_insert(sc, sym);
    }
    return sc;
}

static bool type_node_mentions_self(const OcTypeNode *t) {
    if (t == NULL) return false;
    switch (t->kind) {
        case OC_TYPE_NAMED:
            return t->as.named.segment_count == 1u && oc_str_eq_cstr(t->as.named.segments[0].name, "Self");
        case OC_TYPE_INSTANCE:
            for (size_t i = 0; i < t->as.instance.arg_count; i++) {
                if (t->as.instance.args[i].is_type && type_node_mentions_self(t->as.instance.args[i].type_node)) {
                    return true;
                }
            }
            return false;
        case OC_TYPE_PTR:
        case OC_TYPE_MANY_PTR:
        case OC_TYPE_SLICE:
            return type_node_mentions_self(t->as.ptr.elem);
        case OC_TYPE_ARRAY:
            return type_node_mentions_self(t->as.array.elem);
        case OC_TYPE_OPTIONAL:
            return type_node_mentions_self(t->as.optional.inner);
        case OC_TYPE_ERROR_UNION:
            return type_node_mentions_self(t->as.error_union.ok_type) ||
                   type_node_mentions_self(t->as.error_union.err_type);
        case OC_TYPE_FN:
            for (size_t i = 0; i < t->as.fn_type.param_count; i++) {
                if (type_node_mentions_self(t->as.fn_type.params[i])) return true;
            }
            return type_node_mentions_self(t->as.fn_type.ret_type);
        case OC_TYPE_DYN:
            return type_node_mentions_self(t->as.dyn_type.iface);
        case OC_TYPE_TUPLE:
            for (size_t i = 0; i < t->as.tuple.count; i++) {
                if (type_node_mentions_self(t->as.tuple.elems[i])) return true;
            }
            return false;
    }
    return false;
}

static OcSelfKind fn_item_self_kind(const OcItem *fn) {
    if (fn->as.fn_decl.param_count > 0 && fn->as.fn_decl.params[0].is_self) {
        return fn->as.fn_decl.params[0].self_kind;
    }
    return OC_SELF_NONE;
}

static const char *self_kind_text(OcSelfKind k) {
    switch (k) {
        case OC_SELF_REF:     return "self";
        case OC_SELF_MUT_REF: return "mut self";
        case OC_SELF_TAKE:    return "take self";
        default:              return "no receiver";
    }
}

/* `fn(self, []u8) -> usize` */
static const char *format_method_sig(OcSemaCtx *ctx, OcSelfKind sk, const OcType *fty) {
    OcStrBuf b;
    oc_strbuf_init(&b);
    oc_strbuf_push_cstr(&b, "fn(");
    bool first = true;
    if (sk != OC_SELF_NONE) {
        oc_strbuf_push_cstr(&b, self_kind_text(sk));
        first = false;
    }
    if (fty != NULL && fty->kind == OC_TY_FN) {
        for (size_t i = 0; i < fty->as.fn_type.param_count; i++) {
            if (!first) oc_strbuf_push_cstr(&b, ", ");
            oc_type_format(fty->as.fn_type.params[i], &b);
            first = false;
        }
        oc_strbuf_push_cstr(&b, ")");
        if (fty->as.fn_type.ret_type != NULL && fty->as.fn_type.ret_type->kind != OC_TY_VOID) {
            oc_strbuf_push_cstr(&b, " -> ");
            oc_type_format(fty->as.fn_type.ret_type, &b);
        }
    } else {
        oc_strbuf_push_cstr(&b, ")");
    }
    char *copy = oc_arena_strdup_n(&ctx->env->res->arena, oc_strbuf_cstr(&b), b.len);
    oc_strbuf_free(&b);
    return copy != NULL ? copy : "fn(...)";
}

/* Looks up the symbol a type node names (`Name`, `mod.Name`, `Name[...]`, `mod.Name[...]`) */
static OcSymbol *lookup_named_sym(OcSemaCtx *ctx, const OcTypeNode *node) {
    if (node == NULL) return NULL;
    const OcIdent *segs = NULL;
    size_t n = 0;
    if (node->kind == OC_TYPE_NAMED) {
        segs = node->as.named.segments;
        n = node->as.named.segment_count;
    } else if (node->kind == OC_TYPE_INSTANCE) {
        segs = node->as.instance.segments;
        n = node->as.instance.segment_count;
    } else {
        return NULL;
    }
    if (n == 0) return NULL;
    OcSymbol *sym = oc_scope_lookup(ctx->scope, segs[0].name);
    if (sym != NULL && sym->kind == OC_SYM_IMPORT && n == 2u && sym->module_scope != NULL) {
        return oc_scope_lookup_local(sym->module_scope, segs[1].name);
    }
    return n == 1u ? sym : NULL;
}

static OcStr type_module_prefix(const OcType *t, bool *out_nominal) {
    *out_nominal = true;
    if (t != NULL) {
        if (t->kind == OC_TY_STRUCT) return t->as.struct_info->module_prefix;
        if (t->kind == OC_TY_ENUM) return t->as.enum_info->module_prefix;
        if (t->kind == OC_TY_ERROR_SET) return t->as.error_set_info->module_prefix;
    }
    *out_nominal = false;
    return OC_STR_LIT("");
}

static OcStructInfo *target_struct(const OcImplInfo *impl) {
    return (impl->target != NULL && impl->target->kind == OC_TY_STRUCT) ? impl->target->as.struct_info : NULL;
}

static OcStr make_symbol_base(OcSemaCtx *ctx, const OcImplInfo *impl) {
    OcStrBuf b;
    oc_strbuf_init(&b);
    oc_strbuf_push_str(&b, impl->module_prefix);
    oc_strbuf_push_cstr(&b, "impl.");
    oc_sema_mangle_type(impl->target, &b);
    oc_strbuf_push_char(&b, '.');
    if (impl->iface != NULL) {
        oc_strbuf_push_str(&b, impl->iface->module_prefix);
        oc_strbuf_push_str(&b, impl->iface->mangled_name);
    }
    OcStr res = arena_str_from_buf(ctx, &b);
    oc_strbuf_free(&b);
    return res;
}

static OcStr method_symbol(OcSemaCtx *ctx, const OcImplInfo *impl, const OcMethodInfo *m) {
    OcStrBuf b;
    oc_strbuf_init(&b);
    oc_strbuf_push_str(&b, impl->symbol_base);
    oc_strbuf_push_char(&b, '.');
    oc_strbuf_push_str(&b, m->name);
    OcStr res = arena_str_from_buf(ctx, &b);
    oc_strbuf_free(&b);
    return res;
}

bool oc_sema_impl_visible(const OcSemaCtx *ctx, const OcImplInfo *impl) {
    if (impl->iface == NULL) return false;
    return impl->iface->is_pub || oc_str_eq(impl->iface->module_prefix, ctx->mod.prefix);
}

/* Saved "which module are we in" state, for work done on behalf of another module */
typedef struct {
    const OcSourceFile *source;
    OcScope *mod_scope;
    OcScope *scope;
    OcStr prefix;
} OcModuleSwitch;

static OcModuleSwitch enter_module(OcSemaCtx *ctx, const OcSourceFile *source, OcScope *mod_scope,
                                   OcStr prefix, OcScope *scope) {
    OcModuleSwitch saved = { ctx->mod.source, ctx->mod.scope, ctx->scope, ctx->mod.prefix };
    ctx->mod.source = source;
    ctx->mod.scope = mod_scope;
    ctx->mod.prefix = prefix;
    ctx->scope = scope != NULL ? scope : mod_scope;
    return saved;
}

static void leave_module(OcSemaCtx *ctx, OcModuleSwitch saved) {
    ctx->mod.source = saved.source;
    ctx->mod.scope = saved.mod_scope;
    ctx->mod.prefix = saved.prefix;
    ctx->scope = saved.scope;
}

/* --- Interfaces --- */

OcType *oc_sema_new_interface_type(OcSemaCtx *ctx, const OcItem *item, const OcItem *template_item,
                                   OcStr name, OcStr base_name, OcStr mangled_name, OcStr prefix,
                                   bool is_pub, const OcSourceFile *def_source, OcScope *def_scope,
                                   OcScope *type_scope, const OcGenericArgVal *args, size_t arg_count) {
    OcInterfaceInfo *info = (OcInterfaceInfo *)oc_arena_alloc_zero(&ctx->env->res->arena, sizeof(OcInterfaceInfo));
    OC_ASSERT(info != NULL);
    info->name = name;
    info->base_name = base_name;
    info->mangled_name = mangled_name;
    info->module_prefix = prefix;
    info->span = item->as.interface_decl.name.span;
    info->item = item;
    info->template_item = template_item;
    info->def_source = def_source;
    info->def_module_scope = def_scope;
    info->type_scope = type_scope != NULL ? type_scope : def_scope;
    info->generic_args = args;
    info->generic_arg_count = arg_count;
    info->is_pub = is_pub;
    OcType *ty = oc_type_new_interface(&ctx->env->res->types, info);
    info->self_type = ty;
    return ty;
}

OcInterfaceInfo *oc_sema_resolve_iface_ref(OcSemaCtx *ctx, const OcTypeNode *node) {
    bool saved = ctx->allow_iface_type;
    ctx->allow_iface_type = true;
    OcType *t = oc_sema_resolve_type(ctx, node);
    ctx->allow_iface_type = saved;
    if (oc_type_is_error(t)) return NULL;
    if (t->kind != OC_TY_INTERFACE) {
        oc_sema_error(ctx, node->span, "'%s' is not an interface",
                      oc_type_to_cstr(&ctx->env->res->arena, t));
        return NULL;
    }
    return t->as.iface_info;
}

/* Resolves interface method `mi`'s signature with `Self` bound to `self_ty` */
static OcType *resolve_iface_method_sig(OcSemaCtx *ctx, const OcInterfaceInfo *iface, const OcItem *mi,
                                        OcType *self_ty) {
    OcScope *sc = oc_scope_new(&ctx->env->res->arena, iface->type_scope, OC_SCOPE_BLOCK);
    bind_type_name(ctx, sc, "Self", self_ty, iface->span);
    OcModuleSwitch saved = enter_module(ctx, iface->def_source, iface->def_module_scope,
                                        iface->module_prefix, sc);
    bool saved_self = ctx->sig_allows_self;
    ctx->sig_allows_self = true;
    OcType *fty = oc_sema_resolve_fn_signature(ctx, mi, NULL, NULL);
    ctx->sig_allows_self = saved_self;
    leave_module(ctx, saved);
    return fty;
}

static void validate_bounds_of(OcSemaCtx *ctx, const OcGenericParam *params, size_t count) {
    bool any = false;
    for (size_t i = 0; i < count; i++) {
        if (params[i].bound_count > 0) any = true;
    }
    if (!any) return;
    OcScope *saved = ctx->scope;
    ctx->scope = placeholder_scope(ctx, ctx->scope, params, count);
    for (size_t i = 0; i < count; i++) {
        for (size_t b = 0; b < params[i].bound_count; b++) {
            (void)oc_sema_resolve_iface_ref(ctx, params[i].bounds[b]);
        }
    }
    ctx->scope = saved;
}

/* Pass 2: interface declarations are well-formed; bounds of every generic item resolve */
void oc_sema_resolve_interfaces(OcSemaCtx *ctx) {
    for (size_t i = 0; i < ctx->mod.ast->item_count; i++) {
        const OcItem *item = ctx->mod.ast->items[i];
        switch (item->kind) {
            case OC_ITEM_INTERFACE: {
                const OcGenericParam *gp = item->as.interface_decl.generic_params;
                size_t gpc = item->as.interface_decl.generic_param_count;
                validate_bounds_of(ctx, gp, gpc);
                OcScope *sc = placeholder_scope(ctx, ctx->mod.scope, gp, gpc);
                bind_type_name(ctx, sc, "Self", ctx->env->res->types.ty_error, item->span);
                OcScope *saved_scope = ctx->scope;
                ctx->scope = sc;
                for (size_t m = 0; m < item->as.interface_decl.method_count; m++) {
                    const OcItem *mi = item->as.interface_decl.methods[m];
                    OcStr mname = mi->as.fn_decl.name.name;
                    for (size_t prev = 0; prev < m; prev++) {
                        if (oc_str_eq(item->as.interface_decl.methods[prev]->as.fn_decl.name.name, mname)) {
                            oc_sema_error(ctx, mi->as.fn_decl.name.span,
                                          "duplicate method '" OC_STR_FMT "' in interface '" OC_STR_FMT "'",
                                          OC_STR_ARG(mname), OC_STR_ARG(item->as.interface_decl.name.name));
                        }
                    }
                    if (oc_str_eq_cstr(mname, "deinit")) {
                        oc_sema_error(ctx, mi->as.fn_decl.name.span,
                                      "an interface cannot declare 'deinit'; destruction is the type's own 'deinit' method");
                    }
                    if (mi->as.fn_decl.generic_param_count > 0) {
                        oc_sema_error(ctx, mi->as.fn_decl.name.span,
                                      "interface methods cannot be generic");
                        continue;
                    }
                    bool saved_self = ctx->sig_allows_self;
                    ctx->sig_allows_self = true;
                    (void)oc_sema_resolve_fn_signature(ctx, mi, NULL, NULL);
                    ctx->sig_allows_self = saved_self;
                }
                ctx->scope = saved_scope;
                break;
            }
            case OC_ITEM_FN:
                validate_bounds_of(ctx, item->as.fn_decl.generic_params, item->as.fn_decl.generic_param_count);
                break;
            case OC_ITEM_STRUCT:
                validate_bounds_of(ctx, item->as.struct_decl.generic_params,
                                   item->as.struct_decl.generic_param_count);
                for (size_t m = 0; m < item->as.struct_decl.method_count; m++) {
                    const OcItem *mi = item->as.struct_decl.methods[m];
                    if (mi->as.fn_decl.generic_param_count == 0) continue;
                    OcScope *saved_scope = ctx->scope;
                    ctx->scope = placeholder_scope(ctx, ctx->scope, item->as.struct_decl.generic_params,
                                                   item->as.struct_decl.generic_param_count);
                    validate_bounds_of(ctx, mi->as.fn_decl.generic_params, mi->as.fn_decl.generic_param_count);
                    ctx->scope = saved_scope;
                }
                break;
            case OC_ITEM_ENUM:
                validate_bounds_of(ctx, item->as.enum_decl.generic_params, item->as.enum_decl.generic_param_count);
                break;
            case OC_ITEM_IMPL:
                validate_bounds_of(ctx, item->as.impl_decl.generic_params, item->as.impl_decl.generic_param_count);
                break;
            default:
                break;
        }
    }
}

bool oc_sema_iface_dyn_ready(OcSemaCtx *ctx, OcInterfaceInfo *iface, OcSpan use_span) {
    const OcItem *item = iface->item;
    if (!iface->dyn_checked) {
        iface->dyn_checked = true;
        iface->object_safe = true;
        for (size_t m = 0; m < item->as.interface_decl.method_count; m++) {
            const OcItem *mi = item->as.interface_decl.methods[m];
            OcSelfKind sk = fn_item_self_kind(mi);
            bool mentions_self = type_node_mentions_self(mi->as.fn_decl.ret_type);
            for (size_t p = 0; p < mi->as.fn_decl.param_count; p++) {
                if (!mi->as.fn_decl.params[p].is_self &&
                    type_node_mentions_self(mi->as.fn_decl.params[p].type)) {
                    mentions_self = true;
                }
            }
            if (sk == OC_SELF_NONE || sk == OC_SELF_TAKE || mentions_self ||
                mi->as.fn_decl.generic_param_count > 0) {
                iface->object_safe = false;
            }
        }
        if (iface->object_safe) {
            size_t mc = item->as.interface_decl.method_count;
            iface->dyn_methods = mc > 0 ? OC_ARENA_NEW_ARRAY(&ctx->env->res->arena, OcMethodInfo, mc) : NULL;
            iface->dyn_method_count = mc;
            for (size_t m = 0; m < mc; m++) {
                const OcItem *mi = item->as.interface_decl.methods[m];
                iface->dyn_methods[m] = (OcMethodInfo){
                    .name = mi->as.fn_decl.name.name,
                    .module_prefix = iface->module_prefix,
                    .span = mi->span,
                    .item = mi,
                    .fn_type = resolve_iface_method_sig(ctx, iface, mi, ctx->env->res->types.ty_error),
                    .self_kind = fn_item_self_kind(mi),
                    .is_pub = iface->is_pub,
                    .is_generic = false
                };
            }
            iface->dyn_ready = true;
        }
    }
    if (iface->object_safe) return true;

    for (size_t m = 0; m < item->as.interface_decl.method_count; m++) {
        const OcItem *mi = item->as.interface_decl.methods[m];
        OcSelfKind sk = fn_item_self_kind(mi);
        const char *why = NULL;
        if (sk == OC_SELF_NONE) {
            why = "has no receiver";
        } else if (sk == OC_SELF_TAKE) {
            why = "consumes its receiver ('take self')";
        } else {
            bool mentions_self = type_node_mentions_self(mi->as.fn_decl.ret_type);
            for (size_t p = 0; p < mi->as.fn_decl.param_count; p++) {
                if (!mi->as.fn_decl.params[p].is_self &&
                    type_node_mentions_self(mi->as.fn_decl.params[p].type)) {
                    mentions_self = true;
                }
            }
            if (mentions_self) why = "mentions 'Self' outside its receiver";
        }
        if (why != NULL) {
            oc_sema_error(ctx, use_span,
                          "interface '" OC_STR_FMT "' cannot be used with 'dyn': method '" OC_STR_FMT "' %s",
                          OC_STR_ARG(iface->name), OC_STR_ARG(mi->as.fn_decl.name.name), why);
            break;
        }
    }
    return false;
}

/* --- Impl Registration (pass 1) --- */

void oc_sema_collect_impl(OcSemaCtx *ctx, const OcItem *item) {
    OcImplInfo *impl = (OcImplInfo *)oc_arena_alloc_zero(&ctx->env->res->arena, sizeof(OcImplInfo));
    OC_ASSERT(impl != NULL);
    impl->item = item;
    impl->template_item = item;
    impl->def_source = ctx->mod.source;
    impl->def_module_scope = ctx->mod.scope;
    impl->module_prefix = ctx->mod.prefix;
    impl->is_generic = item->as.impl_decl.generic_param_count > 0;
    impl->is_builtin = (ctx->mod.scope == ctx->env->res->root_scope);
    if (impl->is_generic) {
        oc_sema_validate_generic_params(ctx, item, item->as.impl_decl.generic_params,
                                        item->as.impl_decl.generic_param_count);
    }
    push_impl(ctx, impl);
}

/* --- Impl Headers, Coherence & Members (pass 2) --- */

static const char *impl_desc(OcSemaCtx *ctx, const OcImplInfo *impl) {
    OcStrBuf b;
    oc_strbuf_init(&b);
    if (impl->iface != NULL) {
        oc_strbuf_push_str(&b, impl->iface->name);
    } else if (impl->iface_template != NULL) {
        oc_strbuf_push_str(&b, impl->iface_template->as.interface_decl.name.name);
    }
    oc_strbuf_push_cstr(&b, "' for '");
    if (impl->target != NULL) {
        oc_type_format(impl->target, &b);
    } else {
        const OcTypeNode *t = impl->item->as.impl_decl.target;
        if (t != NULL && t->kind == OC_TYPE_INSTANCE && t->as.instance.segment_count > 0) {
            oc_strbuf_push_str(&b, t->as.instance.segments[t->as.instance.segment_count - 1u].name);
            oc_strbuf_push_cstr(&b, "[...]");
        } else {
            oc_strbuf_push_cstr(&b, "...");
        }
    }
    char *copy = oc_arena_strdup_n(&ctx->env->res->arena, oc_strbuf_cstr(&b), b.len);
    oc_strbuf_free(&b);
    return copy != NULL ? copy : "";
}

/* The impl's methods: matched against the interface's in declaration order */
static void populate_impl_members(OcSemaCtx *ctx, OcImplInfo *impl) {
    OcInterfaceInfo *iface = impl->iface;
    const OcItem *iitem = iface->item;
    const OcItem *item = impl->item;
    size_t mc = iitem->as.interface_decl.method_count;
    impl->methods = mc > 0 ? OC_ARENA_NEW_ARRAY(&ctx->env->res->arena, OcMethodInfo, mc) : NULL;
    if (mc > 0) memset(impl->methods, 0, mc * sizeof(OcMethodInfo));
    impl->method_count = mc;

    OcModuleSwitch saved = enter_module(ctx, impl->def_source, impl->def_module_scope,
                                        impl->module_prefix, impl->scope);
    for (size_t k = 0; k < item->as.impl_decl.method_count; k++) {
        const OcItem *mi = item->as.impl_decl.methods[k];
        OcStr mname = mi->as.fn_decl.name.name;
        size_t idx = SIZE_MAX;
        for (size_t j = 0; j < mc; j++) {
            if (oc_str_eq(iitem->as.interface_decl.methods[j]->as.fn_decl.name.name, mname)) {
                idx = j;
                break;
            }
        }
        if (idx == SIZE_MAX) {
            oc_sema_error(ctx, mi->as.fn_decl.name.span,
                          "method '" OC_STR_FMT "' is not a member of interface '" OC_STR_FMT "'",
                          OC_STR_ARG(mname), OC_STR_ARG(iface->name));
            oc_sema_note(ctx, mi->as.fn_decl.name.span,
                         "helper methods belong in the type's own declaration, not in an 'impl' block");
            impl->bad = true;
            continue;
        }
        if (impl->methods[idx].item != NULL) {
            oc_sema_error(ctx, mi->as.fn_decl.name.span,
                          "duplicate method '" OC_STR_FMT "' in impl", OC_STR_ARG(mname));
            impl->bad = true;
            continue;
        }
        if (mi->as.fn_decl.generic_param_count > 0) {
            oc_sema_error(ctx, mi->as.fn_decl.name.span, "impl methods cannot be generic");
            impl->bad = true;
            continue;
        }
        bool saved_self = ctx->sig_allows_self;
        ctx->sig_allows_self = true;
        OcType *fty = oc_sema_resolve_fn_signature(ctx, mi, NULL, NULL);
        ctx->sig_allows_self = saved_self;
        OcSelfKind sk = fn_item_self_kind(mi);

        const OcItem *imi = iitem->as.interface_decl.methods[idx];
        OcType *want = resolve_iface_method_sig(ctx, iface, imi, impl->target);
        OcSelfKind want_sk = fn_item_self_kind(imi);
        if (!oc_type_is_error(fty) && !oc_type_is_error(want) &&
            (sk != want_sk || !oc_type_eq(fty, want))) {
            oc_sema_error(ctx, mi->as.fn_decl.name.span,
                          "method '" OC_STR_FMT "' does not match interface '" OC_STR_FMT "': "
                          "expected '%s', found '%s'",
                          OC_STR_ARG(mname), OC_STR_ARG(iface->name),
                          format_method_sig(ctx, want_sk, want), format_method_sig(ctx, sk, fty));
            impl->bad = true;
        }
        impl->methods[idx] = (OcMethodInfo){
            .name = mname,
            .module_prefix = impl->module_prefix,
            .span = mi->span,
            .item = mi,
            .fn_type = fty,
            .self_kind = sk,
            .is_pub = iface->is_pub,
            .is_generic = false
        };
        OcItemRes *ir = oc_sema_item_res_mut(ctx->env->res, mi);
        ir->type = fty;
        ir->impl_owner = impl;
    }
    for (size_t j = 0; j < mc; j++) {
        if (impl->methods[j].item == NULL) {
            const OcItem *imi = iitem->as.interface_decl.methods[j];
            oc_sema_error(ctx, item->span,
                          "impl of '%s' is missing method '" OC_STR_FMT "'",
                          impl_desc(ctx, impl), OC_STR_ARG(imi->as.fn_decl.name.name));
            impl->bad = true;
        }
    }
    leave_module(ctx, saved);
    impl->members_ready = true;
}

/* Builds the impl's scope: `Self` plus (for generic-impl instances) its parameters */
static void resolve_concrete_header(OcSemaCtx *ctx, OcImplInfo *impl, OcScope *param_scope) {
    const OcItem *item = impl->item;
    impl->scope = oc_scope_new(&ctx->env->res->arena, param_scope != NULL ? param_scope : impl->def_module_scope,
                               OC_SCOPE_BLOCK);
    OcModuleSwitch saved = enter_module(ctx, impl->def_source, impl->def_module_scope,
                                        impl->module_prefix, impl->scope);
    OcType *target = oc_sema_resolve_type(ctx, item->as.impl_decl.target);
    if (!oc_type_is_error(target) && (target->kind == OC_TY_INTERFACE || target->kind == OC_TY_DYN_PTR)) {
        oc_sema_error(ctx, item->as.impl_decl.target->span,
                      "an impl target must be a concrete type, not '%s'",
                      oc_type_to_cstr(&ctx->env->res->arena, target));
        target = ctx->env->res->types.ty_error;
    }
    if (oc_type_is_error(target)) {
        impl->bad = true;
        leave_module(ctx, saved);
        return;
    }
    impl->target = target;
    bind_type_name(ctx, impl->scope, "Self", target, item->as.impl_decl.target->span);
    impl->iface = oc_sema_resolve_iface_ref(ctx, item->as.impl_decl.iface);
    if (impl->iface == NULL) {
        impl->bad = true;
    } else {
        impl->iface_template = impl->iface->template_item;
        impl->symbol_base = make_symbol_base(ctx, impl);
    }
    leave_module(ctx, saved);
}

static bool targets_overlap(OcSemaCtx *ctx, const OcImplInfo *a, const OcImplInfo *b) {
    if (!a->is_generic && !b->is_generic) {
        return a->target != NULL && b->target != NULL && oc_type_eq(a->target, b->target);
    }
    if (a->is_generic && b->is_generic) {
        /* Two generic impls of one interface for the same generic type */
        OcModuleSwitch sa = enter_module(ctx, a->def_source, a->def_module_scope, a->module_prefix, NULL);
        OcSymbol *sym_a = lookup_named_sym(ctx, a->item->as.impl_decl.target);
        leave_module(ctx, sa);
        OcModuleSwitch sb = enter_module(ctx, b->def_source, b->def_module_scope, b->module_prefix, NULL);
        OcSymbol *sym_b = lookup_named_sym(ctx, b->item->as.impl_decl.target);
        leave_module(ctx, sb);
        return sym_a != NULL && sym_a == sym_b;
    }
    const OcImplInfo *gen = a->is_generic ? a : b;
    const OcImplInfo *con = a->is_generic ? b : a;
    if (con->target == NULL) return false;
    size_t pc = gen->item->as.impl_decl.generic_param_count;
    OcGenericArgVal *vals = (OcGenericArgVal *)calloc(pc > 0 ? pc : 1u, sizeof(OcGenericArgVal));
    OC_ASSERT(vals != NULL);
    bool all = oc_sema_unify_type_pattern(ctx, gen->item->as.impl_decl.target, con->target,
                                          gen->item->as.impl_decl.generic_params, pc,
                                          gen->def_module_scope, vals);
    free(vals);
    return all;
}

static void resolve_impl_header(OcSemaCtx *ctx, OcImplInfo *impl) {
    const OcItem *item = impl->item;
    if (item->as.impl_decl.iface == NULL || item->as.impl_decl.target == NULL) {
        impl->bad = true;
        return;
    }
    OcModuleSwitch saved = enter_module(ctx, impl->def_source, impl->def_module_scope,
                                        impl->module_prefix, NULL);
    OcSymbol *iface_sym = lookup_named_sym(ctx, item->as.impl_decl.iface);
    OcSymbol *target_sym = NULL;

    if (impl->is_generic) {
        const OcTypeNode *t = item->as.impl_decl.target;
        bool blanket = false;
        if (t->kind == OC_TYPE_NAMED && t->as.named.segment_count == 1u) {
            for (size_t i = 0; i < item->as.impl_decl.generic_param_count; i++) {
                if (oc_str_eq(item->as.impl_decl.generic_params[i].name.name, t->as.named.segments[0].name)) {
                    blanket = true;
                }
            }
        }
        if (blanket || t->kind != OC_TYPE_INSTANCE) {
            oc_sema_error(ctx, t->span,
                          "a generic impl must target a generic type such as 'Name[T]' (blanket impls are not supported)");
            impl->bad = true;
            leave_module(ctx, saved);
            return;
        }
        if (iface_sym == NULL || iface_sym->item_decl == NULL || iface_sym->item_decl->kind != OC_ITEM_INTERFACE) {
            /* Resolve against placeholders to report the problem */
            OcScope *ph = placeholder_scope(ctx, ctx->mod.scope, item->as.impl_decl.generic_params,
                                            item->as.impl_decl.generic_param_count);
            ctx->scope = ph;
            (void)oc_sema_resolve_iface_ref(ctx, item->as.impl_decl.iface);
            impl->bad = true;
            leave_module(ctx, saved);
            return;
        }
        impl->iface_template = iface_sym->item_decl;
        target_sym = lookup_named_sym(ctx, t);
        if (target_sym == NULL || target_sym->kind != OC_SYM_TYPE || !target_sym->is_generic) {
            OcScope *ph = placeholder_scope(ctx, ctx->mod.scope, item->as.impl_decl.generic_params,
                                            item->as.impl_decl.generic_param_count);
            ctx->scope = ph;
            (void)oc_sema_resolve_type(ctx, t);
            if (target_sym != NULL && target_sym->kind == OC_SYM_TYPE && !target_sym->is_generic) {
                oc_sema_error(ctx, t->span, "type '" OC_STR_FMT "' is not generic",
                              OC_STR_ARG(target_sym->name));
            }
            impl->bad = true;
            leave_module(ctx, saved);
            return;
        }
        leave_module(ctx, saved);
    } else {
        leave_module(ctx, saved);
        resolve_concrete_header(ctx, impl, NULL);
        if (impl->bad) return;
    }

    /* Orphan rule: the impl lives with the interface or with the type */
    OcStr iface_prefix = impl->is_generic ? iface_sym->module_prefix : impl->iface->module_prefix;
    bool nominal = false;
    OcStr type_prefix = impl->is_generic
        ? (nominal = true, target_sym->module_prefix)
        : type_module_prefix(impl->target, &nominal);
    if (!oc_str_eq(iface_prefix, impl->module_prefix) &&
        !(nominal && oc_str_eq(type_prefix, impl->module_prefix))) {
        OcModuleSwitch s2 = enter_module(ctx, impl->def_source, impl->def_module_scope, impl->module_prefix, NULL);
        oc_sema_error(ctx, item->span,
                      "impl of '%s' must be in the module that declares the interface or the type",
                      impl_desc(ctx, impl));
        leave_module(ctx, s2);
        impl->bad = true;
        return;
    }

    /* Coherence: at most one impl of an interface for any type */
    for (size_t i = 0; i < ctx->env->res->impl_count; i++) {
        OcImplInfo *other = ctx->env->res->impls[i];
        if (other == impl) break;
        if (other->bad || other->iface_template != impl->iface_template ||
            other->template_item != other->item) {
            continue;
        }
        if (targets_overlap(ctx, impl, other)) {
            OcModuleSwitch s2 = enter_module(ctx, impl->def_source, impl->def_module_scope, impl->module_prefix, NULL);
            oc_sema_error(ctx, item->span, "conflicting implementations of '%s'", impl_desc(ctx, impl));
            leave_module(ctx, s2);
            OcModuleSwitch s3 = enter_module(ctx, other->def_source, other->def_module_scope, other->module_prefix, NULL);
            oc_sema_note(ctx, other->item->span, "the other implementation is here");
            leave_module(ctx, s3);
            impl->bad = true;
            return;
        }
    }
}

/* `@derive` impls check that every field / payload type supports the operation, so that the
 * error names the field instead of pointing into generated code */
static void check_derive_fields(OcSemaCtx *ctx, OcImplInfo *impl);

void oc_sema_resolve_impl_headers(OcSemaCtx *ctx) {
    size_t n = ctx->env->res->impl_count;
    for (size_t i = 0; i < n; i++) {
        OcImplInfo *impl = ctx->env->res->impls[i];
        if (impl->def_module_scope != ctx->mod.scope || impl->item != impl->template_item ||
            impl->resolved) {
            continue;
        }
        impl->resolved = true;
        resolve_impl_header(ctx, impl);
        if (!impl->bad) {
            index_impl(ctx, impl, i);
        }
    }
}

void oc_sema_resolve_impls(OcSemaCtx *ctx) {
    oc_sema_resolve_impl_headers(ctx);
    size_t n = ctx->env->res->impl_count;
    for (size_t i = 0; i < n; i++) {
        OcImplInfo *impl = ctx->env->res->impls[i];
        if (impl->def_module_scope != ctx->mod.scope || impl->is_generic || impl->bad ||
            impl->members_ready || impl->iface == NULL) {
            continue;
        }
        check_derive_fields(ctx, impl);
        if (!impl->bad) populate_impl_members(ctx, impl);
    }
}

static void check_impl_method_body(OcSemaCtx *ctx, OcImplInfo *impl, const OcMethodInfo *m) {
    if (m->item == NULL || m->fn_type == NULL || m->fn_type->kind != OC_TY_FN) return;
    OcModuleSwitch saved = enter_module(ctx, impl->def_source, impl->def_module_scope,
                                        impl->module_prefix, impl->scope);
    (void)oc_sema_ensure_fn_body_checked_in_scope(ctx, m->item, m->fn_type, target_struct(impl), impl->scope);
    leave_module(ctx, saved);
}

void oc_sema_check_impl_bodies(OcSemaCtx *ctx) {
    for (size_t i = 0; i < ctx->env->res->impl_count; i++) {
        OcImplInfo *impl = ctx->env->res->impls[i];
        if (impl->def_module_scope != ctx->mod.scope || impl->is_generic || impl->bad ||
            impl->is_builtin || !impl->members_ready || impl->item != impl->template_item) {
            continue;
        }
        for (size_t m = 0; m < impl->method_count; m++) {
            check_impl_method_body(ctx, impl, &impl->methods[m]);
        }
    }
}

/* --- Impl Lookup & Generic-Impl Instantiation --- */

/* Bounds of an impl's parameters, checked without reporting: an unmet bound means
 * "this impl does not apply" (`impl[T: Eq] Eq for Pair[T]`) */
static bool bounds_hold(OcSemaCtx *ctx, const OcGenericParam *params, size_t count,
                        const OcGenericArgVal *vals, OcScope *inst_scope, const OcSourceFile *def_source);

static OcImplInfo *instantiate_generic_impl(OcSemaCtx *ctx, OcImplInfo *tmpl, OcType *ty) {
    const OcItem *titem = tmpl->item;
    const OcGenericParam *params = titem->as.impl_decl.generic_params;
    size_t pc = titem->as.impl_decl.generic_param_count;
    OcGenericArgVal *vals = (OcGenericArgVal *)calloc(pc > 0 ? pc : 1u, sizeof(OcGenericArgVal));
    OC_ASSERT(vals != NULL);
    if (!oc_sema_unify_type_pattern(ctx, titem->as.impl_decl.target, ty, params, pc,
                                    tmpl->def_module_scope, vals)) {
        free(vals);
        return NULL;
    }
    OcGenericInstEntry *cached = oc_generic_cache_find(&ctx->env->generic_cache, titem, NULL, vals, pc);
    if (cached != NULL) {
        free(vals);
        return cached->impl;
    }
    OcGenericInstEntry *entry = oc_generic_cache_insert(&ctx->env->generic_cache, &ctx->env->res->arena, titem, NULL, vals, pc);
    free(vals);
    const OcGenericArgVal *args = entry->args;

    OcScope *inst_scope = oc_sema_build_inst_scope(ctx, tmpl->def_module_scope, params, args, pc);
    if (!bounds_hold(ctx, params, pc, args, inst_scope, tmpl->def_source)) {
        entry->impl = NULL;
        return NULL;
    }

    OcItem *cloned = oc_ast_clone_item(&ctx->env->res->arena, titem);
    cloned->as.impl_decl.generic_params = NULL;
    cloned->as.impl_decl.generic_param_count = 0;
    OcImplInfo *impl = (OcImplInfo *)oc_arena_alloc_zero(&ctx->env->res->arena, sizeof(OcImplInfo));
    OC_ASSERT(impl != NULL);
    impl->item = cloned;
    impl->template_item = titem;
    impl->def_source = tmpl->def_source;
    impl->def_module_scope = tmpl->def_module_scope;
    impl->module_prefix = tmpl->module_prefix;
    impl->is_builtin = tmpl->is_builtin;
    impl->resolved = true;
    entry->impl = impl;

    resolve_concrete_header(ctx, impl, inst_scope);
    if (impl->bad || !oc_type_eq(impl->target, ty)) {
        entry->impl = NULL;
        return NULL;
    }
    size_t idx = push_impl(ctx, impl);
    index_impl(ctx, impl, idx);
    populate_impl_members(ctx, impl);
    if (impl->bad) return impl;

    if (!impl->is_builtin) {
        const char *desc = impl_desc(ctx, impl);
        if (oc_sema_inst_stack_push(ctx, tmpl->item->span, desc)) {
            for (size_t m = 0; m < impl->method_count; m++) {
                check_impl_method_body(ctx, impl, &impl->methods[m]);
            }
            oc_sema_inst_stack_pop(ctx);
        }
    }
    return impl;
}

OcImplInfo *oc_sema_find_impl_of(OcSemaCtx *ctx, OcType *ty, const OcItem *iface_template) {
    if (oc_type_is_error(ty) || iface_template == NULL) return NULL;
    OcSemaEnv *env = ctx->env;
    if (env->concrete_impl_index.cap > 0u) {
        uint64_t h = hash_concrete_impl(ty, iface_template);
        size_t mask = env->concrete_impl_index.cap - 1u;
        for (size_t pos = (size_t)(h & (uint64_t)mask); ; pos = (pos + 1u) & mask) {
            OcHashIndexSlot sl = env->concrete_impl_index.slots[pos];
            if (sl.index_plus_1 == 0u) break;
            if (sl.hash != h) continue;
            OcImplInfo *impl = env->res->impls[sl.index_plus_1 - 1u];
            if (!impl->bad && !impl->is_generic && impl->iface_template == iface_template &&
                impl->target != NULL && oc_type_eq(impl->target, ty)) {
                return impl;
            }
        }
    }
    const OcImplList *glist = (const OcImplList *)oc_ptrmap_get(&env->generic_impls_by_iface, iface_template);
    for (const OcImplListNode *gn = glist != NULL ? glist->head : NULL; gn != NULL; gn = gn->next) {
        OcImplInfo *impl = gn->impl;
        if (impl->bad || !impl->is_generic) continue;
        OcImplInfo *inst = instantiate_generic_impl(ctx, impl, ty);
        if (inst != NULL) return inst->bad ? NULL : inst;
    }
    return NULL;
}

OcImplInfo *oc_sema_find_impl(OcSemaCtx *ctx, OcType *ty, const OcInterfaceInfo *iface) {
    if (iface == NULL) return NULL;
    OcImplInfo *impl = oc_sema_find_impl_of(ctx, ty, iface->template_item);
    if (impl != NULL && impl->iface == iface) return impl;
    return NULL;
}

static const OcMethodInfo *impl_method_named(const OcImplInfo *impl, OcStr name) {
    for (size_t m = 0; m < impl->method_count; m++) {
        if (impl->methods[m].item != NULL && oc_str_eq(impl->methods[m].name, name)) {
            return &impl->methods[m];
        }
    }
    return NULL;
}

static bool template_has_method(const OcImplInfo *impl, OcStr name) {
    for (size_t m = 0; m < impl->item->as.impl_decl.method_count; m++) {
        if (oc_str_eq(impl->item->as.impl_decl.methods[m]->as.fn_decl.name.name, name)) return true;
    }
    return false;
}

bool oc_sema_find_impl_method(OcSemaCtx *ctx, OcType *ty, OcStr name, OcSpan span,
                              OcImplInfo **out_impl, const OcMethodInfo **out_method) {
    *out_impl = NULL;
    *out_method = NULL;
    if (oc_type_is_error(ty)) return false;

    OcImplInfo *found = NULL;
    const OcMethodInfo *found_m = NULL;
    OcImplInfo *second = NULL;
    OcSemaEnv *env = ctx->env;
    const OcImplList *clist = (const OcImplList *)oc_ptrmap_get(&env->impls_by_target, ty);
    for (const OcImplListNode *cn = clist != NULL ? clist->head : NULL; cn != NULL; cn = cn->next) {
        OcImplInfo *impl = cn->impl;
        if (impl->bad || impl->is_generic || !impl->members_ready || impl->target == NULL ||
            !oc_type_eq(impl->target, ty)) {
            continue;
        }
        const OcMethodInfo *m = impl_method_named(impl, name);
        if (m == NULL || !oc_sema_impl_visible(ctx, impl)) continue;
        if (found == NULL) {
            found = impl;
            found_m = m;
        } else if (found != impl && second == NULL) {
            second = impl;
        }
    }
    size_t gn = env->generic_impl_count;
    for (size_t i = 0; i < gn; i++) {
        OcImplInfo *impl = env->generic_impls[i];
        if (impl->bad || !impl->is_generic || !template_has_method(impl, name)) continue;
        OcImplInfo *inst = instantiate_generic_impl(ctx, impl, ty);
        if (inst == NULL || inst->bad || !oc_sema_impl_visible(ctx, inst)) continue;
        const OcMethodInfo *m = impl_method_named(inst, name);
        if (m == NULL) continue;
        if (found == NULL) {
            found = inst;
            found_m = m;
        } else if (found != inst && second == NULL) {
            second = inst;
        }
    }
    if (found == NULL) return false;
    if (second != NULL) {
        oc_sema_error(ctx, span,
                      "method '" OC_STR_FMT "' of type '%s' is ambiguous: both '" OC_STR_FMT "' and '"
                      OC_STR_FMT "' provide it",
                      OC_STR_ARG(name), oc_type_to_cstr(&ctx->env->res->arena, ty),
                      OC_STR_ARG(found->iface->name), OC_STR_ARG(second->iface->name));
    }
    *out_impl = found;
    *out_method = found_m;
    return true;
}

/* --- Uses: Body Checks, Lowering Queue & Vtables --- */

void oc_sema_use_impl_method(OcSemaCtx *ctx, OcImplInfo *impl, const OcMethodInfo *m, OcSpan use_span) {
    OC_UNUSED(use_span);
    if (impl == NULL || m == NULL || impl->bad || m->item == NULL) return;
    check_impl_method_body(ctx, impl, m);

    OcSemaResult *res = ctx->env->res;
    for (size_t i = 0; i < res->inst_fn_count; i++) {
        if (res->inst_fns[i].item == m->item) return;
    }
    if (res->inst_fn_count >= res->inst_fn_cap) {
        size_t nc = res->inst_fn_cap == 0 ? 32u : res->inst_fn_cap * 2u;
        OcInstFnEntry *next = (OcInstFnEntry *)realloc(res->inst_fns, nc * sizeof(OcInstFnEntry));
        OC_ASSERT(next != NULL);
        res->inst_fns = next;
        res->inst_fn_cap = nc;
    }
    res->inst_fns[res->inst_fn_count++] = (OcInstFnEntry){
        .item = m->item,
        .owner_struct = NULL,
        .source = impl->def_source,
        .mod_scope = impl->def_module_scope,
        .mod_prefix = impl->module_prefix,
        .symbol_name = method_symbol(ctx, impl, m),
        .self_type = impl->target
    };
}

void oc_sema_fill_method_call(OcSemaCtx *ctx, OcMethodCall *mc, OcImplInfo *impl, const OcMethodInfo *m) {
    memset(mc, 0, sizeof(*mc));
    mc->kind = OC_MCALL_STATIC;
    mc->symbol = method_symbol(ctx, impl, m);
    mc->self_kind = m->self_kind;
    mc->fn_type = m->fn_type;
    mc->self_type = impl->target;
}

const OcVtableInfo *oc_sema_impl_vtable(OcSemaCtx *ctx, OcImplInfo *impl, OcSpan use_span) {
    if (impl->vtable != NULL) return impl->vtable;
    OcVtableInfo *vt = (OcVtableInfo *)oc_arena_alloc_zero(&ctx->env->res->arena, sizeof(OcVtableInfo));
    OC_ASSERT(vt != NULL);
    OcStrBuf b;
    oc_strbuf_init(&b);
    oc_strbuf_push_cstr(&b, "__oc_vt.");
    oc_strbuf_push_str(&b, impl->symbol_base);
    vt->label = arena_str_from_buf(ctx, &b);
    oc_strbuf_free(&b);
    vt->entry_count = impl->method_count;
    vt->entries = impl->method_count > 0
        ? OC_ARENA_NEW_ARRAY(&ctx->env->res->arena, OcStr, impl->method_count) : NULL;
    for (size_t m = 0; m < impl->method_count; m++) {
        vt->entries[m] = method_symbol(ctx, impl, &impl->methods[m]);
        oc_sema_use_impl_method(ctx, impl, &impl->methods[m], use_span);
    }
    impl->vtable = vt;

    OcSemaResult *res = ctx->env->res;
    if (res->vtable_count >= res->vtable_cap) {
        size_t nc = res->vtable_cap == 0 ? 16u : res->vtable_cap * 2u;
        OcVtableInfo **next = (OcVtableInfo **)realloc(res->vtables, nc * sizeof(OcVtableInfo *));
        OC_ASSERT(next != NULL);
        res->vtables = next;
        res->vtable_cap = nc;
    }
    res->vtables[res->vtable_count++] = vt;
    return vt;
}

bool oc_sema_check_dyn_coerce(OcSemaCtx *ctx, const OcExpr *expr, OcExprInfo *info,
                              OcType *expected, const char *context) {
    OcSpan span = expr != NULL ? expr->span : oc_span_make(0, 0);
    OcType *dst = expected->kind == OC_TY_OPTIONAL ? expected->as.optional.inner : expected;
    OcType *src = info->type;
    OcInterfaceInfo *iface = dst->as.ptr.elem->as.iface_info;
    if (dst->as.ptr.is_mut && !src->as.ptr.is_mut) {
        oc_sema_error(ctx, span,
                      "mismatched mutability in %s: cannot use immutable '%s' as '%s'",
                      context, oc_type_to_cstr(&ctx->env->res->arena, src),
                      oc_type_to_cstr(&ctx->env->res->arena, dst));
        return false;
    }
    if (!oc_sema_iface_dyn_ready(ctx, iface, span)) return false;
    OcType *elem = src->as.ptr.elem;
    OcImplInfo *impl = oc_sema_find_impl(ctx, elem, iface);
    if (impl == NULL || impl->bad) {
        oc_sema_error(ctx, span,
                      "mismatched types in %s: type '%s' does not implement interface '" OC_STR_FMT "'",
                      context, oc_type_to_cstr(&ctx->env->res->arena, elem), OC_STR_ARG(iface->name));
        return false;
    }
    const OcVtableInfo *vt = oc_sema_impl_vtable(ctx, impl, span);
    if (expr != NULL) {
        oc_sema_expr_res_mut(ctx->env->res, expr)->dyn_vtable = vt;
    }
    return true;
}

/* --- Bounds --- */

static bool check_bounds_impl(OcSemaCtx *ctx, const OcGenericParam *params, size_t count,
                              const OcGenericArgVal *vals, OcScope *inst_scope,
                              const OcSourceFile *def_source, OcSpan use_span, bool report) {
    bool ok = true;
    for (size_t i = 0; i < count; i++) {
        if (params[i].kind != OC_GPARAM_TYPE || params[i].bound_count == 0 || vals[i].is_const) continue;
        OcType *arg = vals[i].type;
        if (oc_type_is_error(arg)) continue;
        for (size_t b = 0; b < params[i].bound_count; b++) {
            const OcSourceFile *saved_source = ctx->mod.source;
            OcScope *saved_scope = ctx->scope;
            ctx->mod.source = def_source;
            ctx->scope = inst_scope;
            OcInterfaceInfo *iface = oc_sema_resolve_iface_ref(ctx, params[i].bounds[b]);
            ctx->mod.source = saved_source;
            ctx->scope = saved_scope;
            if (iface == NULL) continue;
            if (oc_sema_find_impl(ctx, arg, iface) != NULL) continue;
            ok = false;
            if (!report) return false;
            oc_sema_error(ctx, use_span, "type '%s' does not implement interface '" OC_STR_FMT "'",
                          oc_type_to_cstr(&ctx->env->res->arena, arg), OC_STR_ARG(iface->name));
            ctx->mod.source = def_source;
            oc_sema_note(ctx, params[i].bounds[b]->span,
                         "required by the bound '" OC_STR_FMT ": " OC_STR_FMT "'",
                         OC_STR_ARG(params[i].name.name), OC_STR_ARG(iface->name));
            ctx->mod.source = saved_source;
        }
    }
    return ok;
}

bool oc_sema_check_bounds(OcSemaCtx *ctx, const OcGenericParam *params, size_t count,
                          const OcGenericArgVal *vals, OcScope *inst_scope,
                          const OcSourceFile *def_source, OcSpan use_span) {
    return check_bounds_impl(ctx, params, count, vals, inst_scope, def_source, use_span, true);
}

static bool bounds_hold(OcSemaCtx *ctx, const OcGenericParam *params, size_t count,
                        const OcGenericArgVal *vals, OcScope *inst_scope, const OcSourceFile *def_source) {
    return check_bounds_impl(ctx, params, count, vals, inst_scope, def_source, oc_span_make(0, 0), false);
}

/* --- Built-in Prelude --- */

static const char *const k_int_types[] = {
    "i8", "i16", "i32", "i64", "isize", "u8", "u16", "u32", "u64", "usize"
};

void oc_sema_prelude_text(OcStrBuf *out) {
    oc_strbuf_push_cstr(out,
        "pub enum Ordering { Less, Equal, Greater }\n"
        "pub interface Eq {\n    fn eq(self, other: *Self) -> bool\n}\n"
        "pub interface Ord {\n    fn cmp(self, other: *Self) -> Ordering\n}\n"
        "pub interface Hash {\n    fn hash(self) -> u64\n}\n"
        "pub interface Iterator[T] {\n    fn next(mut self) -> ?T\n}\n");
    static const char *const eq_only[] = { "f32", "f64" };
    for (size_t i = 0; i < OC_ARRAY_LEN(k_int_types); i++) {
        const char *t = k_int_types[i];
        oc_strbuf_push_fmt(out,
            "impl Eq for %s {\n    fn eq(self, other: *Self) -> bool { return self == other.* }\n}\n"
            "impl Ord for %s {\n    fn cmp(self, other: *Self) -> Ordering {\n"
            "        if self < other.* { return Ordering.Less }\n"
            "        if self > other.* { return Ordering.Greater }\n"
            "        return Ordering.Equal\n    }\n}\n"
            "impl Hash for %s {\n    fn hash(self) -> u64 {\n"
            "        var h: u64 = (self as u64) *%% 0x9E3779B97F4A7C15\n"
            "        h = h ^ (h >> 32)\n"
            "        return h\n    }\n}\n",
            t, t, t);
    }
    for (size_t i = 0; i < OC_ARRAY_LEN(eq_only); i++) {
        oc_strbuf_push_fmt(out,
            "impl Eq for %s {\n    fn eq(self, other: *Self) -> bool { return self == other.* }\n}\n",
            eq_only[i]);
    }
    oc_strbuf_push_cstr(out,
        "impl Eq for bool {\n    fn eq(self, other: *Self) -> bool { return self == other.* }\n}\n"
        "impl Ord for bool {\n    fn cmp(self, other: *Self) -> Ordering {\n"
        "        if self == other.* { return Ordering.Equal }\n"
        "        if self { return Ordering.Greater }\n"
        "        return Ordering.Less\n    }\n}\n"
        "impl Hash for bool {\n    fn hash(self) -> u64 {\n"
        "        if self { return 0x9E3779B97F4A7C15 }\n"
        "        return 0\n    }\n}\n"
        "impl Eq for str {\n    fn eq(self, other: *Self) -> bool { return self == other.* }\n}\n"
        "impl Ord for str {\n    fn cmp(self, other: *Self) -> Ordering {\n"
        "        if self < other.* { return Ordering.Less }\n"
        "        if self > other.* { return Ordering.Greater }\n"
        "        return Ordering.Equal\n    }\n}\n"
        "impl Hash for str {\n    fn hash(self) -> u64 {\n"
        "        var h: u64 = 0xCBF29CE484222325\n"
        "        for b in self {\n"
        "            h = (h ^ (b as u64)) *% 0x100000001B3\n"
        "        }\n"
        "        return h\n    }\n}\n");
}

/* --- @derive(Eq, Ord, Hash) --- */

static OcGenModule *compile_generated(OcSemaCtx *ctx, const char *virtual_path, const OcStrBuf *text) {
    OcGenModule *gm = (OcGenModule *)calloc(1u, sizeof(OcGenModule));
    OC_ASSERT(gm != NULL);
    OcStr content = oc_str_from_parts(oc_strbuf_cstr(text), text->len);
    if (oc_source_from_memory(virtual_path, content, &gm->source) != OC_FILE_OK) {
        free(gm);
        return NULL;
    }
    oc_token_list_init(&gm->tokens);
    OcLexer lx;
    oc_lexer_init(&lx, &gm->source, ctx->env->diag);
    (void)oc_lexer_tokenize_all(&lx, &gm->tokens);
    (void)oc_parse_module(&gm->source, &gm->tokens, ctx->env->diag, &gm->module);

    OcSemaResult *res = ctx->env->res;
    if (res->gen_module_count >= res->gen_module_cap) {
        size_t nc = res->gen_module_cap == 0 ? 8u : res->gen_module_cap * 2u;
        OcGenModule **next = (OcGenModule **)realloc(res->gen_modules, nc * sizeof(OcGenModule *));
        OC_ASSERT(next != NULL);
        res->gen_modules = next;
        res->gen_module_cap = nc;
    }
    res->gen_modules[res->gen_module_count++] = gm;
    return gm;
}

OcGenModule *oc_sema_compile_generated(OcSemaCtx *ctx, const char *virtual_path, const OcStrBuf *text) {
    return compile_generated(ctx, virtual_path, text);
}

typedef enum { DERIVE_EQ = 0, DERIVE_ORD, DERIVE_HASH } OcDeriveKind;

static const char *const k_derive_names[] = { "Eq", "Ord", "Hash" };

/* `impl[T: Eq, N: usize] Eq for Name[T, N]` header (generic params copied by name) */
static void derive_header(OcStrBuf *b, OcDeriveKind kind, OcStr name,
                          const OcGenericParam *gp, size_t gpc, const OcSourceFile *src) {
    oc_strbuf_push_cstr(b, "impl");
    if (gpc > 0) {
        oc_strbuf_push_char(b, '[');
        for (size_t i = 0; i < gpc; i++) {
            if (i > 0) oc_strbuf_push_cstr(b, ", ");
            oc_strbuf_push_str(b, gp[i].name.name);
            if (gp[i].kind == OC_GPARAM_CONST) {
                oc_strbuf_push_cstr(b, ": ");
                const OcTypeNode *vt = gp[i].value_type;
                if (vt != NULL && src != NULL && vt->span.end <= src->len) {
                    oc_strbuf_push_str(b, oc_str_from_parts(src->content + vt->span.start,
                                                            vt->span.end - vt->span.start));
                } else {
                    oc_strbuf_push_cstr(b, "usize");
                }
            } else {
                oc_strbuf_push_cstr(b, ": ");
                oc_strbuf_push_cstr(b, k_derive_names[kind]);
            }
        }
        oc_strbuf_push_char(b, ']');
    }
    oc_strbuf_push_fmt(b, " %s for ", k_derive_names[kind]);
    oc_strbuf_push_str(b, name);
    if (gpc > 0) {
        oc_strbuf_push_char(b, '[');
        for (size_t i = 0; i < gpc; i++) {
            if (i > 0) oc_strbuf_push_cstr(b, ", ");
            oc_strbuf_push_str(b, gp[i].name.name);
        }
        oc_strbuf_push_char(b, ']');
    }
    oc_strbuf_push_cstr(b, " {\n");
}

static void derive_struct(OcStrBuf *b, OcDeriveKind kind, const OcItem *item) {
    size_t fc = item->as.struct_decl.field_count;
    const OcStructField *f = item->as.struct_decl.fields;
    switch (kind) {
        case DERIVE_EQ:
            oc_strbuf_push_cstr(b, "    fn eq(self, other: *Self) -> bool {\n        return ");
            if (fc == 0) oc_strbuf_push_cstr(b, "true");
            for (size_t i = 0; i < fc; i++) {
                if (i > 0) oc_strbuf_push_cstr(b, " and ");
                oc_strbuf_push_fmt(b, "self." OC_STR_FMT ".eq(&other." OC_STR_FMT ")",
                                   OC_STR_ARG(f[i].name.name), OC_STR_ARG(f[i].name.name));
            }
            oc_strbuf_push_cstr(b, "\n    }\n");
            break;
        case DERIVE_ORD:
            oc_strbuf_push_cstr(b, "    fn cmp(self, other: *Self) -> Ordering {\n");
            for (size_t i = 0; i + 1u < fc; i++) {
                oc_strbuf_push_fmt(b, "        let c%zu = self." OC_STR_FMT ".cmp(&other." OC_STR_FMT ")\n"
                                      "        if c%zu != Ordering.Equal { return c%zu }\n",
                                   i, OC_STR_ARG(f[i].name.name), OC_STR_ARG(f[i].name.name), i, i);
            }
            if (fc == 0) {
                oc_strbuf_push_cstr(b, "        return Ordering.Equal\n");
            } else {
                oc_strbuf_push_fmt(b, "        return self." OC_STR_FMT ".cmp(&other." OC_STR_FMT ")\n",
                                   OC_STR_ARG(f[fc - 1u].name.name), OC_STR_ARG(f[fc - 1u].name.name));
            }
            oc_strbuf_push_cstr(b, "    }\n");
            break;
        case DERIVE_HASH:
            oc_strbuf_push_cstr(b, "    fn hash(self) -> u64 {\n");
            if (fc == 0) {
                oc_strbuf_push_cstr(b, "        return 0xCBF29CE484222325\n");
            } else {
                oc_strbuf_push_cstr(b, "        var h: u64 = 0xCBF29CE484222325\n");
                for (size_t i = 0; i < fc; i++) {
                    oc_strbuf_push_fmt(b, "        h = (h ^ self." OC_STR_FMT ".hash()) *%% 0x100000001B3\n",
                                       OC_STR_ARG(f[i].name.name));
                }
                oc_strbuf_push_cstr(b, "        return h\n");
            }
            oc_strbuf_push_cstr(b, "    }\n");
            break;
    }
}

static void push_variant_pattern(OcStrBuf *b, OcStr ename, const OcEnumVariant *v, char bind) {
    oc_strbuf_push_str(b, ename);
    oc_strbuf_push_char(b, '.');
    oc_strbuf_push_str(b, v->name.name);
    if (v->payload_count > 0) {
        oc_strbuf_push_char(b, '(');
        for (size_t j = 0; j < v->payload_count; j++) {
            if (j > 0) oc_strbuf_push_cstr(b, ", ");
            if (bind == 0) {
                oc_strbuf_push_char(b, '_');
            } else {
                oc_strbuf_push_fmt(b, "%c%zu", bind, j);
            }
        }
        oc_strbuf_push_char(b, ')');
    }
}

static void derive_enum(OcStrBuf *b, OcDeriveKind kind, const OcItem *item) {
    OcStr ename = item->as.enum_decl.name.name;
    size_t vc = item->as.enum_decl.variant_count;
    const OcEnumVariant *v = item->as.enum_decl.variants;
    bool any_payload = false;
    for (size_t i = 0; i < vc; i++) {
        if (v[i].payload_count > 0) any_payload = true;
    }
    switch (kind) {
        case DERIVE_EQ:
            oc_strbuf_push_cstr(b, "    fn eq(self, other: *Self) -> bool {\n");
            if (vc == 0) {
                oc_strbuf_push_cstr(b, "        return true\n    }\n");
                break;
            }
            oc_strbuf_push_cstr(b, "        var r = false\n        match self {\n");
            for (size_t i = 0; i < vc; i++) {
                oc_strbuf_push_cstr(b, "            ");
                push_variant_pattern(b, ename, &v[i], 'a');
                oc_strbuf_push_cstr(b, " => {\n                match other.* {\n                    ");
                push_variant_pattern(b, ename, &v[i], 'b');
                oc_strbuf_push_cstr(b, " => { r = ");
                if (v[i].payload_count == 0) oc_strbuf_push_cstr(b, "true");
                for (size_t j = 0; j < v[i].payload_count; j++) {
                    if (j > 0) oc_strbuf_push_cstr(b, " and ");
                    oc_strbuf_push_fmt(b, "a%zu.eq(&b%zu)", j, j);
                }
                oc_strbuf_push_cstr(b, " }\n");
                if (vc > 1u) oc_strbuf_push_cstr(b, "                    _ => {}\n");
                oc_strbuf_push_cstr(b, "                }\n            }\n");
            }
            oc_strbuf_push_cstr(b, "        }\n        return r\n    }\n");
            break;
        case DERIVE_ORD:
            oc_strbuf_push_cstr(b, "    fn cmp(self, other: *Self) -> Ordering {\n");
            if (vc == 0) {
                oc_strbuf_push_cstr(b, "        return Ordering.Equal\n    }\n");
                break;
            }
            oc_strbuf_push_cstr(b, "        var ta: u32 = 0\n        var tb: u32 = 0\n");
            for (int side = 0; side < 2; side++) {
                oc_strbuf_push_cstr(b, side == 0 ? "        match self {\n" : "        match other.* {\n");
                for (size_t i = 0; i < vc; i++) {
                    oc_strbuf_push_cstr(b, "            ");
                    push_variant_pattern(b, ename, &v[i], 0);
                    oc_strbuf_push_fmt(b, " => { %s = %zu }\n", side == 0 ? "ta" : "tb", i);
                }
                oc_strbuf_push_cstr(b, "        }\n");
            }
            oc_strbuf_push_cstr(b, "        if ta < tb { return Ordering.Less }\n"
                                   "        if ta > tb { return Ordering.Greater }\n");
            if (!any_payload) {
                oc_strbuf_push_cstr(b, "        return Ordering.Equal\n    }\n");
                break;
            }
            oc_strbuf_push_cstr(b, "        var r = Ordering.Equal\n        match self {\n");
            for (size_t i = 0; i < vc; i++) {
                if (v[i].payload_count == 0) continue;
                oc_strbuf_push_cstr(b, "            ");
                push_variant_pattern(b, ename, &v[i], 'a');
                oc_strbuf_push_cstr(b, " => {\n                match other.* {\n                    ");
                push_variant_pattern(b, ename, &v[i], 'b');
                oc_strbuf_push_cstr(b, " => {\n");
                for (size_t j = 0; j < v[i].payload_count; j++) {
                    if (j == 0) {
                        oc_strbuf_push_cstr(b, "                        r = a0.cmp(&b0)\n");
                    } else {
                        oc_strbuf_push_fmt(b, "                        if r == Ordering.Equal { r = a%zu.cmp(&b%zu) }\n",
                                           j, j);
                    }
                }
                oc_strbuf_push_cstr(b, "                    }\n");
                if (vc > 1u) oc_strbuf_push_cstr(b, "                    _ => {}\n");
                oc_strbuf_push_cstr(b, "                }\n            }\n");
            }
            {
                bool all_payload = true;
                for (size_t i = 0; i < vc; i++) {
                    if (v[i].payload_count == 0) all_payload = false;
                }
                if (!all_payload) oc_strbuf_push_cstr(b, "            _ => {}\n");
            }
            oc_strbuf_push_cstr(b, "        }\n        return r\n    }\n");
            break;
        case DERIVE_HASH:
            oc_strbuf_push_cstr(b, "    fn hash(self) -> u64 {\n");
            if (vc == 0) {
                oc_strbuf_push_cstr(b, "        return 0\n    }\n");
                break;
            }
            oc_strbuf_push_cstr(b, "        var h: u64 = 0\n        match self {\n");
            for (size_t i = 0; i < vc; i++) {
                oc_strbuf_push_cstr(b, "            ");
                push_variant_pattern(b, ename, &v[i], 'a');
                oc_strbuf_push_fmt(b, " => {\n                h = (0xCBF29CE484222325 ^ %zu) *%% 0x100000001B3\n", i);
                for (size_t j = 0; j < v[i].payload_count; j++) {
                    oc_strbuf_push_fmt(b, "                h = (h ^ a%zu.hash()) *%% 0x100000001B3\n", j);
                }
                oc_strbuf_push_cstr(b, "            }\n");
            }
            oc_strbuf_push_cstr(b, "        }\n        return h\n    }\n");
            break;
    }
}

/* Per derived impl: the declaration it was derived from (for field checks) */
typedef struct {
    const OcItem *decl;
    const OcSourceFile *decl_source;
    OcDeriveKind kind;
    OcSpan attr_span;
} OcDeriveOrigin;

void oc_sema_collect_derives(OcSemaCtx *ctx, const OcItem *item) {
    for (size_t a = 0; a < item->attr_count; a++) {
        const OcAttr *attr = &item->attrs[a];
        if (!oc_str_eq_cstr(attr->name.name, "derive")) continue;
        if (item->kind != OC_ITEM_STRUCT && item->kind != OC_ITEM_ENUM) {
            oc_sema_error(ctx, attr->span, "'@derive' applies to structs and enums");
            continue;
        }
        if (item->kind == OC_ITEM_STRUCT && item->as.struct_decl.is_extern) {
            oc_sema_error(ctx, attr->span, "'@derive' does not apply to 'extern struct' declarations");
            continue;
        }
        if (attr->arg_count == 0) {
            oc_sema_error(ctx, attr->span, "'@derive' expects interface names, e.g. '@derive(Eq, Hash)'");
            continue;
        }
        for (size_t i = 0; i < attr->arg_count; i++) {
            const OcExpr *arg = attr->args[i];
            OcDeriveKind kind = DERIVE_EQ;
            bool known = false;
            if (arg != NULL && arg->kind == OC_EXPR_IDENT) {
                for (size_t k = 0; k < OC_ARRAY_LEN(k_derive_names); k++) {
                    if (oc_str_eq_cstr(arg->as.ident.name, k_derive_names[k])) {
                        kind = (OcDeriveKind)k;
                        known = true;
                    }
                }
            }
            if (!known) {
                oc_sema_error(ctx, arg != NULL ? arg->span : attr->span,
                              "'@derive' supports 'Eq', 'Ord' and 'Hash'");
                continue;
            }
            for (size_t j = 0; j < i; j++) {
                const OcExpr *prev = attr->args[j];
                if (prev != NULL && prev->kind == OC_EXPR_IDENT && oc_str_eq(prev->as.ident.name, arg->as.ident.name)) {
                    oc_sema_error(ctx, arg->span, "interface '" OC_STR_FMT "' is derived twice",
                                  OC_STR_ARG(arg->as.ident.name));
                    known = false;
                }
            }
            if (!known) continue;

            OcStrBuf text;
            oc_strbuf_init(&text);
            OcStr name;
            if (item->kind == OC_ITEM_STRUCT) {
                name = item->as.struct_decl.name.name;
                derive_header(&text, kind, name, item->as.struct_decl.generic_params,
                              item->as.struct_decl.generic_param_count, ctx->mod.source);
                derive_struct(&text, kind, item);
            } else {
                name = item->as.enum_decl.name.name;
                derive_header(&text, kind, name, item->as.enum_decl.generic_params,
                              item->as.enum_decl.generic_param_count, ctx->mod.source);
                derive_enum(&text, kind, item);
            }
            oc_strbuf_push_cstr(&text, "}\n");

            OcStrBuf path;
            oc_strbuf_init(&path);
            oc_strbuf_push_fmt(&path, "<derive %s for " OC_STR_FMT ">", k_derive_names[kind], OC_STR_ARG(name));
            OcGenModule *gm = compile_generated(ctx, oc_strbuf_cstr(&path), &text);
            oc_strbuf_free(&path);
            oc_strbuf_free(&text);
            if (gm == NULL) continue;

            const OcSourceFile *saved_source = ctx->mod.source;
            for (size_t k = 0; k < gm->module.item_count; k++) {
                const OcItem *gi = gm->module.items[k];
                if (gi->kind != OC_ITEM_IMPL) continue;
                ctx->mod.source = &gm->source;
                oc_sema_collect_impl(ctx, gi);
                ctx->mod.source = saved_source;
                OcImplInfo *impl = ctx->env->res->impls[ctx->env->res->impl_count - 1u];
                OcDeriveOrigin *origin = (OcDeriveOrigin *)oc_arena_alloc_zero(&ctx->env->res->arena, sizeof(OcDeriveOrigin));
                OC_ASSERT(origin != NULL);
                origin->decl = item;
                origin->decl_source = saved_source;
                origin->kind = kind;
                origin->attr_span = arg->span;
                oc_ptrmap_put(&ctx->env->res->derive_origins, &ctx->env->res->arena, impl, origin);
            }
        }
    }
}

static bool field_supports(OcSemaCtx *ctx, OcType *ft, const OcInterfaceInfo *iface) {
    if (oc_type_is_error(ft) || iface == NULL) return true;
    return oc_sema_find_impl(ctx, ft, iface) != NULL;
}

static void check_derive_fields(OcSemaCtx *ctx, OcImplInfo *impl) {
    const OcDeriveOrigin *origin = (const OcDeriveOrigin *)oc_ptrmap_get(&ctx->env->res->derive_origins, impl);
    if (origin == NULL || impl->target == NULL) return;
    const OcSourceFile *saved_source = ctx->mod.source;
    ctx->mod.source = origin->decl_source;
    const OcInterfaceInfo *iface = impl->iface;
    const char *dname = k_derive_names[origin->kind];
    if (impl->target->kind == OC_TY_STRUCT) {
        OcStructInfo *si = impl->target->as.struct_info;
        for (size_t f = 0; f < si->field_count; f++) {
            if (!field_supports(ctx, si->fields[f].type, iface)) {
                oc_sema_error(ctx, si->fields[f].span,
                              "cannot derive '%s' for '" OC_STR_FMT "': field '" OC_STR_FMT "' of type '%s' does not implement '%s'",
                              dname, OC_STR_ARG(si->name), OC_STR_ARG(si->fields[f].name),
                              oc_type_to_cstr(&ctx->env->res->arena, si->fields[f].type), dname);
                impl->bad = true;
            }
        }
    } else if (impl->target->kind == OC_TY_ENUM) {
        OcEnumInfo *ei = impl->target->as.enum_info;
        for (size_t v = 0; v < ei->variant_count; v++) {
            for (size_t p = 0; p < ei->variants[v].payload_count; p++) {
                OcType *pt = ei->variants[v].payload_types[p];
                if (!oc_type_is_error(pt) && oc_type_is_owning(pt)) {
                    oc_sema_error(ctx, ei->variants[v].span,
                                  "cannot derive '%s' for '" OC_STR_FMT "': variant '" OC_STR_FMT "' has an owning payload of type '%s'",
                                  dname, OC_STR_ARG(ei->name), OC_STR_ARG(ei->variants[v].name),
                                  oc_type_to_cstr(&ctx->env->res->arena, pt));
                    impl->bad = true;
                } else if (!field_supports(ctx, pt, iface)) {
                    oc_sema_error(ctx, ei->variants[v].span,
                                  "cannot derive '%s' for '" OC_STR_FMT "': variant '" OC_STR_FMT "' has a payload of type '%s', which does not implement '%s'",
                                  dname, OC_STR_ARG(ei->name), OC_STR_ARG(ei->variants[v].name),
                                  oc_type_to_cstr(&ctx->env->res->arena, pt), dname);
                    impl->bad = true;
                }
            }
        }
    }
    ctx->mod.source = saved_source;
}
