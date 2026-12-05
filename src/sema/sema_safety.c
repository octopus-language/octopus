#include "sema/sema_internal.h"

#include <string.h>

/* =========================================================================
 * Post-Typecheck Safety Analysis Pass
 *
 * Runs over an already type-checked function body (reading resolved types,
 * symbols, calls, coercions, and bindings from OcSemaResult) and enforces:
 *   1. Definite initialization
 *   2. Ownership, move tracking, `take self` field moves & must-consume `deinit`
 *   3. Borrow / loan tracking, aliasing & same-call argument aliasing
 *   4. Stack & temporary escape analysis
 * ========================================================================= */

typedef struct {
    uint32_t scope_depth;
    OcRefOrigin merged_origin;
    bool has_origin;
} OcSafeYield;

static OcExprInfo safety_check_expr(OcSemaCtx *ctx, const OcExpr *expr, bool check_init);
static OcExprInfo safety_check_rvalue(OcSemaCtx *ctx, const OcExpr *expr);
static void safety_check_stmt(OcSemaCtx *ctx, const OcStmt *stmt, OcSafeYield *sy);
static void safety_check_block_stmts(OcSemaCtx *ctx, const OcStmt *blk, OcSafeYield *sy);
static void safety_check_value_stmt(OcSemaCtx *ctx, const OcStmt *stmt, OcSafeYield *sy);

/* --- Loop Stack Helpers (Pass B) --- */

static void safety_push_loop(OcSemaCtx *ctx, OcStr label, bool is_loop,
                             OcSafeYield *sy, uint32_t scope_depth) {
    if (ctx->fn.loop_stack_count >= ctx->fn.loop_stack_cap) {
        size_t nc = ctx->fn.loop_stack_cap == 0 ? 8u : ctx->fn.loop_stack_cap * 2u;
        OcLoopTrack *next = (OcLoopTrack *)realloc(ctx->fn.loop_stack, nc * sizeof(OcLoopTrack));
        OC_ASSERT(next != NULL);
        ctx->fn.loop_stack = next;
        ctx->fn.loop_stack_cap = nc;
    }
    OcLoopTrack *tr = &ctx->fn.loop_stack[ctx->fn.loop_stack_count++];
    tr->has_break = false;
    oc_flow_init(&tr->break_flow);
    tr->has_continue = false;
    oc_flow_init(&tr->continue_flow);
    tr->scope_depth = scope_depth;
    tr->label = label;
    tr->is_loop = is_loop;
    tr->safety_yield = sy;
    ctx->fn.loop_depth++;
}

static OcLoopTrack safety_pop_loop(OcSemaCtx *ctx) {
    OC_ASSERT(ctx->fn.loop_stack_count > 0);
    ctx->fn.loop_depth--;
    return ctx->fn.loop_stack[--ctx->fn.loop_stack_count];
}

static OcLoopTrack *safety_find_loop(OcSemaCtx *ctx, OcIdent label) {
    if (ctx->fn.loop_stack_count == 0u) return NULL;
    if (label.name.len == 0u) return &ctx->fn.loop_stack[ctx->fn.loop_stack_count - 1u];
    for (size_t i = ctx->fn.loop_stack_count; i > 0; i--) {
        if (oc_str_eq(ctx->fn.loop_stack[i - 1u].label, label.name)) {
            return &ctx->fn.loop_stack[i - 1u];
        }
    }
    return NULL;
}

/* --- Yield Escape Helper --- */

static void safety_check_yield_escape(OcSemaCtx *ctx, const OcSafeYield *sy,
                                      OcRefOrigin o, OcSpan span) {
    if (ctx->fn.unsafe_depth > 0u || sy == NULL) return;
    const OcSymbol *root = NULL;
    OcSpan borrow_span = span;
    bool declared_note = false;
    if (o.is_local && o.local != NULL) {
        if (o.scope_depth > sy->scope_depth) {
            root = o.local;
            borrow_span = o.local->span;
            declared_note = true;
        }
    } else {
        for (const OcLoan *l = o.loans; l != NULL; l = l->next) {
            if (l->is_deref) continue;
            const OcSymbol *r = oc_sema_loan_root(ctx, l);
            if (r != NULL && r->scope_depth > sy->scope_depth) {
                root = r;
                borrow_span = l->span;
                break;
            }
        }
    }
    if (root == NULL) return;
    oc_sema_error(ctx, span, "this value borrows '" OC_STR_FMT "', which does not live past the end of its block",
                  OC_STR_ARG(root->name));
    oc_sema_note(ctx, borrow_span, declared_note ? "'" OC_STR_FMT "' is declared here, inside the block"
                                                 : "'" OC_STR_FMT "' is borrowed here",
                 OC_STR_ARG(root->name));
}

static void safety_yield_expr(OcSemaCtx *ctx, OcSafeYield *sy, const OcExpr *e) {
    if (e == NULL) return;
    OcExprInfo info = safety_check_rvalue(ctx, e);
    if (info.type != NULL && !oc_type_is_error(info.type) && oc_type_can_hold_ref(info.type)) {
        safety_check_yield_escape(ctx, sy, info.origin, e->span);
    }
    if (sy != NULL && info.type != NULL && info.type->kind != OC_TY_NORETURN) {
        sy->merged_origin = sy->has_origin
            ? oc_origin_merge(ctx, sy->merged_origin, info.origin)
            : info.origin;
        sy->has_origin = true;
    }
}

/* Globals and data constants are places with static storage: references to them never dangle,
 * and they are not tracked by the per-function flow analysis */
static bool mark_static_place(const OcSymbol *sym, OcExprInfo *info) {
    if (sym == NULL || sym->item_decl == NULL || sym->local_id != UINT32_MAX) return false;
    bool is_var = sym->kind == OC_SYM_VAR && sym->item_decl->kind == OC_ITEM_VAR;
    bool is_data = sym->kind == OC_SYM_CONST && sym->item_decl->kind == OC_ITEM_CONST &&
                   sym->const_val.kind == OC_CONST_NONE;
    if (!is_var && !is_data) return false;
    info->sym = sym;
    info->is_lvalue = true;
    info->is_mut_lvalue = is_var;
    info->lvalue_root = sym;
    return true;
}

/* --- Local Activation Helper --- */

static void safety_activate_local(OcSemaCtx *ctx, const OcSymbol *sym, OcInitState init,
                                  OcRefOrigin origin, OcSpan span, bool is_null_init) {
    if (sym == NULL || sym->local_id == UINT32_MAX || sym->local_id >= ctx->fn.flow.count) return;
    uint32_t id = sym->local_id;
    OcLocalFlow *lf = &ctx->fn.flow.vars[id];
    memset(lf, 0, sizeof(*lf));
    lf->init = init;
    lf->known_null = is_null_init;
    bool owns = (init != OC_INIT_UNINIT) && sym->type != NULL &&
                !oc_type_is_error(sym->type) && oc_type_is_owning(sym->type) && !is_null_init;
    if (sym->is_self && sym->self_kind != OC_SELF_TAKE) owns = false;
    lf->may_hold_resource = owns;
    if (init != OC_INIT_UNINIT) {
        oc_flow_set_origin(ctx, id, origin, span);
    }
}

/* Applies array-to-slice coercion borrow & origin when recorded by Pass A. */
static void safety_apply_coerce_origin(OcSemaCtx *ctx, const OcExpr *expr,
                                       const OcExprRes *er, OcExprInfo *info) {
    if (er == NULL || !er->coerce_array_slice) return;
    OcSpan span = expr != NULL ? expr->span : oc_span_make(0, 0);
    if (info->lvalue_root != NULL && !info->lvalue_through_deref &&
        info->lvalue_root->local_id != UINT32_MAX) {
        oc_sema_check_borrow(ctx, info->lvalue_root, info->has_lvalue_field,
                             info->lvalue_field, er->coerce_mut_slice, span);
        info->origin = (OcRefOrigin){
            .is_local = true,
            .scope_depth = info->lvalue_root->scope_depth,
            .local = info->lvalue_root,
            .field_name = info->lvalue_field,
            .has_field = info->has_lvalue_field
        };
    } else if (!info->is_lvalue) {
        info->origin.is_temp = true;
        info->origin.temp_span = span;
    }
}

/* --- Expression Safety Checking --- */

/* --- References a Call May Store ---
 *
 * Function signatures don't say what a callee keeps, so a call is assumed to store any
 * reference it is given wherever it can: in memory it may mutate through a `mut self`
 * receiver or a `*mut` / `[]mut` / `*mut dyn` argument, when that memory can hold a reference
 * of the same type. Types decide "can hold": the safe references (`*T`, `[]T`, `str`,
 * `*dyn I`) reachable from the stored-into type, keyed by what they point to, against those
 * the passed value contains. Raw `[*]T` storage (a container's buffer) is not itself such a
 * place, but its elements are, so `Vec[*i32]` holds `*i32` while `ByteBuf` holds no `str`.
 * A store into a local makes that local borrow what was stored; a store into the caller's
 * memory (through a parameter, `self`, or a pointer whose target is unknown) requires the
 * stored reference to outlive the function. */

#define OC_LEAF_MAX 256u

typedef struct {
    const OcType *key;  /* What the reference points to (`str` → `u8`, `*[N]T` → `T`) */
    bool is_dyn;        /* `*dyn I`: `key` is the interface */
    bool from_ptr;      /* A single-item `*T`, which also converts to `*dyn I` */
} OcRefLeaf;

typedef struct {
    OcRefLeaf items[OC_LEAF_MAX];
    size_t count;
    bool any;           /* Too many to list: assume it matches everything */
    const void *seen[OC_LEAF_MAX];
    size_t seen_count;
} OcLeafSet;

static void leaf_add(OcLeafSet *s, const OcType *key, bool is_dyn, bool from_ptr) {
    if (key == NULL || s->any) return;
    for (size_t i = 0; i < s->count; i++) {
        if (s->items[i].is_dyn == is_dyn && oc_type_eq(s->items[i].key, key)) {
            s->items[i].from_ptr = s->items[i].from_ptr || from_ptr;
            return;
        }
    }
    if (s->count >= OC_LEAF_MAX) {
        s->any = true;
        return;
    }
    s->items[s->count++] = (OcRefLeaf){ .key = key, .is_dyn = is_dyn, .from_ptr = from_ptr };
}

/* Visits each nominal type once (types can be recursive through references) */
static bool leaf_seen(OcLeafSet *s, const void *p) {
    for (size_t i = 0; i < s->seen_count; i++) {
        if (s->seen[i] == p) return true;
    }
    if (s->seen_count >= OC_LEAF_MAX) {
        s->any = true;
        return true;
    }
    s->seen[s->seen_count++] = p;
    return false;
}

/* The references a value of type `t` contains; `through_refs` also adds those reachable
 * through them (the places a store into `t` can reach) */
static void collect_leaves(OcSemaCtx *ctx, OcLeafSet *s, const OcType *t, bool through_refs, uint32_t depth) {
    if (t == NULL || s->any || !oc_type_can_hold_ref(t)) return;
    if (depth > 32u) {
        s->any = true;
        return;
    }
    switch (t->kind) {
        case OC_TY_PTR: {
            const OcType *e = t->as.ptr.elem;
            if (e != NULL && e->kind == OC_TY_ARRAY) leaf_add(s, e->as.array.elem, false, false);
            leaf_add(s, e, false, true);
            if (through_refs) collect_leaves(ctx, s, e, true, depth + 1u);
            break;
        }
        case OC_TY_SLICE:
            leaf_add(s, t->as.ptr.elem, false, false);
            if (through_refs) collect_leaves(ctx, s, t->as.ptr.elem, true, depth + 1u);
            break;
        case OC_TY_STR:
            leaf_add(s, ctx->env->res->types.ty_u8, false, false);
            break;
        case OC_TY_DYN_PTR:
            leaf_add(s, t->as.ptr.elem, true, false);
            break;
        case OC_TY_MANY_PTR:
            if (through_refs) collect_leaves(ctx, s, t->as.ptr.elem, true, depth + 1u);
            break;
        case OC_TY_ARRAY:
            collect_leaves(ctx, s, t->as.array.elem, through_refs, depth + 1u);
            break;
        case OC_TY_OPTIONAL:
            collect_leaves(ctx, s, t->as.optional.inner, through_refs, depth + 1u);
            break;
        case OC_TY_ERROR_UNION:
            collect_leaves(ctx, s, t->as.error_union.ok_type, through_refs, depth + 1u);
            break;
        case OC_TY_STRUCT: {
            const OcStructInfo *si = t->as.struct_info;
            if (si == NULL || leaf_seen(s, si)) break;
            for (size_t i = 0; i < si->field_count; i++) {
                collect_leaves(ctx, s, si->fields[i].type, through_refs, depth + 1u);
            }
            break;
        }
        case OC_TY_ENUM: {
            const OcEnumInfo *ei = t->as.enum_info;
            if (ei == NULL || leaf_seen(s, ei)) break;
            for (size_t i = 0; i < ei->variant_count; i++) {
                for (size_t j = 0; j < ei->variants[i].payload_count; j++) {
                    collect_leaves(ctx, s, ei->variants[i].payload_types[j], through_refs, depth + 1u);
                }
            }
            break;
        }
        default:
            break;
    }
}

/* The types of the memory a value of type `t` owns through its raw `[*]T` buffers (an element,
 * or a field of one): what a reference into that memory, such as `v.as_slice()`, points to */
static void collect_storage_keys(OcSemaCtx *ctx, OcLeafSet *s, const OcType *t, uint32_t depth) {
    if (t == NULL || s->any) return;
    if (depth > 32u) {
        s->any = true;
        return;
    }
    leaf_add(s, t, false, true);
    switch (t->kind) {
        case OC_TY_ARRAY:
            collect_storage_keys(ctx, s, t->as.array.elem, depth + 1u);
            break;
        case OC_TY_OPTIONAL:
            collect_storage_keys(ctx, s, t->as.optional.inner, depth + 1u);
            break;
        case OC_TY_STRUCT: {
            const OcStructInfo *si = t->as.struct_info;
            if (si == NULL || leaf_seen(s, si)) break;
            for (size_t i = 0; i < si->field_count; i++) {
                collect_storage_keys(ctx, s, si->fields[i].type, depth + 1u);
            }
            break;
        }
        default:
            break;
    }
}

static void collect_owned_keys(OcSemaCtx *ctx, OcLeafSet *s, const OcType *t, uint32_t depth) {
    if (t == NULL || s->any) return;
    if (depth > 32u) {
        s->any = true;
        return;
    }
    switch (t->kind) {
        case OC_TY_MANY_PTR:
            collect_storage_keys(ctx, s, t->as.ptr.elem, depth + 1u);
            break;
        case OC_TY_ARRAY:
            collect_owned_keys(ctx, s, t->as.array.elem, depth + 1u);
            break;
        case OC_TY_OPTIONAL:
            collect_owned_keys(ctx, s, t->as.optional.inner, depth + 1u);
            break;
        case OC_TY_ERROR_UNION:
            collect_owned_keys(ctx, s, t->as.error_union.ok_type, depth + 1u);
            break;
        case OC_TY_STRUCT: {
            const OcStructInfo *si = t->as.struct_info;
            if (si == NULL || leaf_seen(s, si)) break;
            for (size_t i = 0; i < si->field_count; i++) {
                collect_owned_keys(ctx, s, si->fields[i].type, depth + 1u);
            }
            break;
        }
        case OC_TY_ENUM: {
            const OcEnumInfo *ei = t->as.enum_info;
            if (ei == NULL || leaf_seen(s, ei)) break;
            for (size_t i = 0; i < ei->variant_count; i++) {
                for (size_t j = 0; j < ei->variants[i].payload_count; j++) {
                    collect_owned_keys(ctx, s, ei->variants[i].payload_types[j], depth + 1u);
                }
            }
            break;
        }
        default:
            break;
    }
}

/* Every type that implements interface `iface_ty` can be behind a `*mut dyn` pointer whose
 * target is unknown, so a store through it may reach any of their references */
static void collect_dyn_leaves(OcSemaCtx *ctx, OcLeafSet *s, const OcType *iface_ty) {
    if (iface_ty == NULL || iface_ty->kind != OC_TY_INTERFACE || iface_ty->as.iface_info == NULL) {
        s->any = true;
        return;
    }
    const OcInterfaceInfo *ii = iface_ty->as.iface_info;
    for (size_t i = 0; i < ctx->env->res->impl_count && !s->any; i++) {
        const OcImplInfo *impl = ctx->env->res->impls[i];
        if (impl == NULL || impl->bad) continue;
        if (impl->is_generic) {
            /* Its instances may not exist yet */
            if (impl->iface_template == ii->template_item) s->any = true;
            continue;
        }
        if (impl->iface == ii && impl->target != NULL) {
            collect_leaves(ctx, s, impl->target, true, 0u);
        }
    }
}

/* What a call can store into through argument type `t`: everything reachable from the
 * targets of its mutable references */
static void collect_mut_targets(OcSemaCtx *ctx, OcLeafSet *s, const OcType *t, uint32_t depth) {
    if (t == NULL || s->any) return;
    if (depth > 32u) {
        s->any = true;
        return;
    }
    switch (t->kind) {
        case OC_TY_PTR:
        case OC_TY_SLICE:
            if (t->as.ptr.is_mut) {
                collect_leaves(ctx, s, t->as.ptr.elem, true, depth + 1u);
            } else {
                collect_mut_targets(ctx, s, t->as.ptr.elem, depth + 1u);
            }
            break;
        case OC_TY_DYN_PTR:
            if (t->as.ptr.is_mut) collect_dyn_leaves(ctx, s, t->as.ptr.elem);
            break;
        case OC_TY_ARRAY:
            collect_mut_targets(ctx, s, t->as.array.elem, depth + 1u);
            break;
        case OC_TY_OPTIONAL:
            collect_mut_targets(ctx, s, t->as.optional.inner, depth + 1u);
            break;
        case OC_TY_ERROR_UNION:
            collect_mut_targets(ctx, s, t->as.error_union.ok_type, depth + 1u);
            break;
        case OC_TY_STRUCT: {
            const OcStructInfo *si = t->as.struct_info;
            if (si == NULL || leaf_seen(s, si)) break;
            for (size_t i = 0; i < si->field_count; i++) {
                collect_mut_targets(ctx, s, si->fields[i].type, depth + 1u);
            }
            break;
        }
        case OC_TY_ENUM: {
            const OcEnumInfo *ei = t->as.enum_info;
            if (ei == NULL || leaf_seen(s, ei)) break;
            for (size_t i = 0; i < ei->variant_count; i++) {
                for (size_t j = 0; j < ei->variants[i].payload_count; j++) {
                    collect_mut_targets(ctx, s, ei->variants[i].payload_types[j], depth + 1u);
                }
            }
            break;
        }
        default:
            break;
    }
}

static bool type_may_implement(OcSemaCtx *ctx, const OcType *t, const OcType *iface_ty) {
    if (iface_ty == NULL || iface_ty->kind != OC_TY_INTERFACE || iface_ty->as.iface_info == NULL) return true;
    const OcInterfaceInfo *ii = iface_ty->as.iface_info;
    for (size_t i = 0; i < ctx->env->res->impl_count; i++) {
        const OcImplInfo *impl = ctx->env->res->impls[i];
        if (impl == NULL || impl->bad) continue;
        if (impl->is_generic) {
            if (impl->iface_template == ii->template_item) return true;
            continue;
        }
        if (impl->iface == ii && impl->target != NULL && oc_type_eq(impl->target, t)) return true;
    }
    return false;
}

static bool leaves_match(OcSemaCtx *ctx, const OcLeafSet *place, const OcLeafSet *value) {
    if (place->any) return value->any || value->count > 0u;
    if (value->any) return place->count > 0u;
    for (size_t i = 0; i < place->count; i++) {
        const OcRefLeaf *p = &place->items[i];
        for (size_t j = 0; j < value->count; j++) {
            const OcRefLeaf *v = &value->items[j];
            if (p->is_dyn == v->is_dyn && oc_type_eq(p->key, v->key)) return true;
            if (p->is_dyn && !v->is_dyn && v->from_ptr && type_may_implement(ctx, v->key, p->key)) return true;
        }
    }
    return false;
}

static const OcType *ref_pointee_of(const OcType *t) {
    if (t != NULL && t->kind == OC_TY_OPTIONAL) t = t->as.optional.inner;
    if (t == NULL) return NULL;
    if (t->kind == OC_TY_PTR || t->kind == OC_TY_SLICE) return t->as.ptr.elem;
    return NULL;
}

/* A value of type `ty` derived through pointer local `p` may point into memory that `p`'s
 * target owns: its type can refer to an element (or a field of one) of the target's raw
 * buffers. A copy of `p` itself, or a reference into the target's inline fields, cannot. */
static bool may_point_into_owned(OcSemaCtx *ctx, const OcSymbol *p, const OcType *ty) {
    const OcType *pointee = NULL;
    if (p->is_self) {
        pointee = p->type;
    } else {
        const OcType *t = p->type;
        if (t != NULL && t->kind == OC_TY_OPTIONAL) t = t->as.optional.inner;
        if (t == NULL) return true;
        if (t->kind == OC_TY_DYN_PTR) return true;
        pointee = ref_pointee_of(t);
    }
    if (pointee == NULL) return true;
    OcLeafSet owned, leaves;
    memset(&owned, 0, sizeof(owned));
    memset(&leaves, 0, sizeof(leaves));
    collect_owned_keys(ctx, &owned, pointee, 0u);
    collect_leaves(ctx, &leaves, ty, false, 0u);
    if (owned.any) return leaves.any || leaves.count > 0u;
    if (leaves.any) return owned.count > 0u;
    for (size_t i = 0; i < owned.count; i++) {
        for (size_t j = 0; j < leaves.count; j++) {
            const OcRefLeaf *o = &owned.items[i];
            const OcRefLeaf *v = &leaves.items[j];
            if (!v->is_dyn && oc_type_eq(o->key, v->key)) return true;
            if (v->is_dyn && type_may_implement(ctx, o->key, v->key)) return true;
        }
    }
    return false;
}

/* Mutable references a call can write through; raw `[*]mut T` pointers are outside this
 * analysis (writing through them needs `unsafe`) */
static bool type_has_safe_mut_ref(const OcType *t, uint32_t depth) {
    if (t == NULL || depth > 32u) return false;
    switch (t->kind) {
        case OC_TY_PTR:
        case OC_TY_SLICE:
            return t->as.ptr.is_mut || type_has_safe_mut_ref(t->as.ptr.elem, depth + 1u);
        case OC_TY_DYN_PTR:
            return t->as.ptr.is_mut;
        case OC_TY_ARRAY:
            return type_has_safe_mut_ref(t->as.array.elem, depth + 1u);
        case OC_TY_OPTIONAL:
            return type_has_safe_mut_ref(t->as.optional.inner, depth + 1u);
        case OC_TY_ERROR_UNION:
            return type_has_safe_mut_ref(t->as.error_union.ok_type, depth + 1u);
        case OC_TY_STRUCT:
            for (size_t i = 0; i < t->as.struct_info->field_count; i++) {
                if (type_has_safe_mut_ref(t->as.struct_info->fields[i].type, depth + 1u)) return true;
            }
            return false;
        case OC_TY_ENUM:
            for (size_t i = 0; i < t->as.enum_info->variant_count; i++) {
                for (size_t j = 0; j < t->as.enum_info->variants[i].payload_count; j++) {
                    if (type_has_safe_mut_ref(t->as.enum_info->variants[i].payload_types[j], depth + 1u)) return true;
                }
            }
            return false;
        default:
            return false;
    }
}

/* A value a call receives: an argument, or the receiver */
typedef struct {
    const OcType *ty;          /* Its type; NULL for a receiver place passed as `*Self` */
    const OcType *pointee;     /* The receiver place's type when `ty` is NULL */
    OcRefOrigin origin;        /* Where it points (the place itself for a receiver place) */
    OcSpan span;
    /* As a store target */
    bool is_target;
    OcLeafSet *targets;        /* What it can store into when its targets are unknown */
    const OcSymbol *place;     /* A receiver place: the local itself is stored into */
    OcRefOrigin target_origin; /* Otherwise: the locals it points to */
    const OcSymbol *base;      /* The pointer local the target is reached through, if any */
} OcCallVal;

/* The local a place expression (`p`, `p.f`, `a[i].f`, `&mut p.f`, `self.items`) starts from.
 * `*is_ref`: the local is a pointer, slice, `dyn` pointer or `self` receiver, and
 * `*field` names the field read directly through it, if any. NULL for temporaries and globals. */
static const OcSymbol *place_base(OcSemaCtx *ctx, const OcExpr *e, bool *is_ref, bool *has_field, OcStr *field) {
    *is_ref = false;
    *has_field = false;
    *field = OC_STR_LIT("");
    e = oc_sema_unwrap_group(e);
    if (e != NULL && e->kind == OC_EXPR_UNARY &&
        (e->as.unary.op == OC_UNARY_ADDR || e->as.unary.op == OC_UNARY_ADDR_MUT)) {
        e = e->as.unary.operand;
    }
    bool have_field = false;
    OcStr last_field = OC_STR_LIT("");
    const OcSymbol *sym = NULL;
    for (uint32_t guard = 0; e != NULL && guard < 256u && sym == NULL; guard++) {
        switch (e->kind) {
            case OC_EXPR_GROUP:
                e = e->as.group.inner;
                break;
            case OC_EXPR_FIELD: {
                const OcExprRes *tr = oc_sema_expr_res(ctx->env->res, e->as.field.target);
                if (tr != NULL && tr->sym != NULL &&
                    (tr->sym->kind == OC_SYM_IMPORT || tr->sym->kind == OC_SYM_TYPE)) {
                    return NULL;
                }
                have_field = true;
                last_field = e->as.field.field.name;
                e = e->as.field.target;
                break;
            }
            case OC_EXPR_INDEX:
                have_field = false;
                e = e->as.index.target;
                break;
            case OC_EXPR_DEREF:
                have_field = false;
                e = e->as.deref.target;
                break;
            case OC_EXPR_SELF:
                sym = ctx->fn.self_sym;
                if (sym == NULL) return NULL;
                break;
            case OC_EXPR_IDENT: {
                const OcExprRes *er = oc_sema_expr_res(ctx->env->res, e);
                sym = er != NULL ? er->sym : NULL;
                if (sym == NULL) return NULL;
                break;
            }
            default:
                return NULL;
        }
    }
    if (sym == NULL || sym->local_id == UINT32_MAX || sym->local_id >= ctx->fn.flow.count) return NULL;
    *is_ref = oc_sema_is_ref_local(sym);
    if (*is_ref && have_field) {
        *has_field = true;
        *field = last_field;
    }
    return sym;
}

/* Adds the locals `o` points to, and those they point to in turn (a pointer to a struct that
 * holds a `*mut` reaches its target too), to `roots` */
static size_t collect_store_roots(OcSemaCtx *ctx, OcRefOrigin o, const OcSymbol **roots, size_t cap) {
    size_t n = 0;
    const OcLoan *second = NULL;
    if (o.is_local && o.local != NULL && o.local->local_id != UINT32_MAX && n < cap) {
        roots[n++] = o.local;
        if (o.local->local_id < ctx->fn.flow.count) second = ctx->fn.flow.vars[o.local->local_id].origin.loans;
    }
    for (int pass = 0; pass < 2; pass++) {
        for (const OcLoan *l = pass == 0 ? o.loans : second; l != NULL; l = l->next) {
            if (l->is_deref || !l->is_mut) continue;
            const OcSymbol *r = oc_sema_loan_root(ctx, l);
            if (r == NULL) continue;
            bool dup = false;
            for (size_t i = 0; i < n; i++) dup = dup || roots[i] == r;
            if (!dup && n < cap) roots[n++] = r;
        }
    }
    return n;
}

static void note_store_source(OcSemaCtx *ctx, const OcSymbol *src_root, bool at_decl, OcSpan borrow_span) {
    if (at_decl) {
        oc_sema_note(ctx, borrow_span, "'" OC_STR_FMT "' is declared here", OC_STR_ARG(src_root->name));
    } else {
        oc_sema_note(ctx, borrow_span, "borrow of '" OC_STR_FMT "' created here", OC_STR_ARG(src_root->name));
    }
}

static void report_store_escape(OcSemaCtx *ctx, const OcSymbol *src_root, bool src_is_temp,
                                const OcSymbol *into, bool at_decl, OcSpan borrow_span, OcSpan span) {
    if (src_is_temp) {
        oc_sema_error(ctx, span,
                      "this call may store a reference to a temporary array in memory that outlives function '" OC_STR_FMT "'",
                      OC_STR_ARG(ctx->fn.name));
        oc_sema_note(ctx, borrow_span, "the temporary is created here");
    } else if (into != NULL) {
        oc_sema_error(ctx, span,
                      "this call may store a reference %s'" OC_STR_FMT "' in '" OC_STR_FMT "', which outlives it",
                      src_root->is_scoped_resource ? "allocated from scoped resource " : "to ",
                      OC_STR_ARG(src_root->name), OC_STR_ARG(into->name));
        note_store_source(ctx, src_root, at_decl, borrow_span);
        oc_sema_note(ctx, into->span, "'" OC_STR_FMT "' can hold a reference of this type, so the call is assumed to keep it",
                     OC_STR_ARG(into->name));
    } else {
        oc_sema_error(ctx, span,
                      "this call may store a reference to %s '" OC_STR_FMT "' in memory that outlives function '" OC_STR_FMT "'",
                      src_root->is_scoped_resource ? "scoped resource" : "local variable",
                      OC_STR_ARG(src_root->name), OC_STR_ARG(ctx->fn.name));
        note_store_source(ctx, src_root, at_decl, borrow_span);
    }
}

/* Checks a store of `stored` into local `into` (NULL: memory owned by the caller) */
static bool check_store(OcSemaCtx *ctx, const OcSymbol *into, OcRefOrigin stored, OcSpan span) {
    if (into == NULL && stored.is_temp) {
        report_store_escape(ctx, NULL, true, NULL, false, stored.temp_span, span);
        return false;
    }
    if (stored.is_local && stored.local != NULL && stored.local != into) {
        bool escapes = into != NULL ? stored.local->scope_depth > into->scope_depth
                                    : !oc_sema_root_outlives_function(stored.local);
        if (escapes) {
            report_store_escape(ctx, stored.local, false, into, true, stored.local->span, span);
            return false;
        }
    }
    for (const OcLoan *l = stored.loans; l != NULL; l = l->next) {
        if (l->is_deref) continue;
        const OcSymbol *r = oc_sema_loan_root(ctx, l);
        if (r == NULL || r == into) continue;
        bool escapes;
        if (into != NULL) {
            escapes = r->scope_depth > into->scope_depth;
        } else {
            /* A by-value parameter is a shallow copy: memory it merely refers to outlives it */
            escapes = !oc_sema_root_outlives_function(r) && !((r->is_param || r->is_self) && !l->is_storage);
        }
        if (escapes) {
            report_store_escape(ctx, r, false, into, false, l->span, span);
            return false;
        }
    }
    return true;
}

static void store_into_local(OcSemaCtx *ctx, const OcSymbol *into, OcRefOrigin stored, OcSpan span) {
    if (oc_sema_root_outlives_function(into)) {
        (void)check_store(ctx, NULL, stored, span);
        return;
    }
    if (!check_store(ctx, into, stored, span)) return;
    if (into->local_id >= ctx->fn.flow.count) return;
    OcRefOrigin *io = &ctx->fn.flow.vars[into->local_id].origin;
    for (const OcLoan *l = oc_value_loans(ctx, stored, NULL, span); l != NULL; l = l->next) {
        if (l->root_id == into->local_id) continue;
        const OcSymbol *r = oc_sema_loan_root(ctx, l);
        if (r == NULL) continue;
        io->loans = l->is_deref
            ? oc_loans_add_deref(ctx, io->loans, r, l->is_owned, l->has_field, l->field, l->span)
            : oc_loans_add(ctx, io->loans, r, l->is_mut, l->is_storage, l->has_field, l->field, l->span);
    }
}

/* A store into the caller's memory reached through pointer local `base`: `base` now refers
 * to what was derived from other pointers, so mutating through those conflicts with it */
static void store_reborrows_into_base(OcSemaCtx *ctx, const OcSymbol *base, OcRefOrigin stored) {
    if (base == NULL || base->local_id >= ctx->fn.flow.count) return;
    OcRefOrigin *bo = &ctx->fn.flow.vars[base->local_id].origin;
    for (const OcLoan *l = stored.loans; l != NULL; l = l->next) {
        if (!l->is_deref || l->root_id == base->local_id) continue;
        const OcSymbol *r = oc_sema_loan_root(ctx, l);
        if (r != NULL) bo->loans = oc_loans_add_deref(ctx, bo->loans, r, l->is_owned, l->has_field, l->field, l->span);
    }
}

/* Applies the stores a call may perform from each value into each mutable target */
static void safety_check_call_stores(OcSemaCtx *ctx, OcCallVal *vals, size_t count) {
    if (ctx->fn.unsafe_depth > 0u) return;
    for (size_t t = 0; t < count; t++) {
        OcCallVal *tv = &vals[t];
        if (!tv->is_target) continue;

        const OcSymbol *roots[16];
        size_t nroots = 0;
        if (tv->place != NULL) {
            roots[nroots++] = tv->place;
        } else {
            nroots = collect_store_roots(ctx, tv->target_origin, roots, 16u);
        }
        OcLeafSet place_leaves;
        memset(&place_leaves, 0, sizeof(place_leaves));
        if (nroots > 0u) {
            for (size_t r = 0; r < nroots; r++) collect_leaves(ctx, &place_leaves, roots[r]->type, true, 0u);
        } else if (tv->targets != NULL) {
            place_leaves = *tv->targets;
        }
        if (!place_leaves.any && place_leaves.count == 0u) continue;

        for (size_t si = 0; si < count; si++) {
            if (si == t) continue;
            const OcCallVal *sv = &vals[si];
            OcRefOrigin stored = oc_origin_none();
            bool any_stored = false;

            /* The value itself */
            OcLeafSet top;
            memset(&top, 0, sizeof(top));
            const OcType *pointee = sv->ty != NULL ? ref_pointee_of(sv->ty) : sv->pointee;
            if (sv->ty != NULL) {
                collect_leaves(ctx, &top, sv->ty, false, 0u);
            } else if (sv->pointee != NULL) {
                leaf_add(&top, sv->pointee, false, true);
            }
            if (leaves_match(ctx, &place_leaves, &top)) {
                stored = sv->origin;
                any_stored = true;
            }
            if (pointee != NULL) {
                /* The references the target holds: `&mut b` passes b's own references */
                OcLeafSet inner;
                memset(&inner, 0, sizeof(inner));
                collect_leaves(ctx, &inner, pointee, false, 0u);
                /* References into the memory the target owns: `&buf` gives `buf.as_str()` */
                OcLeafSet owned;
                memset(&owned, 0, sizeof(owned));
                collect_owned_keys(ctx, &owned, pointee, 0u);
                bool inner_hit = leaves_match(ctx, &place_leaves, &inner);
                bool owned_hit = leaves_match(ctx, &place_leaves, &owned);
                const OcSymbol *pl = (sv->origin.is_local && sv->origin.local != NULL &&
                                      sv->origin.local->local_id < ctx->fn.flow.count) ? sv->origin.local : NULL;
                if (inner_hit || owned_hit) {
                    OcRefOrigin held = oc_origin_none();
                    /* Derived through a pointer local: stays a reborrow of it */
                    for (const OcLoan *l = sv->origin.loans; l != NULL; l = l->next) {
                        if (l->is_deref) {
                            const OcSymbol *r = oc_sema_loan_root(ctx, l);
                            if (r != NULL) held.loans = oc_loans_add_deref(ctx, held.loans, r, l->is_owned, l->has_field, l->field, l->span);
                        }
                    }
                    if (pl != NULL && inner_hit) {
                        held = oc_origin_merge(ctx, held, ctx->fn.flow.vars[pl->local_id].origin);
                    }
                    if (pl != NULL && owned_hit) {
                        held.loans = oc_loans_add(ctx, held.loans, pl, false, false,
                                                  sv->origin.has_field, sv->origin.field_name, sv->span);
                    }
                    stored = any_stored ? oc_origin_merge(ctx, stored, held) : held;
                    any_stored = true;
                }
            }
            if (!any_stored) continue;

            if (nroots == 0u) {
                if (!check_store(ctx, NULL, stored, sv->span)) return;
                store_reborrows_into_base(ctx, tv->base, stored);
                continue;
            }
            for (size_t r = 0; r < nroots; r++) {
                if (roots[r] == stored.local && !stored.is_temp && stored.loans == NULL) continue;
                store_into_local(ctx, roots[r], stored, sv->span);
            }
        }
    }
}

static OcExprInfo safety_call_result_info(OcType *ret, const OcLoan *arg_loans) {
    OcExprInfo res = oc_sema_make_expr_info(ret);
    if (oc_type_can_hold_ref(ret)) res.origin.loans = arg_loans;
    return res;
}

/* Mutating through a reference argument (`*mut` / `[]mut` / `*mut dyn`, or a struct holding
 * one) that is not a fresh `&mut x` of a local, which `&mut` already checked */
static void safety_check_mut_arg_use(OcSemaCtx *ctx, const OcExpr *arg, OcSpan span) {
    bool is_ref = false, has_field = false;
    OcStr field;
    const OcSymbol *base = place_base(ctx, arg, &is_ref, &has_field, &field);
    if (base == NULL) return;
    const OcExpr *au = oc_sema_unwrap_group(arg);
    bool is_addr = au != NULL && au->kind == OC_EXPR_UNARY &&
                   (au->as.unary.op == OC_UNARY_ADDR || au->as.unary.op == OC_UNARY_ADDR_MUT);
    if (is_addr && !is_ref) {
        /* `&mut x.f` of a local place: unless the path goes through a pointer field, `&mut`
         * already checked the borrow */
        bool through = false;
        const OcExpr *e = oc_sema_unwrap_group(au->as.unary.operand);
        while (e != NULL && (e->kind == OC_EXPR_FIELD || e->kind == OC_EXPR_INDEX || e->kind == OC_EXPR_DEREF)) {
            const OcExprRes *r = oc_sema_expr_res(ctx->env->res, e);
            if (e->kind == OC_EXPR_DEREF || (r != NULL && e->kind == OC_EXPR_FIELD && r->field_through_deref)) through = true;
            if (e->kind == OC_EXPR_INDEX) {
                const OcExprRes *tr = oc_sema_expr_res(ctx->env->res, e->as.index.target);
                if (tr != NULL && tr->type != NULL && tr->type->kind != OC_TY_ARRAY) through = true;
            }
            e = e->kind == OC_EXPR_FIELD ? oc_sema_unwrap_group(e->as.field.target)
              : e->kind == OC_EXPR_INDEX ? oc_sema_unwrap_group(e->as.index.target)
              : oc_sema_unwrap_group(e->as.deref.target);
        }
        if (!through) return;
    }
    oc_sema_check_mut_use_through(ctx, base, is_ref, has_field, field,
                                  ctx->fn.flow.vars[base->local_id].origin, span);
}

static OcExprInfo safety_check_call(OcSemaCtx *ctx, const OcExpr *expr, const OcExprRes *er) {
    OcTypeTable *tt = &ctx->env->res->types;
    OcType *res_ty = (er != NULL && er->type != NULL) ? (OcType *)er->type : tt->ty_error;
    OcExprInfo info = oc_sema_make_expr_info(res_ty);

    size_t argc = expr->as.call.arg_count;
    OcCallBorrowList call_borrows = { 0 };
    const OcLoan *arg_loans = NULL;

    /* Enum variant constructor (`Enum.Variant(args...)`) */
    if (er == NULL || er->call_fn_type == NULL || er->call_fn_type->kind != OC_TY_FN) {
        OcRefOrigin merged = oc_origin_none();
        for (size_t i = 0; i < argc; i++) {
            OcExprInfo ai = safety_check_rvalue(ctx, expr->as.call.args[i]);
            merged = oc_origin_merge(ctx, merged, ai.origin);
        }
        info.origin = merged;
        return info;
    }

    const OcType *fty = er->call_fn_type;
    size_t pc = fty->as.fn_type.param_count;

    /* The receiver and the arguments, for the stores the call may perform */
    OcCallVal *vals = OC_ARENA_NEW_ARRAY(&ctx->env->res->arena, OcCallVal, argc + 1u);
    OC_ASSERT(vals != NULL);
    memset(vals, 0, (argc + 1u) * sizeof(OcCallVal));
    size_t nvals = 0;

    /* Instance method call (`receiver.method(...)` or `receiver.method[T](...)`) */
    if (er->call_receiver != NULL) {
        const OcExpr *target = er->call_receiver;
        OcExprInfo tinfo = safety_check_expr(ctx, target, true);
        OcSelfKind sk = er->call_self_kind;
        const OcExpr *tu = oc_sema_unwrap_group(target);
        bool recv_is_ptr = tinfo.type != NULL &&
                           (tinfo.type->kind == OC_TY_PTR || tinfo.type->kind == OC_TY_DYN_PTR);
        bool base_is_ref = false, base_has_field = false;
        OcStr base_field;
        const OcSymbol *base = place_base(ctx, target, &base_is_ref, &base_has_field, &base_field);
        bool direct_place = !recv_is_ptr && !tinfo.lvalue_through_deref && tinfo.lvalue_root != NULL &&
                            tinfo.lvalue_root->local_id != UINT32_MAX;

        if (sk == OC_SELF_TAKE) {
            if (tu != NULL && tu->kind == OC_EXPR_SELF) {
                (void)oc_sema_check_self_no_moved_fields(ctx, target->span);
            }
            if (tinfo.type != NULL && !oc_type_is_error(tinfo.type) && oc_type_is_owning(tinfo.type)) {
                oc_sema_consume_value(ctx, target, &tinfo);
            }
        } else if (sk == OC_SELF_MUT_REF) {
            if (tu != NULL && tu->kind == OC_EXPR_SELF) {
                (void)oc_sema_check_self_no_moved_fields(ctx, target->span);
            }
            if (tinfo.lvalue_root != NULL && !tinfo.lvalue_through_deref &&
                tinfo.lvalue_root->local_id != UINT32_MAX) {
                oc_sema_check_borrow(ctx, tinfo.lvalue_root, tinfo.has_lvalue_field,
                                     tinfo.lvalue_field, true, target->span);
                oc_sema_call_borrow_push(ctx, &call_borrows, (OcCallArgBorrow){
                    .root_id = tinfo.lvalue_root->local_id,
                    .has_field = tinfo.has_lvalue_field,
                    .field = tinfo.lvalue_field,
                    .is_mut = true,
                    .span = target->span,
                    .root_name = tinfo.lvalue_root->name
                });
            } else if (tinfo.sym != NULL && tinfo.sym->local_id != UINT32_MAX &&
                       tinfo.type != NULL &&
                       (tinfo.type->kind == OC_TY_PTR || tinfo.type->kind == OC_TY_DYN_PTR)) {
                oc_sema_call_borrow_push(ctx, &call_borrows, (OcCallArgBorrow){
                    .root_id = tinfo.sym->local_id,
                    .has_field = false,
                    .field = OC_STR_LIT(""),
                    .is_mut = true,
                    .span = target->span,
                    .root_name = tinfo.sym->name
                });
            }
            /* Mutating through a pointer while values derived from its target are alive */
            if (!direct_place) {
                if (base != NULL) {
                    oc_sema_check_mut_use_through(ctx, base, base_is_ref, base_has_field, base_field,
                                                  ctx->fn.flow.vars[base->local_id].origin, target->span);
                }
            }
        } else if (sk == OC_SELF_REF) {
            bool auto_deref = recv_is_ptr;
            const OcType *recv_ty = auto_deref ? tinfo.type->as.ptr.elem : tinfo.type;
            if (!auto_deref && !tinfo.is_lvalue && recv_ty != NULL &&
                !oc_type_is_error(recv_ty) && oc_type_is_owning(recv_ty)) {
                oc_sema_error(ctx, target->span,
                              "cannot borrow temporary owning value of type '%s' without binding it; the temporary would be leaked",
                              oc_type_to_cstr(&ctx->env->res->arena, recv_ty));
            }
            if (tu != NULL && tu->kind == OC_EXPR_SELF) {
                (void)oc_sema_check_self_no_moved_fields(ctx, target->span);
            }
            if (!auto_deref && tinfo.lvalue_root != NULL && tinfo.lvalue_root->local_id != UINT32_MAX) {
                oc_sema_check_borrow(ctx, tinfo.lvalue_root, tinfo.has_lvalue_field,
                                     tinfo.lvalue_field, false, target->span);
                oc_sema_call_borrow_push(ctx, &call_borrows, (OcCallArgBorrow){
                    .root_id = tinfo.lvalue_root->local_id,
                    .has_field = tinfo.has_lvalue_field,
                    .field = tinfo.lvalue_field,
                    .is_mut = false,
                    .span = target->span,
                    .root_name = tinfo.lvalue_root->name
                });
            }
        }

        /* The receiver as a value the call receives (and, for `mut self`, may store into) */
        OcCallVal *rv = &vals[nvals++];
        rv->span = target->span;
        if (sk == OC_SELF_TAKE || recv_is_ptr) {
            rv->ty = tinfo.type;
            rv->origin = tinfo.origin;
        } else if (direct_place) {
            rv->pointee = tinfo.type;
            rv->origin = (OcRefOrigin){
                .is_local = true,
                .scope_depth = tinfo.lvalue_root->scope_depth,
                .local = tinfo.lvalue_root,
                .field_name = tinfo.lvalue_field,
                .has_field = tinfo.has_lvalue_field
            };
        } else {
            rv->pointee = tinfo.type;
            rv->origin = tinfo.origin;
        }
        if (sk == OC_SELF_MUT_REF && tinfo.type != NULL && !oc_type_is_error(tinfo.type)) {
            rv->is_target = true;
            if (direct_place) {
                rv->place = tinfo.lvalue_root;
            } else {
                rv->base = (base != NULL && base_is_ref) ? base : NULL;
                rv->target_origin = base != NULL ? ctx->fn.flow.vars[base->local_id].origin : tinfo.origin;
                rv->targets = OC_ARENA_NEW(&ctx->env->res->arena, OcLeafSet);
                OC_ASSERT(rv->targets != NULL);
                memset(rv->targets, 0, sizeof(*rv->targets));
                if (tinfo.type->kind == OC_TY_DYN_PTR) {
                    collect_dyn_leaves(ctx, rv->targets, tinfo.type->as.ptr.elem);
                } else {
                    collect_leaves(ctx, rv->targets, recv_is_ptr ? tinfo.type->as.ptr.elem : tinfo.type, true, 0u);
                }
            }
        }

        for (size_t i = 0; i < argc; i++) {
            const OcExpr *arg = expr->as.call.args[i];
            OcExprInfo ai = safety_check_rvalue(ctx, arg);
            const OcType *pt = i < pc ? fty->as.fn_type.params[i] : NULL;
            oc_sema_record_arg_borrow_if_any(ctx, &ai, pt, arg->span, &call_borrows, &arg_loans);
            OcCallVal *av = &vals[nvals++];
            av->ty = pt != NULL ? pt : ai.type;
            av->origin = ai.origin;
            av->span = arg->span;
            if (pt != NULL && type_has_safe_mut_ref(pt, 0u)) {
                safety_check_mut_arg_use(ctx, arg, arg->span);
                bool a_is_ref = false, a_has_field = false;
                OcStr a_field;
                const OcSymbol *ab = place_base(ctx, arg, &a_is_ref, &a_has_field, &a_field);
                av->is_target = true;
                av->base = a_is_ref ? ab : NULL;
                av->target_origin = ai.origin;
                av->targets = OC_ARENA_NEW(&ctx->env->res->arena, OcLeafSet);
                OC_ASSERT(av->targets != NULL);
                memset(av->targets, 0, sizeof(*av->targets));
                collect_mut_targets(ctx, av->targets, pt, 0u);
            }
        }
        oc_sema_check_call_arg_aliasing(ctx, call_borrows.items, call_borrows.count);
        /* `self.items.push_all(self.items.as_slice())`: an argument points into memory the
         * receiver, reached through pointer `base`, owns */
        if (sk == OC_SELF_MUT_REF && !direct_place && !recv_is_ptr && base != NULL && base_is_ref &&
            ctx->fn.unsafe_depth == 0u) {
            bool reported = false;
            for (size_t i = 1; i < nvals && !reported; i++) {
                for (const OcLoan *l = vals[i].origin.loans; l != NULL; l = l->next) {
                    if (!l->is_deref || !l->is_owned || l->root_id != base->local_id) continue;
                    if (base_has_field && l->has_field && !oc_str_eq(base_field, l->field)) continue;
                    oc_sema_error(ctx, vals[i].span,
                                  "cannot mutate through '" OC_STR_FMT "' while this argument borrows from it",
                                  OC_STR_ARG(base->name));
                    oc_sema_note(ctx, target->span, "mutable use of '" OC_STR_FMT "' in the same call",
                                 OC_STR_ARG(base->name));
                    reported = true;
                    break;
                }
            }
        }
        safety_check_call_stores(ctx, vals, nvals);

        OcType *ret = fty->as.fn_type.ret_type;
        if (ret != NULL && ret->kind == OC_TY_NORETURN) {
            ctx->fn.flow.terminated = true;
        }
        info = safety_call_result_info(ret != NULL ? ret : res_ty, arg_loans);
        if (ret != NULL && oc_type_can_hold_ref(ret)) {
            const OcLoan *rl = oc_value_loans(ctx, tinfo.origin, tinfo.type, target->span);
            /* Through a pointer, the result is a reborrow of it (`p.items.as_slice()`) */
            if (base != NULL && base_is_ref && !direct_place) {
                rl = oc_loans_add_deref(ctx, rl, base, false, base_has_field, base_field, target->span);
            }
            /* Through a pointer receiver (`p.method()` with `p: *T` / `*dyn I`) the result
             * borrows what `p` points to, which `p`'s own loans already describe; the local
             * holding the pointer is not borrowed */
            if (sk != OC_SELF_TAKE && !recv_is_ptr &&
                tinfo.lvalue_root != NULL && tinfo.lvalue_root->local_id != UINT32_MAX) {
                bool mut_loan = (sk == OC_SELF_MUT_REF);
                rl = oc_loans_add(ctx, rl, tinfo.lvalue_root, mut_loan, true,
                                  tinfo.has_lvalue_field, tinfo.lvalue_field, target->span);
            }
            info.origin.loans = oc_loans_merge(ctx, info.origin.loans, rl);
            info.origin.loans = oc_loans_mark_owned(ctx, info.origin.loans, ret, may_point_into_owned);
        }
        if (tinfo.lvalue_root != NULL && tinfo.lvalue_root->is_scoped_resource &&
            ret != NULL && oc_type_can_hold_ref(ret)) {
            info.origin = (OcRefOrigin){
                .is_local = true,
                .scope_depth = tinfo.lvalue_root->scope_depth,
                .local = tinfo.lvalue_root,
                .field_name = OC_STR_LIT(""),
                .has_field = false,
                .loans = info.origin.loans
            };
        }
        return info;
    }

    /* Free fn, static method, module fn, or indirect fn-pointer call */
    if (er->call_eval_callee) {
        (void)safety_check_expr(ctx, expr->as.call.callee, true);
    }
    for (size_t i = 0; i < argc; i++) {
        const OcExpr *arg = expr->as.call.args[i];
        OcExprInfo ai = safety_check_rvalue(ctx, arg);
        const OcType *pt = i < pc ? fty->as.fn_type.params[i] : NULL;
        oc_sema_record_arg_borrow_if_any(ctx, &ai, pt, arg->span, &call_borrows, &arg_loans);
        OcCallVal *av = &vals[nvals++];
        av->ty = pt != NULL ? pt : ai.type;
        av->origin = ai.origin;
        av->span = arg->span;
        if (pt != NULL && type_has_safe_mut_ref(pt, 0u) && !fty->as.fn_type.is_c_abi) {
            safety_check_mut_arg_use(ctx, arg, arg->span);
            bool a_is_ref = false, a_has_field = false;
            OcStr a_field;
            const OcSymbol *ab = place_base(ctx, arg, &a_is_ref, &a_has_field, &a_field);
            av->is_target = true;
            av->base = a_is_ref ? ab : NULL;
            av->target_origin = ai.origin;
            av->targets = OC_ARENA_NEW(&ctx->env->res->arena, OcLeafSet);
            OC_ASSERT(av->targets != NULL);
            memset(av->targets, 0, sizeof(*av->targets));
            collect_mut_targets(ctx, av->targets, pt, 0u);
        }
    }
    oc_sema_check_call_arg_aliasing(ctx, call_borrows.items, call_borrows.count);
    if (!fty->as.fn_type.is_c_abi) safety_check_call_stores(ctx, vals, nvals);

    OcType *ret = fty->as.fn_type.ret_type;
    if (ret != NULL && ret->kind == OC_TY_NORETURN) {
        ctx->fn.flow.terminated = true;
    }
    /* What a C function returns is not tracked: the compiler cannot see what it keeps of its
     * arguments, and the result is a raw value that only `unsafe` code can use */
    if (fty->as.fn_type.is_c_abi) arg_loans = NULL;
    info = safety_call_result_info(ret != NULL ? ret : res_ty, arg_loans);
    if (ret != NULL && oc_type_can_hold_ref(ret)) {
        info.origin.loans = oc_loans_mark_owned(ctx, info.origin.loans, ret, may_point_into_owned);
    }
    return info;
}

static OcExprInfo safety_check_expr(OcSemaCtx *ctx, const OcExpr *expr, bool check_init) {
    OcTypeTable *tt = &ctx->env->res->types;
    if (expr == NULL) return oc_sema_make_expr_info(tt->ty_error);

    const OcExprRes *er = oc_sema_expr_res(ctx->env->res, expr);
    OcType *ty = (er != NULL && er->type != NULL) ? (OcType *)er->type : tt->ty_error;
    OcExprInfo info = oc_sema_make_expr_info(ty);
    if (er != NULL) info.sym = er->sym;

    switch (expr->kind) {
        case OC_EXPR_INT_LIT:
        case OC_EXPR_FLOAT_LIT:
        case OC_EXPR_CHAR_LIT:
        case OC_EXPR_STRING_LIT:
        case OC_EXPR_BOOL_LIT:
        case OC_EXPR_NULL_LIT:
        case OC_EXPR_SIZEOF:
        case OC_EXPR_ALIGNOF:
            break;

        case OC_EXPR_UNREACHABLE:
            ctx->fn.flow.terminated = true;
            break;

        case OC_EXPR_SELF: {
            const OcSymbol *ss = ctx->fn.self_sym;
            if (ss != NULL) {
                if (check_init && ss->local_id != UINT32_MAX && ss->local_id < ctx->fn.flow.count) {
                    const OcLocalFlow *lf = &ctx->fn.flow.vars[ss->local_id];
                    if (lf->moved == OC_MOVE_MOVED) {
                        oc_sema_error(ctx, expr->span, "use of moved value 'self'");
                        oc_sema_note(ctx, lf->move_span, "value moved here");
                    } else if (lf->moved == OC_MOVE_MAYBE) {
                        oc_sema_error(ctx, expr->span, "use of possibly moved value 'self'");
                        oc_sema_note(ctx, lf->move_span, "value may have been moved here");
                    }
                }
                info.sym = ss;
                info.is_lvalue = true;
                info.is_mut_lvalue = ss->is_mut;
                info.lvalue_root = ss;
                info.lvalue_through_deref = (ss->self_kind == OC_SELF_REF || ss->self_kind == OC_SELF_MUT_REF);
                if (info.lvalue_through_deref && ss->local_id != UINT32_MAX && ss->local_id < ctx->fn.flow.count) {
                    info.origin = ctx->fn.flow.vars[ss->local_id].origin;
                    info.origin.loans = oc_loans_add_deref(ctx, info.origin.loans, ss, false, false,
                                                           OC_STR_LIT(""), expr->span);
                }
            }
            break;
        }

        case OC_EXPR_IDENT: {
            const OcSymbol *sym = er != NULL ? er->sym : NULL;
            if (sym != NULL && sym->local_id == UINT32_MAX && mark_static_place(sym, &info)) {
                break;
            }
            if (sym != NULL && sym->kind == OC_SYM_VAR) {
                info.is_lvalue = true;
                info.is_mut_lvalue = sym->is_mut;
                info.lvalue_root = sym;
                if (sym->local_id != UINT32_MAX && sym->local_id < ctx->fn.flow.count) {
                    const OcLocalFlow *lf = &ctx->fn.flow.vars[sym->local_id];
                    if (check_init) {
                        if (lf->moved == OC_MOVE_MOVED) {
                            oc_sema_error(ctx, expr->span, "use of moved value '" OC_STR_FMT "'",
                                          OC_STR_ARG(sym->name));
                            oc_sema_note(ctx, lf->move_span, "value moved here");
                        } else if (lf->moved == OC_MOVE_MAYBE) {
                            oc_sema_error(ctx, expr->span, "use of possibly moved value '" OC_STR_FMT "'",
                                          OC_STR_ARG(sym->name));
                            oc_sema_note(ctx, lf->move_span, "value may have been moved here");
                        } else if (lf->init == OC_INIT_UNINIT) {
                            oc_sema_error(ctx, expr->span, "use of uninitialized variable '" OC_STR_FMT "'",
                                          OC_STR_ARG(sym->name));
                            oc_sema_note(ctx, sym->span, "'" OC_STR_FMT "' was declared without an initializer here",
                                         OC_STR_ARG(sym->name));
                        } else if (lf->init == OC_INIT_MAYBE) {
                            oc_sema_error(ctx, expr->span, "use of possibly uninitialized variable '" OC_STR_FMT "'",
                                          OC_STR_ARG(sym->name));
                            oc_sema_note(ctx, sym->span, "'" OC_STR_FMT "' is not initialized on all control-flow paths",
                                         OC_STR_ARG(sym->name));
                        }
                    }
                    info.origin = lf->origin;
                    /* What is read through a pointer local is derived from it */
                    if (oc_sema_is_ref_local(sym)) {
                        info.origin.loans = oc_loans_add_deref(ctx, info.origin.loans, sym, false, false,
                                                               OC_STR_LIT(""), expr->span);
                    }
                }
            }
            break;
        }

        case OC_EXPR_GROUP:
            info = safety_check_expr(ctx, expr->as.group.inner, check_init);
            break;

        case OC_EXPR_UNARY: {
            OcUnaryOp op = expr->as.unary.op;
            const OcExpr *operand = expr->as.unary.operand;
            if (op == OC_UNARY_NEG && operand != NULL && operand->kind == OC_EXPR_INT_LIT) {
                break;
            }
            if (op == OC_UNARY_ADDR || op == OC_UNARY_ADDR_MUT) {
                bool is_mut = (op == OC_UNARY_ADDR_MUT);
                OcExprInfo oi = safety_check_expr(ctx, operand, true);
                if (oi.type != NULL && !oc_type_is_error(oi.type) && oi.is_lvalue) {
                    const OcExpr *op_u = oc_sema_unwrap_group(operand);
                    if (op_u != NULL && op_u->kind == OC_EXPR_SELF) {
                        (void)oc_sema_check_self_no_moved_fields(ctx, operand->span);
                    }
                    if (!is_mut || oi.is_mut_lvalue) {
                        if (oi.lvalue_root != NULL && !oi.lvalue_through_deref &&
                            oi.lvalue_root->local_id != UINT32_MAX) {
                            oc_sema_check_borrow(ctx, oi.lvalue_root, oi.has_lvalue_field,
                                                 oi.lvalue_field, is_mut, expr->span);
                            info.origin = (OcRefOrigin){
                                .is_local = true,
                                .scope_depth = oi.lvalue_root->scope_depth,
                                .local = oi.lvalue_root,
                                .field_name = oi.lvalue_field,
                                .has_field = oi.has_lvalue_field
                            };
                        } else {
                            info.origin = oi.origin;
                        }
                    }
                }
                break;
            }
            if (op == OC_UNARY_TRY) {
                OcExprInfo oi = safety_check_rvalue(ctx, operand);
                if (oi.type != NULL && !oc_type_is_error(oi.type) && oi.type->kind == OC_TY_ERROR_UNION) {
                    oc_sema_check_try_exit_ownership(ctx, expr->span);
                    info.origin = oi.origin;
                }
                break;
            }
            (void)safety_check_rvalue(ctx, operand);
            break;
        }

        case OC_EXPR_BINARY: {
            OcBinaryOp op = expr->as.binary.op;
            if (op == OC_BIN_LOG_AND || op == OC_BIN_LOG_OR) {
                bool is_and = (op == OC_BIN_LOG_AND);
                (void)safety_check_rvalue(ctx, expr->as.binary.lhs);
                OcNarrowList lhs_t = { 0 }, lhs_f = { 0 };
                oc_sema_extract_null_facts(ctx->env->res, expr->as.binary.lhs, &lhs_t, &lhs_f);

                OcFlowState saved, after_rhs;
                oc_flow_init(&saved);
                oc_flow_init(&after_rhs);
                oc_flow_copy(&saved, &ctx->fn.flow);
                oc_sema_apply_safety_null_facts(ctx, is_and ? &lhs_t : &lhs_f);

                (void)safety_check_rvalue(ctx, expr->as.binary.rhs);
                oc_flow_copy(&after_rhs, &ctx->fn.flow);
                oc_flow_merge_moves_into(&ctx->fn.flow, &saved, &after_rhs);
                oc_flow_free(&after_rhs);
                oc_flow_free(&saved);
                oc_narrow_list_free(&lhs_t);
                oc_narrow_list_free(&lhs_f);
                break;
            }

            const OcExpr *lhs_u = oc_sema_unwrap_group(expr->as.binary.lhs);
            const OcExpr *rhs_u = oc_sema_unwrap_group(expr->as.binary.rhs);
            bool is_null_cmp = (op == OC_BIN_EQ || op == OC_BIN_NEQ) && lhs_u != NULL && rhs_u != NULL &&
                               ((lhs_u->kind == OC_EXPR_NULL_LIT) != (rhs_u->kind == OC_EXPR_NULL_LIT));
            if (is_null_cmp) {
                (void)safety_check_expr(ctx, expr->as.binary.lhs, true);
                (void)safety_check_expr(ctx, expr->as.binary.rhs, true);
                break;
            }

            if (er != NULL && er->op_call != NULL) {
                OcExprInfo li = safety_check_expr(ctx, expr->as.binary.lhs, true);
                OcExprInfo ri = safety_check_expr(ctx, expr->as.binary.rhs, true);
                const OcExpr *operands[2] = { expr->as.binary.lhs, expr->as.binary.rhs };
                const OcExprInfo *infos[2] = { &li, &ri };
                for (size_t i = 0; i < 2u; i++) {
                    const OcExprInfo *oi = infos[i];
                    if (oi->type != NULL && !oc_type_is_error(oi->type) &&
                        !oi->is_lvalue && oc_type_is_owning(oi->type)) {
                        oc_sema_error(ctx, operands[i]->span,
                                      "cannot compare a temporary owning value of type '%s'; bind it to a variable first",
                                      oc_type_to_cstr(&ctx->env->res->arena, oi->type));
                    }
                    if (oi->is_lvalue && oi->lvalue_root != NULL &&
                        oi->lvalue_root->local_id != UINT32_MAX && !oi->lvalue_through_deref) {
                        oc_sema_check_borrow(ctx, oi->lvalue_root, oi->has_lvalue_field,
                                             oi->lvalue_field, false, operands[i]->span);
                    }
                }
                break;
            }

            OcExprInfo li = safety_check_rvalue(ctx, expr->as.binary.lhs);
            (void)safety_check_rvalue(ctx, expr->as.binary.rhs);
            if ((op == OC_BIN_ADD || op == OC_BIN_SUB) &&
                li.type != NULL && li.type->kind == OC_TY_MANY_PTR) {
                info.origin = li.origin;
            }
            break;
        }

        case OC_EXPR_CAST: {
            OcExprInfo oi = safety_check_rvalue(ctx, expr->as.cast_expr.expr);
            info.origin = (ty != NULL && oc_type_can_hold_ref(ty)) ? oi.origin : oc_origin_none();
            break;
        }

        case OC_EXPR_FIELD: {
            const OcExprRes *tr = oc_sema_expr_res(ctx->env->res, expr->as.field.target);
            if (tr != NULL && tr->sym != NULL &&
                (tr->sym->kind == OC_SYM_IMPORT || tr->sym->kind == OC_SYM_TYPE)) {
                if (tr->sym->kind == OC_SYM_IMPORT && er != NULL) mark_static_place(er->sym, &info);
                break;
            }
            OcExprInfo tinfo = safety_check_expr(ctx, expr->as.field.target, true);
            if (tinfo.type == NULL || oc_type_is_error(tinfo.type)) break;

            if (er != NULL && er->is_struct_field) {
                const OcType *base_ty = tinfo.type->kind == OC_TY_PTR ? tinfo.type->as.ptr.elem : tinfo.type;
                bool through_deref = er->field_through_deref;
                bool is_lvalue = through_deref ? true : tinfo.is_lvalue;
                bool is_mut_lvalue = tinfo.type->kind == OC_TY_PTR
                    ? tinfo.type->as.ptr.is_mut
                    : tinfo.is_mut_lvalue;

                if (!tinfo.is_lvalue && tinfo.type->kind != OC_TY_PTR && oc_type_is_owning(base_ty)) {
                    oc_sema_error(ctx, expr->span,
                                  "accessing field '" OC_STR_FMT "' of temporary owning value of type '%s' would leak it; bind it to a variable first",
                                  OC_STR_ARG(expr->as.field.field.name),
                                  oc_type_to_cstr(&ctx->env->res->arena, base_ty));
                }

                const OcExpr *ft_u = oc_sema_unwrap_group(expr->as.field.target);
                if (ft_u != NULL && ft_u->kind == OC_EXPR_SELF && ctx->fn.self_sym != NULL &&
                    ctx->fn.self_sym->self_kind == OC_SELF_TAKE &&
                    base_ty->kind == OC_TY_STRUCT && ctx->fn.owner_struct == base_ty->as.struct_info) {
                    size_t fidx = oc_sema_find_struct_field_idx(ctx->fn.owner_struct, expr->as.field.field.name);
                    if (fidx != SIZE_MAX && fidx < ctx->fn.flow.self_field_count) {
                        const OcSelfFieldFlow *sf = &ctx->fn.flow.self_fields[fidx];
                        if (sf->moved == OC_MOVE_MOVED) {
                            oc_sema_error(ctx, expr->span, "use of moved field 'self." OC_STR_FMT "'",
                                          OC_STR_ARG(expr->as.field.field.name));
                            oc_sema_note(ctx, sf->move_span, "field moved here");
                        } else if (sf->moved == OC_MOVE_MAYBE) {
                            oc_sema_error(ctx, expr->span, "use of possibly moved field 'self." OC_STR_FMT "'",
                                          OC_STR_ARG(expr->as.field.field.name));
                            oc_sema_note(ctx, sf->move_span, "field may have been moved here");
                        }
                    }
                }

                info.is_lvalue = is_lvalue;
                info.is_mut_lvalue = is_mut_lvalue;
                info.lvalue_root = tinfo.lvalue_root;
                info.lvalue_through_deref = through_deref;
                if (!through_deref && !tinfo.has_lvalue_field) {
                    info.has_lvalue_field = true;
                    info.lvalue_field = expr->as.field.field.name;
                } else {
                    info.has_lvalue_field = tinfo.has_lvalue_field;
                    info.lvalue_field = tinfo.lvalue_field;
                }
                info.origin = (ty != NULL && oc_type_can_hold_ref(ty)) ? tinfo.origin : oc_origin_none();
                if (through_deref && ft_u != NULL && (ft_u->kind == OC_EXPR_IDENT || ft_u->kind == OC_EXPR_SELF) &&
                    tinfo.sym != NULL && oc_sema_is_ref_local(tinfo.sym)) {
                    info.origin.loans = oc_loans_set_deref_field(ctx, info.origin.loans, tinfo.sym->local_id,
                                                                 expr->as.field.field.name);
                }
                if (through_deref && ty != NULL && oc_type_can_hold_ref(ty)) {
                    info.origin.loans = oc_loans_mark_owned(ctx, info.origin.loans, ty, may_point_into_owned);
                }
            } else if (tinfo.type->kind == OC_TY_SLICE &&
                       oc_str_eq_cstr(expr->as.field.field.name, "ptr")) {
                info.origin = tinfo.origin;
            }
            break;
        }

        case OC_EXPR_INDEX: {
            OcExprInfo ti = safety_check_expr(ctx, expr->as.index.target, true);
            if (expr->as.index.index != NULL && expr->as.index.index->kind == OC_EXPR_RANGE) {
                const OcExpr *rng = expr->as.index.index;
                if (rng->as.range.start != NULL) (void)safety_check_rvalue(ctx, rng->as.range.start);
                if (rng->as.range.end != NULL) (void)safety_check_rvalue(ctx, rng->as.range.end);
                if (ti.type == NULL || oc_type_is_error(ti.type)) break;

                if (ti.type->kind == OC_TY_ARRAY) {
                    if (!ti.is_lvalue && oc_type_is_owning(ti.type)) {
                        oc_sema_error(ctx, expr->as.index.target->span,
                                      "slicing a temporary owning array of type '%s' would leak its elements; bind it to a variable first",
                                      oc_type_to_cstr(&ctx->env->res->arena, ti.type));
                    }
                    if (ti.lvalue_root != NULL && !ti.lvalue_through_deref &&
                        ti.lvalue_root->local_id != UINT32_MAX) {
                        info.origin = (OcRefOrigin){
                            .is_local = true,
                            .scope_depth = ti.lvalue_root->scope_depth,
                            .local = ti.lvalue_root,
                            .field_name = ti.lvalue_field,
                            .has_field = ti.has_lvalue_field
                        };
                    } else {
                        info.origin = ti.origin;
                        if (!ti.is_lvalue) {
                            info.origin.is_temp = true;
                            info.origin.temp_span = expr->as.index.target->span;
                        }
                    }
                } else {
                    info.origin = ti.origin;
                }
                break;
            }

            (void)safety_check_rvalue(ctx, expr->as.index.index);
            if (ti.type == NULL || oc_type_is_error(ti.type)) break;

            if (ti.type->kind == OC_TY_ARRAY) {
                if (!ti.is_lvalue && oc_type_is_owning(ti.type)) {
                    oc_sema_error(ctx, expr->as.index.target->span,
                                  "indexing a temporary owning array of type '%s' would leak its elements; bind it to a variable first",
                                  oc_type_to_cstr(&ctx->env->res->arena, ti.type));
                }
                info.is_lvalue = ti.is_lvalue;
                info.is_mut_lvalue = ti.is_mut_lvalue;
                info.lvalue_root = ti.lvalue_root;
                info.lvalue_through_deref = ti.lvalue_through_deref;
                info.origin = (ty != NULL && oc_type_can_hold_ref(ty)) ? ti.origin : oc_origin_none();
            } else if (ti.type->kind == OC_TY_SLICE) {
                info.is_lvalue = true;
                info.is_mut_lvalue = ti.type->as.ptr.is_mut;
                info.lvalue_root = ti.lvalue_root;
                info.lvalue_through_deref = true;
                info.origin = (ty != NULL && oc_type_can_hold_ref(ty)) ? ti.origin : oc_origin_none();
            } else if (ti.type->kind == OC_TY_MANY_PTR) {
                info.is_lvalue = true;
                info.is_mut_lvalue = ti.type->as.ptr.is_mut;
                info.lvalue_through_deref = true;
                info.origin = (ty != NULL && oc_type_can_hold_ref(ty)) ? ti.origin : oc_origin_none();
            }
            break;
        }

        case OC_EXPR_DEREF: {
            OcExprInfo ti = safety_check_rvalue(ctx, expr->as.deref.target);
            if (ti.type == NULL || oc_type_is_error(ti.type)) break;
            if (ti.type->kind == OC_TY_PTR || ti.type->kind == OC_TY_MANY_PTR) {
                info.is_lvalue = true;
                info.is_mut_lvalue = ti.type->as.ptr.is_mut;
                info.lvalue_root = ti.type->kind == OC_TY_PTR ? ti.lvalue_root : NULL;
                info.lvalue_through_deref = true;
                info.origin = (ty != NULL && oc_type_can_hold_ref(ty)) ? ti.origin : oc_origin_none();
            }
            break;
        }

        case OC_EXPR_CALL:
            info = safety_check_call(ctx, expr, er);
            break;

        case OC_EXPR_GENERIC_INST:
            break;

        case OC_EXPR_RANGE:
            if (expr->as.range.start != NULL) (void)safety_check_rvalue(ctx, expr->as.range.start);
            if (expr->as.range.end != NULL) (void)safety_check_rvalue(ctx, expr->as.range.end);
            break;

        case OC_EXPR_TUPLE:
        case OC_EXPR_ARRAY_LIT: {
            OcRefOrigin merged = oc_origin_none();
            for (size_t i = 0; i < expr->as.array_lit.elem_count; i++) {
                OcExprInfo ei = safety_check_rvalue(ctx, expr->as.array_lit.elems[i]);
                merged = oc_origin_merge(ctx, merged, ei.origin);
            }
            info.origin = merged;
            break;
        }

        case OC_EXPR_ARRAY_REPEAT: {
            OcExprInfo vi = safety_check_rvalue(ctx, expr->as.array_repeat.value);
            info.origin = vi.origin;
            break;
        }

        case OC_EXPR_STRUCT_LIT: {
            OcRefOrigin merged = oc_origin_none();
            for (size_t i = 0; i < expr->as.struct_lit.field_count; i++) {
                OcExprInfo vi = safety_check_rvalue(ctx, expr->as.struct_lit.fields[i].value);
                merged = oc_origin_merge(ctx, merged, vi.origin);
            }
            info.origin = merged;
            break;
        }

        case OC_EXPR_ORELSE: {
            OcExprInfo li = safety_check_rvalue(ctx, expr->as.orelse_expr.lhs);
            if (li.type == NULL || oc_type_is_error(li.type) || li.type->kind != OC_TY_OPTIONAL) break;

            OcFlowState ok_flow, merged;
            oc_flow_init(&ok_flow);
            oc_flow_init(&merged);
            oc_flow_copy(&ok_flow, &ctx->fn.flow);

            OcExprInfo ri = safety_check_rvalue(ctx, expr->as.orelse_expr.fallback);

            oc_flow_merge(ctx, &merged, &ok_flow, &ctx->fn.flow);
            oc_flow_copy(&ctx->fn.flow, &merged);
            oc_flow_free(&ok_flow);
            oc_flow_free(&merged);

            info.origin = oc_origin_merge(ctx, li.origin, ri.origin);
            break;
        }

        case OC_EXPR_CATCH: {
            OcExprInfo li = safety_check_rvalue(ctx, expr->as.catch_expr.lhs);
            if (li.type == NULL || oc_type_is_error(li.type) || li.type->kind != OC_TY_ERROR_UNION) break;
            const OcType *ok_ty = li.type->as.error_union.ok_type;
            uint32_t cdepth = er != NULL ? er->catch_scope_depth : ctx->fn.scope_depth + 1u;

            OcFlowState ok_flow, merged;
            oc_flow_init(&ok_flow);
            oc_flow_init(&merged);
            oc_flow_copy(&ok_flow, &ctx->fn.flow);

            if (er != NULL && er->catch_err_sym != NULL) {
                safety_activate_local(ctx, er->catch_err_sym, OC_INIT_INIT, oc_origin_none(),
                                      expr->as.catch_expr.err_binding.span, false);
            }

            OcRefOrigin origin = li.origin;
            if (expr->as.catch_expr.handler_block != NULL) {
                if (ok_ty->kind == OC_TY_VOID) {
                    safety_check_block_stmts(ctx, expr->as.catch_expr.handler_block, NULL);
                } else {
                    OcSafeYield sy = { .scope_depth = cdepth > 0 ? cdepth - 1u : 0u,
                                       .merged_origin = oc_origin_none(), .has_origin = false };
                    safety_check_block_stmts(ctx, expr->as.catch_expr.handler_block, &sy);
                    if (sy.has_origin) origin = oc_origin_merge(ctx, origin, sy.merged_origin);
                }
                oc_sema_check_scope_exit(ctx, cdepth, expr->as.catch_expr.handler_block->span);
                oc_flow_release_scope_borrows(ctx, cdepth);
            } else if (expr->as.catch_expr.handler_expr != NULL) {
                OcExprInfo hi = safety_check_rvalue(ctx, expr->as.catch_expr.handler_expr);
                origin = oc_origin_merge(ctx, origin, hi.origin);
                oc_sema_check_scope_exit(ctx, cdepth, expr->as.catch_expr.handler_expr->span);
                oc_flow_release_scope_borrows(ctx, cdepth);
            }

            oc_flow_merge(ctx, &merged, &ok_flow, &ctx->fn.flow);
            oc_flow_copy(&ctx->fn.flow, &merged);
            oc_flow_free(&ok_flow);
            oc_flow_free(&merged);
            info.origin = origin;
            break;
        }

        case OC_EXPR_COMPTIME:
            (void)safety_check_rvalue(ctx, expr->as.comptime_expr.expr);
            break;

        case OC_EXPR_BUILTIN:
            if (oc_str_eq_cstr(expr->as.builtin.name.name, "panic") ||
                oc_str_eq_cstr(expr->as.builtin.name.name, "trap")) {
                ctx->fn.flow.terminated = true;
            }
            if (oc_sema_is_runtime_builtin(expr->as.builtin.name.name)) {
                for (size_t i = 0; i < expr->as.builtin.arg_count; i++) {
                    (void)safety_check_rvalue(ctx, expr->as.builtin.args[i]);
                }
            }
            break;

        case OC_EXPR_STMT: {
            const OcStmtRes *sr = oc_sema_stmt_res(ctx->env->res, expr->as.stmt_expr.stmt);
            uint32_t enclosing_depth = (sr != NULL && sr->scope_depth > 0u)
                ? (sr->scope_depth - 1u)
                : ctx->fn.scope_depth;
            OcSafeYield sy = { .scope_depth = enclosing_depth,
                               .merged_origin = oc_origin_none(), .has_origin = false };
            safety_check_stmt(ctx, expr->as.stmt_expr.stmt, &sy);
            if (sy.has_origin) info.origin = sy.merged_origin;
            break;
        }
    }

    safety_apply_coerce_origin(ctx, expr, er, &info);
    return info;
}

static OcExprInfo safety_check_rvalue(OcSemaCtx *ctx, const OcExpr *expr) {
    OcExprInfo info = safety_check_expr(ctx, expr, true);
    if (info.type != NULL && !oc_type_is_error(info.type) && oc_type_is_owning(info.type) &&
        !(info.sym != NULL && info.sym->is_generic)) {
        oc_sema_consume_value(ctx, expr, &info);
    }
    return info;
}

/* --- Statement Safety Checking --- */

static void safety_check_scoped_block(OcSemaCtx *ctx, const OcStmt *block, OcSafeYield *sy) {
    if (block == NULL || block->kind != OC_STMT_BLOCK) return;
    const OcStmtRes *sr = oc_sema_stmt_res(ctx->env->res, block);
    uint32_t my_depth = sr != NULL ? sr->scope_depth : ctx->fn.scope_depth + 1u;
    safety_check_block_stmts(ctx, block, sy);
    if (!ctx->fn.flow.terminated) {
        oc_sema_check_scope_exit_ownership(ctx, my_depth, OC_EXIT_SCOPE, block->span, false, false);
    }
    oc_flow_release_scope_borrows(ctx, my_depth);
}

static void safety_check_value_stmt(OcSemaCtx *ctx, const OcStmt *stmt, OcSafeYield *sy) {
    if (stmt == NULL) return;
    switch (stmt->kind) {
        case OC_STMT_EXPR:
            safety_yield_expr(ctx, sy, stmt->as.expr_stmt.expr);
            return;
        case OC_STMT_BLOCK:
        case OC_STMT_IF:
        case OC_STMT_MATCH:
        case OC_STMT_LOOP:
        case OC_STMT_UNSAFE:
            safety_check_stmt(ctx, stmt, sy);
            return;
        default:
            safety_check_stmt(ctx, stmt, NULL);
            return;
    }
}

static void safety_check_block_stmts(OcSemaCtx *ctx, const OcStmt *blk, OcSafeYield *sy) {
    if (blk == NULL || blk->kind != OC_STMT_BLOCK) return;
    size_t n = blk->as.block.stmt_count;
    for (size_t i = 0; i < n; i++) {
        const OcStmt *s = blk->as.block.stmts[i];
        if (sy != NULL && i + 1u == n) {
            safety_check_value_stmt(ctx, s, sy);
        } else {
            safety_check_stmt(ctx, s, NULL);
        }
    }
}

static void safety_check_binding(OcSemaCtx *ctx, const OcStmt *stmt) {
    OcIdent name = stmt->as.binding.name;
    bool is_discard = oc_str_eq_cstr(name.name, "_");
    bool is_const = (stmt->kind == OC_STMT_CONST);
    bool has_init = (stmt->as.binding.init != NULL);

    OcExprInfo init_info;
    memset(&init_info, 0, sizeof(init_info));
    if (has_init) {
        init_info = safety_check_rvalue(ctx, stmt->as.binding.init);
    }

    if (is_discard) {
        if (has_init && init_info.type != NULL && !oc_type_is_error(init_info.type) &&
            oc_type_is_owning(init_info.type)) {
            oc_sema_error(ctx, stmt->as.binding.init->span,
                          "cannot discard owning value of type '%s' with '_'",
                          oc_type_to_cstr(&ctx->env->res->arena, init_info.type));
            oc_sema_note(ctx, stmt->span, "bind it to a variable and consume or '.deinit()' it");
        }
        return;
    }
    if (is_const) return;

    const OcStmtRes *sr = oc_sema_stmt_res(ctx->env->res, stmt);
    const OcSymbol *sym = sr != NULL ? sr->binding_sym : NULL;
    const OcType *final_ty = (sr != NULL && sr->type != NULL) ? sr->type : NULL;
    if (sym == NULL || final_ty == NULL) return;

    if (has_init) {
        const OcExpr *init_unw = oc_sema_unwrap_group(stmt->as.binding.init);
        bool init_is_ref_var = (init_unw != NULL && init_unw->kind == OC_EXPR_IDENT);
        bool final_is_mut_ref = (final_ty->kind == OC_TY_PTR || final_ty->kind == OC_TY_SLICE ||
                                 final_ty->kind == OC_TY_DYN_PTR) &&
                                final_ty->as.ptr.is_mut;
        if (init_is_ref_var && final_is_mut_ref && init_info.origin.is_local) {
            oc_sema_check_borrow(ctx, init_info.origin.local, init_info.origin.has_field,
                                 init_info.origin.field_name, true, stmt->as.binding.init->span);
        }
        bool is_null_init = (final_ty->kind == OC_TY_OPTIONAL) &&
                            init_info.type != NULL && !oc_type_is_error(init_info.type) &&
                            (init_info.type->kind == OC_TY_NULL ||
                             (init_unw != NULL && init_unw->kind == OC_EXPR_NULL_LIT));
        safety_activate_local(ctx, sym, OC_INIT_INIT, init_info.origin, stmt->span, is_null_init);
        if (sym->local_id != UINT32_MAX) {
            oc_sema_record_local_borrow(ctx, sym->local_id, final_ty, init_info.origin, stmt->span);
        }
    } else {
        safety_activate_local(ctx, sym, OC_INIT_UNINIT, oc_origin_none(), stmt->span, false);
    }
}

static void safety_check_assign(OcSemaCtx *ctx, const OcStmt *stmt) {
    OcAssignOp op = stmt->as.assign.op;
    const OcExpr *lhs = stmt->as.assign.lhs;
    const OcExpr *rhs = stmt->as.assign.rhs;
    const OcExpr *lhs_unwrapped = oc_sema_unwrap_group(lhs);
    bool is_bare_ident_plain_eq = (op == OC_ASSIGN_EQ && lhs_unwrapped != NULL &&
                                   lhs_unwrapped->kind == OC_EXPR_IDENT);

    if (is_bare_ident_plain_eq && oc_str_eq_cstr(lhs_unwrapped->as.ident.name, "_")) {
        OcExprInfo ri = safety_check_rvalue(ctx, rhs);
        if (ri.type != NULL && !oc_type_is_error(ri.type) && oc_type_is_owning(ri.type)) {
            oc_sema_error(ctx, rhs->span,
                          "cannot discard owning value of type '%s' with '_'",
                          oc_type_to_cstr(&ctx->env->res->arena, ri.type));
            oc_sema_note(ctx, stmt->span, "bind it to a variable and consume or '.deinit()' it");
        }
        return;
    }

    OcExprInfo li = is_bare_ident_plain_eq
        ? safety_check_expr(ctx, lhs, false)
        : safety_check_expr(ctx, lhs, true);
    OcType *expected_rhs = (is_bare_ident_plain_eq && li.sym != NULL && li.sym->type != NULL)
        ? li.sym->type
        : li.type;

    if (is_bare_ident_plain_eq && li.sym != NULL && li.sym->local_id != UINT32_MAX &&
        li.sym->local_id < ctx->fn.flow.count) {
        ctx->fn.flow.vars[li.sym->local_id].holds_borrow = false;
    }

    OcExprInfo ri = safety_check_rvalue(ctx, rhs);
    if (li.type == NULL || oc_type_is_error(li.type) || !li.is_lvalue || !li.is_mut_lvalue) {
        return;
    }

    if (!li.lvalue_through_deref && li.lvalue_root != NULL) {
        oc_sema_check_direct_mutation_while_borrowed(ctx, li.lvalue_root,
                                                     li.has_lvalue_field, li.lvalue_field, lhs->span);
    }

    if (op != OC_ASSIGN_EQ) {
        return;
    }

    uint32_t target_depth = li.lvalue_root != NULL ? li.lvalue_root->scope_depth : ctx->fn.scope_depth;
    oc_sema_check_escape_assign(ctx, target_depth, li.lvalue_root,
                                li.lvalue_through_deref, ri.origin, stmt->span);

    if (!is_bare_ident_plain_eq && !li.lvalue_through_deref && li.lvalue_root != NULL &&
        li.lvalue_root->local_id != UINT32_MAX && li.lvalue_root->local_id < ctx->fn.flow.count) {
        OcRefOrigin *ro = &ctx->fn.flow.vars[li.lvalue_root->local_id].origin;
        ro->loans = oc_loans_merge(ctx, ro->loans, oc_value_loans(ctx, ri.origin, expected_rhs, stmt->span));
    }

    if (is_bare_ident_plain_eq && li.sym != NULL && li.sym->local_id != UINT32_MAX &&
        li.sym->local_id < ctx->fn.flow.count) {
        uint32_t id = li.sym->local_id;
        OcLocalFlow *lf = &ctx->fn.flow.vars[id];
        if (expected_rhs != NULL && !oc_type_is_error(expected_rhs) && oc_type_is_owning(expected_rhs)) {
            if (li.sym->is_scoped_resource) {
                oc_sema_error(ctx, lhs->span,
                              "cannot reassign scoped resource '" OC_STR_FMT "' inside its 'with' block",
                              OC_STR_ARG(li.sym->name));
            } else if (lf->defer_consumed) {
                oc_sema_error(ctx, lhs->span,
                              "cannot reassign '" OC_STR_FMT "' because it is consumed by 'defer' at scope exit",
                              OC_STR_ARG(li.sym->name));
                oc_sema_note(ctx, lf->defer_span, "deferred consumption registered here");
            } else if (lf->may_hold_resource) {
                oc_sema_error(ctx, lhs->span,
                              "cannot overwrite %sunconsumed owning variable '" OC_STR_FMT "'",
                              lf->moved == OC_MOVE_MAYBE ? "possibly " : "",
                              OC_STR_ARG(li.sym->name));
                oc_sema_note(ctx, lhs->span,
                             "consume or deinit '" OC_STR_FMT "' before reassigning, or use 'mem.replace'",
                             OC_STR_ARG(li.sym->name));
            }
        }
        lf->init = OC_INIT_INIT;
        lf->moved = OC_MOVE_NONE;
        const OcExpr *rhs_unw = oc_sema_unwrap_group(rhs);
        bool is_null_rhs = (expected_rhs != NULL && expected_rhs->kind == OC_TY_OPTIONAL) &&
                           ((ri.type != NULL && ri.type->kind == OC_TY_NULL) ||
                            (rhs_unw != NULL && rhs_unw->kind == OC_EXPR_NULL_LIT));
        lf->known_null = is_null_rhs;
        lf->may_hold_resource = expected_rhs != NULL && !oc_type_is_error(expected_rhs) &&
                                oc_type_is_owning(expected_rhs) && !is_null_rhs;
        oc_flow_set_origin(ctx, id, ri.origin, stmt->span);
        oc_sema_record_local_borrow(ctx, id, expected_rhs, ri.origin, stmt->span);
    } else if (expected_rhs != NULL && !oc_type_is_error(expected_rhs) && oc_type_is_owning(expected_rhs)) {
        bool handled = false;
        if (lhs_unwrapped != NULL && lhs_unwrapped->kind == OC_EXPR_FIELD &&
            ctx->fn.self_sym != NULL && ctx->fn.self_sym->self_kind == OC_SELF_TAKE &&
            ctx->fn.owner_struct != NULL) {
            const OcExpr *ft = oc_sema_unwrap_group(lhs_unwrapped->as.field.target);
            if (ft != NULL && ft->kind == OC_EXPR_SELF) {
                size_t fidx = oc_sema_find_struct_field_idx(ctx->fn.owner_struct, lhs_unwrapped->as.field.field.name);
                if (fidx != SIZE_MAX && fidx < ctx->fn.flow.self_field_count &&
                    ctx->fn.flow.self_fields[fidx].moved == OC_MOVE_MOVED) {
                    ctx->fn.flow.self_fields[fidx].moved = OC_MOVE_NONE;
                    handled = true;
                }
            }
        }
        if (!handled && !(ctx->fn.unsafe_depth > 0u && li.lvalue_through_deref)) {
            oc_sema_error(ctx, lhs->span,
                          "cannot overwrite owning value of type '%s' without consuming the previous value",
                          oc_type_to_cstr(&ctx->env->res->arena, expected_rhs));
            oc_sema_note(ctx, lhs->span,
                         "use 'mem.replace' or 'mem.take' to swap out the previous owning value");
        }
    }
}

static void safety_check_return(OcSemaCtx *ctx, const OcStmt *stmt) {
    if (ctx->fn.defer_depth > 0u || !ctx->fn.in_fn || ctx->fn.ret_type == NULL) return;
    OcType *ret_ty = ctx->fn.ret_type;
    bool is_err_return = false;
    bool is_ambig_err_return = false;

    if (stmt->as.ret.value != NULL) {
        OcExprInfo vi = safety_check_rvalue(ctx, stmt->as.ret.value);
        if (ret_ty->kind == OC_TY_ERROR_UNION && vi.type != NULL && !oc_type_is_error(vi.type)) {
            if (vi.type->kind == OC_TY_ERROR_SET || vi.type->kind == OC_TY_ANY_ERROR) {
                is_err_return = true;
            } else if (vi.type->kind == OC_TY_ERROR_UNION) {
                is_ambig_err_return = true;
            }
        }
        if (ret_ty->kind != OC_TY_VOID) {
            oc_sema_check_escape_return(ctx, vi.origin, stmt->as.ret.value->span);
        }
    }

    oc_sema_check_scope_exit_ownership(ctx, ctx->fn.scope_depth, OC_EXIT_RETURN, stmt->span,
                                       is_err_return, is_ambig_err_return);
    ctx->fn.flow.terminated = true;
}

static void safety_check_if(OcSemaCtx *ctx, const OcStmt *stmt, OcSafeYield *sy) {
    const OcStmtRes *sr = oc_sema_stmt_res(ctx->env->res, stmt);

    if (stmt->as.if_stmt.is_if_let) {
        OcExprInfo ci = safety_check_rvalue(ctx, stmt->as.if_stmt.cond);
        OcFlowState base_flow, then_flow, else_flow;
        oc_flow_init(&base_flow);
        oc_flow_init(&then_flow);
        oc_flow_init(&else_flow);
        oc_flow_copy(&base_flow, &ctx->fn.flow);

        uint32_t block_depth = sr != NULL ? sr->scope_depth : ctx->fn.scope_depth + 1u;
        const OcSymbol *bsym = sr != NULL ? sr->binding_sym : NULL;
        if (bsym != NULL) {
            safety_activate_local(ctx, bsym, OC_INIT_INIT, ci.origin, stmt->span, false);
        } else if (oc_str_eq_cstr(stmt->as.if_stmt.binding_name.name, "_") &&
                   ci.type != NULL && !oc_type_is_error(ci.type) && ci.type->kind == OC_TY_OPTIONAL) {
            const OcType *unwrapped = ci.type->as.optional.inner;
            if (!oc_type_is_error(unwrapped) && oc_type_is_owning(unwrapped)) {
                oc_sema_error(ctx, stmt->as.if_stmt.binding_name.span,
                              "cannot discard owning value of type '%s' in 'if let _ = ...'",
                              oc_type_to_cstr(&ctx->env->res->arena, unwrapped));
            }
        }

        safety_check_block_stmts(ctx, stmt->as.if_stmt.then_block, sy);
        if (!ctx->fn.flow.terminated) {
            oc_sema_check_scope_exit_ownership(ctx, block_depth, OC_EXIT_SCOPE,
                                               stmt->as.if_stmt.then_block->span, false, false);
        }
        oc_flow_release_scope_borrows(ctx, block_depth);
        oc_flow_copy(&then_flow, &ctx->fn.flow);

        oc_flow_copy(&ctx->fn.flow, &base_flow);
        if (stmt->as.if_stmt.else_branch != NULL) {
            if (sy != NULL) safety_check_value_stmt(ctx, stmt->as.if_stmt.else_branch, sy);
            else safety_check_stmt(ctx, stmt->as.if_stmt.else_branch, NULL);
        }
        oc_flow_copy(&else_flow, &ctx->fn.flow);

        oc_flow_merge(ctx, &ctx->fn.flow, &then_flow, &else_flow);
        oc_flow_free(&base_flow);
        oc_flow_free(&then_flow);
        oc_flow_free(&else_flow);
        return;
    }

    (void)safety_check_rvalue(ctx, stmt->as.if_stmt.cond);
    OcNarrowList t_facts = { 0 }, f_facts = { 0 };
    oc_sema_extract_null_facts(ctx->env->res, stmt->as.if_stmt.cond, &t_facts, &f_facts);

    OcFlowState base_flow, then_flow, else_flow;
    oc_flow_init(&base_flow);
    oc_flow_init(&then_flow);
    oc_flow_init(&else_flow);
    oc_flow_copy(&base_flow, &ctx->fn.flow);

    oc_sema_apply_safety_null_facts(ctx, &t_facts);
    safety_check_scoped_block(ctx, stmt->as.if_stmt.then_block, sy);
    oc_flow_copy(&then_flow, &ctx->fn.flow);

    oc_flow_copy(&ctx->fn.flow, &base_flow);
    oc_sema_apply_safety_null_facts(ctx, &f_facts);
    if (stmt->as.if_stmt.else_branch != NULL) {
        if (sy != NULL) safety_check_value_stmt(ctx, stmt->as.if_stmt.else_branch, sy);
        else safety_check_stmt(ctx, stmt->as.if_stmt.else_branch, NULL);
    }
    oc_flow_copy(&else_flow, &ctx->fn.flow);

    oc_flow_merge(ctx, &ctx->fn.flow, &then_flow, &else_flow);
    oc_narrow_list_free(&t_facts);
    oc_narrow_list_free(&f_facts);
    oc_flow_free(&base_flow);
    oc_flow_free(&then_flow);
    oc_flow_free(&else_flow);
}

static void safety_check_while(OcSemaCtx *ctx, const OcStmt *stmt) {
    const OcStmtRes *sr = oc_sema_stmt_res(ctx->env->res, stmt);
    OcNarrowList t_facts = { 0 }, f_facts = { 0 };
    OcFlowState pre_cond_flow, base_flow, body_flow;
    oc_flow_init(&pre_cond_flow);
    oc_flow_init(&base_flow);
    oc_flow_init(&body_flow);
    oc_flow_copy(&pre_cond_flow, &ctx->fn.flow);

    OcExprInfo ci = safety_check_rvalue(ctx, stmt->as.while_stmt.cond);
    if (!stmt->as.while_stmt.is_while_let) {
        oc_sema_extract_null_facts(ctx->env->res, stmt->as.while_stmt.cond, &t_facts, &f_facts);
    }
    oc_flow_copy(&base_flow, &ctx->fn.flow);

    oc_sema_apply_safety_null_facts(ctx, &t_facts);
    uint32_t body_depth = sr != NULL ? sr->scope_depth : ctx->fn.scope_depth + 1u;
    safety_push_loop(ctx, stmt->label.name, false, NULL, body_depth);

    if (stmt->as.while_stmt.is_while_let) {
        const OcSymbol *bsym = sr != NULL ? sr->binding_sym : NULL;
        if (bsym != NULL) {
            safety_activate_local(ctx, bsym, OC_INIT_INIT, ci.origin, stmt->span, false);
        } else if (oc_str_eq_cstr(stmt->as.while_stmt.binding_name.name, "_") &&
                   ci.type != NULL && !oc_type_is_error(ci.type) && ci.type->kind == OC_TY_OPTIONAL) {
            const OcType *inner_ty = ci.type->as.optional.inner;
            if (!oc_type_is_error(inner_ty) && oc_type_is_owning(inner_ty)) {
                oc_sema_error(ctx, stmt->as.while_stmt.binding_name.span,
                              "cannot discard owning value of type '%s' in 'while let _ = ...'",
                              oc_type_to_cstr(&ctx->env->res->arena, inner_ty));
            }
        }
        safety_check_block_stmts(ctx, stmt->as.while_stmt.body, NULL);
        if (!ctx->fn.flow.terminated) {
            oc_sema_check_scope_exit_ownership(ctx, body_depth, OC_EXIT_SCOPE,
                                               stmt->as.while_stmt.body->span, false, false);
        }
        oc_flow_release_scope_borrows(ctx, body_depth);
    } else if (stmt->as.while_stmt.body != NULL) {
        safety_check_scoped_block(ctx, stmt->as.while_stmt.body, NULL);
    }

    OcLoopTrack track = safety_pop_loop(ctx);
    oc_flow_copy(&body_flow, &ctx->fn.flow);

    oc_sema_check_loop_backedge_ownership(ctx, &pre_cond_flow, &body_flow, &track, body_depth, stmt->span);

    oc_flow_copy(&ctx->fn.flow, &base_flow);
    oc_sema_apply_safety_null_facts(ctx, &f_facts);
    if (track.has_break) {
        OcFlowState merged;
        oc_flow_init(&merged);
        oc_flow_merge(ctx, &merged, &ctx->fn.flow, &track.break_flow);
        oc_flow_copy(&ctx->fn.flow, &merged);
        oc_flow_free(&merged);
    }
    size_t n = oc_min_size(ctx->fn.flow.count, body_flow.count);
    for (size_t i = 0; i < n; i++) {
        if (ctx->fn.flow.vars[i].init == OC_INIT_UNINIT && body_flow.vars[i].init != OC_INIT_UNINIT) {
            ctx->fn.flow.vars[i].init = OC_INIT_MAYBE;
        }
    }

    oc_flow_free(&track.break_flow);
    oc_flow_free(&track.continue_flow);
    oc_flow_free(&pre_cond_flow);
    oc_flow_free(&base_flow);
    oc_flow_free(&body_flow);
    oc_narrow_list_free(&t_facts);
    oc_narrow_list_free(&f_facts);
}

static void safety_check_for(OcSemaCtx *ctx, const OcStmt *stmt) {
    const OcStmtRes *sr = oc_sema_stmt_res(ctx->env->res, stmt);
    OcExprInfo iter_info = safety_check_expr(ctx, stmt->as.for_stmt.iterable, true);

    if (sr != NULL && sr->for_iter != NULL && iter_info.type != NULL && !oc_type_is_error(iter_info.type)) {
        bool through_ptr = (iter_info.type->kind == OC_TY_PTR);
        const OcType *it_ty = through_ptr ? iter_info.type->as.ptr.elem : iter_info.type;
        if (!through_ptr) {
            if (iter_info.is_lvalue) {
                if (iter_info.is_mut_lvalue && iter_info.lvalue_root != NULL &&
                    iter_info.lvalue_root->local_id != UINT32_MAX && !iter_info.lvalue_through_deref) {
                    oc_sema_check_borrow(ctx, iter_info.lvalue_root, iter_info.has_lvalue_field,
                                         iter_info.lvalue_field, true, stmt->as.for_stmt.iterable->span);
                }
            } else if (oc_type_is_owning(it_ty)) {
                oc_sema_error(ctx, stmt->as.for_stmt.iterable->span,
                              "cannot iterate over a temporary owning iterator of type '%s'; bind it to a 'var' first",
                              oc_type_to_cstr(&ctx->env->res->arena, it_ty));
            }
        }
    }

    OcFlowState base_flow, body_flow;
    oc_flow_init(&base_flow);
    oc_flow_init(&body_flow);
    oc_flow_copy(&base_flow, &ctx->fn.flow);

    uint32_t loop_depth = sr != NULL ? sr->scope_depth : ctx->fn.scope_depth + 1u;
    if (sr != NULL && sr->index_sym != NULL) {
        safety_activate_local(ctx, sr->index_sym, OC_INIT_INIT, oc_origin_none(), stmt->span, false);
    }
    if (sr != NULL && sr->binding_sym != NULL) {
        OcRefOrigin orig = (sr->binding_sym->type != NULL && oc_type_can_hold_ref(sr->binding_sym->type))
            ? iter_info.origin
            : oc_origin_none();
        safety_activate_local(ctx, sr->binding_sym, OC_INIT_INIT, orig, stmt->span, false);
    }

    safety_push_loop(ctx, stmt->label.name, false, NULL, loop_depth);
    safety_check_block_stmts(ctx, stmt->as.for_stmt.body, NULL);
    if (!ctx->fn.flow.terminated) {
        oc_sema_check_scope_exit_ownership(ctx, loop_depth, OC_EXIT_SCOPE,
                                           stmt->as.for_stmt.body->span, false, false);
    }
    OcLoopTrack track = safety_pop_loop(ctx);
    oc_flow_copy(&body_flow, &ctx->fn.flow);
    oc_flow_release_scope_borrows(ctx, loop_depth);

    oc_sema_check_loop_backedge_ownership(ctx, &base_flow, &body_flow, &track, loop_depth, stmt->span);

    oc_flow_copy(&ctx->fn.flow, &base_flow);
    if (track.has_break) {
        OcFlowState merged;
        oc_flow_init(&merged);
        oc_flow_merge(ctx, &merged, &ctx->fn.flow, &track.break_flow);
        oc_flow_copy(&ctx->fn.flow, &merged);
        oc_flow_free(&merged);
    }
    size_t n = oc_min_size(ctx->fn.flow.count, body_flow.count);
    for (size_t i = 0; i < n; i++) {
        if (ctx->fn.flow.vars[i].init == OC_INIT_UNINIT && body_flow.vars[i].init != OC_INIT_UNINIT) {
            ctx->fn.flow.vars[i].init = OC_INIT_MAYBE;
        }
    }

    oc_flow_free(&track.break_flow);
    oc_flow_free(&track.continue_flow);
    oc_flow_free(&base_flow);
    oc_flow_free(&body_flow);
}

static void safety_check_loop(OcSemaCtx *ctx, const OcStmt *stmt, OcSafeYield *sy) {
    const OcStmtRes *sr = oc_sema_stmt_res(ctx->env->res, stmt);
    OcFlowState base_flow, body_flow;
    oc_flow_init(&base_flow);
    oc_flow_init(&body_flow);
    oc_flow_copy(&base_flow, &ctx->fn.flow);

    uint32_t body_depth = sr != NULL ? sr->scope_depth : ctx->fn.scope_depth + 1u;
    safety_push_loop(ctx, stmt->label.name, true, sy, body_depth);
    if (stmt->as.loop_stmt.body != NULL) {
        safety_check_scoped_block(ctx, stmt->as.loop_stmt.body, NULL);
    }
    OcLoopTrack track = safety_pop_loop(ctx);
    oc_flow_copy(&body_flow, &ctx->fn.flow);

    oc_sema_check_loop_backedge_ownership(ctx, &base_flow, &body_flow, &track, body_depth, stmt->span);

    if (!track.has_break) {
        ctx->fn.flow.terminated = true;
    } else {
        oc_flow_copy(&ctx->fn.flow, &track.break_flow);
        ctx->fn.flow.terminated = false;
    }
    oc_flow_free(&track.break_flow);
    oc_flow_free(&track.continue_flow);
    oc_flow_free(&base_flow);
    oc_flow_free(&body_flow);
}

static void safety_check_match(OcSemaCtx *ctx, const OcStmt *stmt, OcSafeYield *sy) {
    const OcStmtRes *sr = oc_sema_stmt_res(ctx->env->res, stmt);
    OcExprInfo subj = safety_check_rvalue(ctx, stmt->as.match_stmt.subject);
    size_t arm_count = stmt->as.match_stmt.arm_count;

    OcFlowState base_flow, merged_flow;
    oc_flow_init(&base_flow);
    oc_flow_init(&merged_flow);
    oc_flow_copy(&base_flow, &ctx->fn.flow);
    bool have_merged = false;

    uint32_t arm_depth = sr != NULL ? sr->scope_depth : ctx->fn.scope_depth + 1u;

    for (size_t a = 0; a < arm_count; a++) {
        const OcMatchArm *arm = &stmt->as.match_stmt.arms[a];
        oc_flow_copy(&ctx->fn.flow, &base_flow);

        if (sr != NULL && sr->match_arm_sym_offsets != NULL) {
            size_t lo = sr->match_arm_sym_offsets[a];
            size_t hi = sr->match_arm_sym_offsets[a + 1u];
            for (size_t k = lo; k < hi; k++) {
                const OcSymbol *bsym = sr->match_arm_syms[k];
                OcRefOrigin orig = (bsym != NULL && bsym->type != NULL && oc_type_can_hold_ref(bsym->type))
                    ? subj.origin
                    : oc_origin_none();
                safety_activate_local(ctx, bsym, OC_INIT_INIT, orig, stmt->span, false);
            }
        }

        if (arm->body_block != NULL) {
            safety_check_block_stmts(ctx, arm->body_block, sy);
        } else if (arm->body_stmt != NULL) {
            safety_check_stmt(ctx, arm->body_stmt, NULL);
        } else if (arm->body_expr != NULL) {
            if (sy != NULL) {
                safety_yield_expr(ctx, sy, arm->body_expr);
            } else if (arm->body_expr->kind == OC_EXPR_STMT) {
                safety_check_stmt(ctx, arm->body_expr->as.stmt_expr.stmt, NULL);
            } else {
                (void)safety_check_rvalue(ctx, arm->body_expr);
            }
        }

        if (!ctx->fn.flow.terminated) {
            oc_sema_check_scope_exit_ownership(ctx, arm_depth, OC_EXIT_SCOPE, arm->span, false, false);
        }
        oc_flow_release_scope_borrows(ctx, arm_depth);

        if (!have_merged) {
            oc_flow_copy(&merged_flow, &ctx->fn.flow);
            have_merged = true;
        } else {
            OcFlowState next_m;
            oc_flow_init(&next_m);
            oc_flow_merge(ctx, &next_m, &merged_flow, &ctx->fn.flow);
            oc_flow_copy(&merged_flow, &next_m);
            oc_flow_free(&next_m);
        }
    }

    bool exhaustive = sr != NULL ? sr->match_exhaustive : true;
    if (have_merged && exhaustive) {
        oc_flow_copy(&ctx->fn.flow, &merged_flow);
    } else if (have_merged) {
        OcFlowState next_m;
        oc_flow_init(&next_m);
        oc_flow_merge(ctx, &next_m, &base_flow, &merged_flow);
        oc_flow_copy(&ctx->fn.flow, &next_m);
        oc_flow_free(&next_m);
    } else {
        oc_flow_copy(&ctx->fn.flow, &base_flow);
    }

    oc_flow_free(&base_flow);
    oc_flow_free(&merged_flow);
}

/* `break` / `continue` leave the loop body's scopes: the borrows their locals hold end there,
 * as they do when a block ends normally (oc_flow_release_scope_borrows). */
static void safety_release_jump_borrows(OcSemaCtx *ctx, OcFlowState *flow, uint32_t min_depth) {
    size_t n = oc_min_size(flow->count, ctx->fn.local_count);
    for (size_t i = 0; i < n; i++) {
        if (ctx->fn.locals[i] != NULL && ctx->fn.locals[i]->scope_depth >= min_depth) {
            flow->vars[i].holds_borrow = false;
            flow->vars[i].origin.loans = NULL;
        }
    }
}

static void safety_check_stmt(OcSemaCtx *ctx, const OcStmt *stmt, OcSafeYield *sy) {
    if (stmt == NULL) return;

    switch (stmt->kind) {
        case OC_STMT_BLOCK:
            safety_check_scoped_block(ctx, stmt, sy);
            break;

        case OC_STMT_LET:
        case OC_STMT_VAR:
        case OC_STMT_CONST:
            safety_check_binding(ctx, stmt);
            break;

        case OC_STMT_RETURN:
            safety_check_return(ctx, stmt);
            break;

        case OC_STMT_DEFER:
        case OC_STMT_ERRDEFER: {
            bool is_errdefer = (stmt->kind == OC_STMT_ERRDEFER);
            const OcStmtRes *sr = oc_sema_stmt_res(ctx->env->res, stmt);
            uint32_t ddepth = sr != NULL ? sr->scope_depth : ctx->fn.scope_depth;

            ctx->fn.defer_depth++;
            OcFlowState saved;
            oc_flow_init(&saved);
            oc_flow_copy(&saved, &ctx->fn.flow);
            safety_check_stmt(ctx, stmt->as.defer_stmt.body, NULL);

            size_t n = oc_min_size(saved.count, ctx->fn.flow.count);
            for (size_t i = 0; i < n; i++) {
                if (saved.vars[i].moved != OC_MOVE_MOVED && ctx->fn.flow.vars[i].moved == OC_MOVE_MOVED) {
                    if (is_errdefer) {
                        if (saved.vars[i].defer_consumed || saved.vars[i].errdefer_consumed) {
                            const OcSymbol *s = i < ctx->fn.local_count ? ctx->fn.locals[i] : NULL;
                            if (s != NULL) {
                                oc_sema_error(ctx, stmt->span,
                                              "owning variable '" OC_STR_FMT "' is already consumed by another 'defer' or 'errdefer'",
                                              OC_STR_ARG(s->name));
                            }
                        } else {
                            saved.vars[i].errdefer_consumed = true;
                            saved.vars[i].errdefer_scope_depth = ddepth;
                            saved.vars[i].errdefer_span = stmt->span;
                        }
                    } else {
                        if (saved.vars[i].defer_consumed) {
                            const OcSymbol *s = i < ctx->fn.local_count ? ctx->fn.locals[i] : NULL;
                            if (s != NULL) {
                                oc_sema_error(ctx, stmt->span,
                                              "owning variable '" OC_STR_FMT "' is already consumed by another 'defer'",
                                              OC_STR_ARG(s->name));
                            }
                        } else {
                            saved.vars[i].defer_consumed = true;
                            saved.vars[i].defer_scope_depth = ddepth;
                            saved.vars[i].defer_span = stmt->span;
                        }
                    }
                }
            }
            size_t nf = oc_min_size(saved.self_field_count, ctx->fn.flow.self_field_count);
            for (size_t f = 0; f < nf; f++) {
                if (saved.self_fields[f].moved != OC_MOVE_MOVED &&
                    ctx->fn.flow.self_fields[f].moved == OC_MOVE_MOVED) {
                    if (is_errdefer) {
                        if (!saved.self_fields[f].defer_consumed && !saved.self_fields[f].errdefer_consumed) {
                            saved.self_fields[f].errdefer_consumed = true;
                            saved.self_fields[f].errdefer_scope_depth = ddepth;
                            saved.self_fields[f].errdefer_span = stmt->span;
                        }
                    } else {
                        if (!saved.self_fields[f].defer_consumed) {
                            saved.self_fields[f].defer_consumed = true;
                            saved.self_fields[f].defer_scope_depth = ddepth;
                            saved.self_fields[f].defer_span = stmt->span;
                        }
                    }
                }
            }

            oc_flow_copy(&ctx->fn.flow, &saved);
            oc_flow_free(&saved);
            ctx->fn.defer_depth--;
            break;
        }

        case OC_STMT_BREAK: {
            OcLoopTrack *tr = (ctx->fn.defer_depth == 0u && ctx->fn.loop_depth > 0u)
                ? safety_find_loop(ctx, stmt->as.jump.label)
                : NULL;
            const OcExpr *bval = stmt->as.jump.value;
            if (bval != NULL) {
                if (tr != NULL && tr->safety_yield != NULL) {
                    safety_yield_expr(ctx, (OcSafeYield *)tr->safety_yield, bval);
                } else {
                    (void)safety_check_rvalue(ctx, bval);
                }
            }
            if (tr != NULL) {
                oc_sema_check_scope_exit_ownership(ctx, tr->scope_depth, OC_EXIT_BREAK, stmt->span, false, false);
                OcFlowState cur_copy;
                oc_flow_init(&cur_copy);
                oc_flow_copy(&cur_copy, &ctx->fn.flow);
                cur_copy.terminated = false;
                safety_release_jump_borrows(ctx, &cur_copy, tr->scope_depth);
                size_t cn = oc_min_size(cur_copy.count, ctx->fn.local_count);
                for (size_t i = 0; i < cn; i++) {
                    if (ctx->fn.locals[i] != NULL && ctx->fn.locals[i]->scope_depth < tr->scope_depth) {
                        if (cur_copy.vars[i].defer_consumed &&
                            cur_copy.vars[i].defer_scope_depth >= tr->scope_depth) {
                            cur_copy.vars[i].moved = OC_MOVE_MOVED;
                            cur_copy.vars[i].move_span = cur_copy.vars[i].defer_span;
                            cur_copy.vars[i].may_hold_resource = false;
                            cur_copy.vars[i].defer_consumed = false;
                        }
                        if (cur_copy.vars[i].errdefer_consumed &&
                            cur_copy.vars[i].errdefer_scope_depth >= tr->scope_depth) {
                            cur_copy.vars[i].errdefer_consumed = false;
                        }
                    }
                }
                if (!tr->has_break) {
                    oc_flow_copy(&tr->break_flow, &cur_copy);
                    tr->has_break = true;
                } else {
                    OcFlowState merged;
                    oc_flow_init(&merged);
                    oc_flow_merge(ctx, &merged, &tr->break_flow, &cur_copy);
                    oc_flow_copy(&tr->break_flow, &merged);
                    oc_flow_free(&merged);
                }
                oc_flow_free(&cur_copy);
            }
            ctx->fn.flow.terminated = true;
            break;
        }

        case OC_STMT_CONTINUE: {
            OcLoopTrack *tr = (ctx->fn.defer_depth == 0u && ctx->fn.loop_depth > 0u)
                ? safety_find_loop(ctx, stmt->as.jump.label)
                : NULL;
            if (tr != NULL) {
                oc_sema_check_scope_exit_ownership(ctx, tr->scope_depth, OC_EXIT_CONTINUE, stmt->span, false, false);
                OcFlowState cur_copy;
                oc_flow_init(&cur_copy);
                oc_flow_copy(&cur_copy, &ctx->fn.flow);
                cur_copy.terminated = false;
                safety_release_jump_borrows(ctx, &cur_copy, tr->scope_depth);
                if (!tr->has_continue) {
                    oc_flow_copy(&tr->continue_flow, &cur_copy);
                    tr->has_continue = true;
                } else {
                    OcFlowState merged;
                    oc_flow_init(&merged);
                    oc_flow_merge(ctx, &merged, &tr->continue_flow, &cur_copy);
                    oc_flow_copy(&tr->continue_flow, &merged);
                    oc_flow_free(&merged);
                }
                oc_flow_free(&cur_copy);
            }
            ctx->fn.flow.terminated = true;
            break;
        }

        case OC_STMT_ASSERT: {
            (void)safety_check_rvalue(ctx, stmt->as.assert_stmt.cond);
            const OcStmtRes *sr = oc_sema_stmt_res(ctx->env->res, stmt);
            if (sr != NULL && sr->assert_diverges) {
                ctx->fn.flow.terminated = true;
            } else {
                OcNarrowList t_facts = { 0 }, f_facts = { 0 };
                oc_sema_extract_null_facts(ctx->env->res, stmt->as.assert_stmt.cond, &t_facts, &f_facts);
                oc_sema_apply_safety_null_facts(ctx, &t_facts);
                oc_narrow_list_free(&t_facts);
                oc_narrow_list_free(&f_facts);
            }
            break;
        }

        case OC_STMT_IF:
            safety_check_if(ctx, stmt, sy);
            break;

        case OC_STMT_WHILE:
            safety_check_while(ctx, stmt);
            break;

        case OC_STMT_FOR:
            safety_check_for(ctx, stmt);
            break;

        case OC_STMT_LOOP:
            safety_check_loop(ctx, stmt, sy);
            break;

        case OC_STMT_MATCH:
            safety_check_match(ctx, stmt, sy);
            break;

        case OC_STMT_UNSAFE:
            ctx->fn.unsafe_depth++;
            safety_check_scoped_block(ctx, stmt->as.unsafe_stmt.body, sy);
            ctx->fn.unsafe_depth--;
            break;

        case OC_STMT_WITH: {
            OcExprInfo init_info = safety_check_rvalue(ctx, stmt->as.with_stmt.init);
            const OcStmtRes *sr = oc_sema_stmt_res(ctx->env->res, stmt);
            uint32_t with_depth = sr != NULL ? sr->scope_depth : ctx->fn.scope_depth + 1u;
            if (sr != NULL && sr->binding_sym != NULL) {
                safety_activate_local(ctx, sr->binding_sym, OC_INIT_INIT, init_info.origin, stmt->span, false);
            }
            if (stmt->as.with_stmt.body != NULL && stmt->as.with_stmt.body->kind == OC_STMT_BLOCK) {
                for (size_t i = 0; i < stmt->as.with_stmt.body->as.block.stmt_count; i++) {
                    safety_check_stmt(ctx, stmt->as.with_stmt.body->as.block.stmts[i], NULL);
                }
            }
            if (!ctx->fn.flow.terminated) {
                oc_sema_check_scope_exit_ownership(ctx, with_depth, OC_EXIT_SCOPE, stmt->span, false, false);
            }
            oc_flow_release_scope_borrows(ctx, with_depth);
            break;
        }

        case OC_STMT_COMPTIME_IF: {
            const OcStmtRes *sr = oc_sema_stmt_res(ctx->env->res, stmt);
            if (sr != NULL && sr->has_comptime_if) {
                if (sr->comptime_if_taken) {
                    safety_check_scoped_block(ctx, stmt->as.comptime_if.then_block, NULL);
                } else if (stmt->as.comptime_if.else_branch != NULL) {
                    safety_check_stmt(ctx, stmt->as.comptime_if.else_branch, NULL);
                }
            }
            break;
        }

        case OC_STMT_COMPTIME_ASSERT:
            break;

        case OC_STMT_ASSIGN:
            safety_check_assign(ctx, stmt);
            break;

        case OC_STMT_EXPR: {
            OcExprInfo ei = safety_check_rvalue(ctx, stmt->as.expr_stmt.expr);
            if (ei.type != NULL && !oc_type_is_error(ei.type) && oc_type_is_owning(ei.type)) {
                oc_sema_error(ctx, stmt->as.expr_stmt.expr->span,
                              "owning value of type '%s' is discarded without being consumed",
                              oc_type_to_cstr(&ctx->env->res->arena, ei.type));
                oc_sema_note(ctx, stmt->span, "bind it to a variable and consume or '.deinit()' it");
            }
            break;
        }
    }
}

/* --- Entry Point --- */

void oc_sema_check_fn_safety(OcSemaCtx *ctx, const OcItem *fn_item) {
    if (fn_item == NULL || fn_item->as.fn_decl.body == NULL) return;

    /* Fresh safety flow state initialized from the locals registered during type checking */
    oc_flow_ensure(&ctx->fn.flow, ctx->fn.local_count);
    ctx->fn.flow.count = ctx->fn.local_count;
    ctx->fn.flow.terminated = false;
    ctx->fn.flow.warned_unreachable = false;
    ctx->fn.loop_depth = 0;
    ctx->fn.defer_depth = 0;
    ctx->fn.unsafe_depth = 0;
    ctx->fn.loop_stack_count = 0;

    for (size_t i = 0; i < ctx->fn.local_count; i++) {
        const OcSymbol *sym = ctx->fn.locals[i];
        memset(&ctx->fn.flow.vars[i], 0, sizeof(OcLocalFlow));
        if (sym != NULL && sym->is_param) {
            ctx->fn.flow.vars[i].init = OC_INIT_INIT;
            bool owns = sym->type != NULL && !oc_type_is_error(sym->type) && oc_type_is_owning(sym->type);
            if (sym->is_self && sym->self_kind != OC_SELF_TAKE) owns = false;
            ctx->fn.flow.vars[i].may_hold_resource = owns;
        } else {
            ctx->fn.flow.vars[i].init = OC_INIT_UNINIT;
        }
    }

    if (ctx->fn.self_sym != NULL && ctx->fn.self_sym->self_kind == OC_SELF_TAKE &&
        ctx->fn.owner_struct != NULL && ctx->fn.owner_struct->field_count > 0u) {
        oc_flow_ensure_self_fields(&ctx->fn.flow, ctx->fn.owner_struct->field_count);
    } else {
        oc_flow_ensure_self_fields(&ctx->fn.flow, 0u);
    }

    const OcStmt *body = fn_item->as.fn_decl.body;
    if (body->kind == OC_STMT_BLOCK) {
        for (size_t i = 0; i < body->as.block.stmt_count; i++) {
            safety_check_stmt(ctx, body->as.block.stmts[i], NULL);
        }
    }

    if (!ctx->fn.flow.terminated) {
        oc_sema_check_scope_exit_ownership(ctx, ctx->fn.scope_depth, OC_EXIT_SCOPE,
                                           fn_item->as.fn_decl.name.span, false, false);
    }
}
