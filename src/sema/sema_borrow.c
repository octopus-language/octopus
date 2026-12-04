#include "sema/sema_internal.h"

#include <string.h>

/* --- Flow State Management --- */

void oc_flow_init(OcFlowState *f) {
    f->vars = NULL;
    f->count = 0;
    f->cap = 0;
    f->self_fields = NULL;
    f->self_field_count = 0;
    f->terminated = false;
    f->warned_unreachable = false;
}

void oc_flow_free(OcFlowState *f) {
    free(f->vars);
    f->vars = NULL;
    f->count = 0;
    f->cap = 0;
    free(f->self_fields);
    f->self_fields = NULL;
    f->self_field_count = 0;
    f->terminated = false;
    f->warned_unreachable = false;
}

void oc_flow_ensure_self_fields(OcFlowState *f, size_t count) {
    if (count == f->self_field_count) return;
    free(f->self_fields);
    f->self_fields = NULL;
    f->self_field_count = 0;
    if (count > 0) {
        f->self_fields = (OcSelfFieldFlow *)calloc(count, sizeof(OcSelfFieldFlow));
        OC_ASSERT(f->self_fields != NULL);
        f->self_field_count = count;
    }
}

void oc_flow_ensure(OcFlowState *f, size_t count) {
    if (count > f->cap) {
        size_t new_cap = f->cap == 0 ? 32u : f->cap;
        while (new_cap < count) {
            new_cap *= 2u;
        }
        OcLocalFlow *next = (OcLocalFlow *)realloc(f->vars, new_cap * sizeof(OcLocalFlow));
        OC_ASSERT(next != NULL);
        f->vars = next;
        f->cap = new_cap;
    }
    if (count > f->count) {
        memset(f->vars + f->count, 0, (count - f->count) * sizeof(OcLocalFlow));
        f->count = count;
    }
}

void oc_flow_copy(OcFlowState *dst, const OcFlowState *src) {
    if (src->count > dst->cap) {
        oc_flow_ensure(dst, src->count);
    }
    dst->count = src->count;
    if (src->count > 0) {
        memcpy(dst->vars, src->vars, src->count * sizeof(OcLocalFlow));
    }
    oc_flow_ensure_self_fields(dst, src->self_field_count);
    if (src->self_field_count > 0) {
        memcpy(dst->self_fields, src->self_fields, src->self_field_count * sizeof(OcSelfFieldFlow));
    }
    dst->terminated = src->terminated;
    dst->warned_unreachable = src->warned_unreachable;
}

OcRefOrigin oc_origin_none(void) {
    return (OcRefOrigin){
        .is_local = false,
        .scope_depth = 0,
        .local = NULL,
        .field_name = OC_STR_LIT(""),
        .has_field = false
    };
}

/* --- Loans --- */

static bool has_mut_ref_depth(const OcType *t, uint32_t depth) {
    if (t == NULL || depth > 32u) return false;
    switch (t->kind) {
        case OC_TY_PTR:
        case OC_TY_MANY_PTR:
        case OC_TY_SLICE:
            return t->as.ptr.is_mut || has_mut_ref_depth(t->as.ptr.elem, depth + 1u);
        case OC_TY_DYN_PTR:
            return t->as.ptr.is_mut;
        case OC_TY_ARRAY:
            return has_mut_ref_depth(t->as.array.elem, depth + 1u);
        case OC_TY_OPTIONAL:
            return has_mut_ref_depth(t->as.optional.inner, depth + 1u);
        case OC_TY_ERROR_UNION:
            return has_mut_ref_depth(t->as.error_union.ok_type, depth + 1u);
        case OC_TY_STRUCT:
            for (size_t i = 0; i < t->as.struct_info->field_count; i++) {
                if (has_mut_ref_depth(t->as.struct_info->fields[i].type, depth + 1u)) return true;
            }
            return false;
        case OC_TY_ENUM:
            for (size_t i = 0; i < t->as.enum_info->variant_count; i++) {
                for (size_t j = 0; j < t->as.enum_info->variants[i].payload_count; j++) {
                    if (has_mut_ref_depth(t->as.enum_info->variants[i].payload_types[j], depth + 1u)) return true;
                }
            }
            return false;
        default:
            return false;
    }
}

bool oc_type_has_mut_ref(const OcType *t) {
    return has_mut_ref_depth(t, 0u);
}

static bool loan_same(const OcLoan *a, const OcLoan *b) {
    return a->root_id == b->root_id && a->is_mut == b->is_mut && a->is_storage == b->is_storage &&
           a->is_deref == b->is_deref && a->is_owned == b->is_owned && a->has_field == b->has_field &&
           (!a->has_field || oc_str_eq(a->field, b->field));
}

static bool loans_contain(const OcLoan *list, const OcLoan *l) {
    for (; list != NULL; list = list->next) {
        if (loan_same(list, l)) return true;
    }
    return false;
}

const OcLoan *oc_loans_merge(OcSemaCtx *ctx, const OcLoan *a, const OcLoan *b) {
    if (a == NULL || a == b) return b;
    if (b == NULL) return a;
    const OcLoan *out = b;
    for (const OcLoan *l = a; l != NULL; l = l->next) {
        if (loans_contain(out, l)) continue;
        OcLoan *n = OC_ARENA_NEW(&ctx->env->res->arena, OcLoan);
        OC_ASSERT(n != NULL);
        *n = *l;
        n->next = out;
        out = n;
    }
    return out;
}

const OcLoan *oc_loans_add(OcSemaCtx *ctx, const OcLoan *list, const OcSymbol *root, bool is_mut,
                           bool is_storage, bool has_field, OcStr field, OcSpan span) {
    if (root == NULL || root->local_id == UINT32_MAX) return list;
    OcLoan probe = { .root_id = root->local_id, .is_mut = is_mut, .is_storage = is_storage, .has_field = has_field,
                     .field = field, .span = span, .next = NULL };
    if (loans_contain(list, &probe)) return list;
    OcLoan *n = OC_ARENA_NEW(&ctx->env->res->arena, OcLoan);
    OC_ASSERT(n != NULL);
    *n = probe;
    n->next = list;
    return n;
}

const OcLoan *oc_value_loans(OcSemaCtx *ctx, OcRefOrigin o, const OcType *ty, OcSpan span) {
    if (ty != NULL && !oc_type_can_hold_ref(ty)) return NULL;
    const OcLoan *out = o.loans;
    if (o.is_local && o.local != NULL) {
        /* A loan already recorded on this root (e.g. by a method call, with the method's
         * own `self` / `mut self` mutability) is more precise than the value's type */
        for (const OcLoan *l = out; l != NULL; l = l->next) {
            if (l->root_id == o.local->local_id && !l->is_deref) return out;
        }
        out = oc_loans_add(ctx, out, o.local, oc_type_has_mut_ref(ty), true, o.has_field, o.field_name, span);
    }
    return out;
}

OcRefOrigin oc_origin_merge(OcSemaCtx *ctx, OcRefOrigin a, OcRefOrigin b) {
    OcRefOrigin r = !a.is_local ? b : (!b.is_local ? a : (a.scope_depth >= b.scope_depth ? a : b));
    /* The root that is not kept as the direct origin stays tracked as a loan */
    const OcLoan *la = a.loans;
    const OcLoan *lb = b.loans;
    if (a.is_local && a.local != r.local) la = oc_loans_add(ctx, la, a.local, true, true, a.has_field, a.field_name, a.local->span);
    if (b.is_local && b.local != r.local) lb = oc_loans_add(ctx, lb, b.local, true, true, b.has_field, b.field_name, b.local->span);
    r.loans = oc_loans_merge(ctx, la, lb);
    if (!r.is_temp && (a.is_temp || b.is_temp)) {
        r.is_temp = true;
        r.temp_span = a.is_temp ? a.temp_span : b.temp_span;
    }
    return r;
}

void oc_flow_merge(OcSemaCtx *ctx, OcFlowState *dst, const OcFlowState *a, const OcFlowState *b) {
    if (a->terminated && !b->terminated) {
        oc_flow_copy(dst, b);
        return;
    }
    if (!a->terminated && b->terminated) {
        oc_flow_copy(dst, a);
        return;
    }
    if (a->terminated && b->terminated) {
        oc_flow_copy(dst, a);
        dst->terminated = true;
        return;
    }

    size_t max_n = oc_max_size(a->count, b->count);
    OcFlowState tmp;
    oc_flow_init(&tmp);
    oc_flow_ensure(&tmp, max_n);
    tmp.terminated = false;
    tmp.warned_unreachable = false;

    for (size_t i = 0; i < max_n; i++) {
        OcLocalFlow fa = i < a->count ? a->vars[i] : (OcLocalFlow){ 0 };
        OcLocalFlow fb = i < b->count ? b->vars[i] : (OcLocalFlow){ 0 };
        OcLocalFlow m;
        memset(&m, 0, sizeof(m));

        if (fa.init == OC_INIT_INIT && fb.init == OC_INIT_INIT) {
            m.init = OC_INIT_INIT;
        } else if (fa.init == OC_INIT_UNINIT && fb.init == OC_INIT_UNINIT) {
            m.init = OC_INIT_UNINIT;
        } else {
            m.init = OC_INIT_MAYBE;
        }

        if (fa.moved == OC_MOVE_NONE && fb.moved == OC_MOVE_NONE) {
            m.moved = OC_MOVE_NONE;
        } else if (fa.moved == OC_MOVE_MOVED && fb.moved == OC_MOVE_MOVED) {
            m.moved = OC_MOVE_MOVED;
            m.move_span = fa.move_span;
        } else {
            m.moved = OC_MOVE_MAYBE;
            m.move_span = (fa.moved != OC_MOVE_NONE) ? fa.move_span : fb.move_span;
        }
        m.known_null = fa.known_null && fb.known_null;
        m.may_hold_resource = fa.may_hold_resource || fb.may_hold_resource;
        if (fa.defer_consumed && fb.defer_consumed) {
            m.defer_consumed = true;
            m.defer_scope_depth = fa.defer_scope_depth;
            m.defer_span = fa.defer_span;
        }
        if (fa.errdefer_consumed && fb.errdefer_consumed) {
            m.errdefer_consumed = true;
            m.errdefer_scope_depth = fa.errdefer_scope_depth;
            m.errdefer_span = fa.errdefer_span;
        }

        if (fa.narrowed_type != NULL && fb.narrowed_type != NULL &&
            oc_type_eq(fa.narrowed_type, fb.narrowed_type)) {
            m.narrowed_type = fa.narrowed_type;
        }

        m.origin = oc_origin_merge(ctx, fa.origin, fb.origin);

        if (fa.holds_borrow && fb.holds_borrow) {
            m.holds_borrow = true;
            m.borrow_is_mut = fa.borrow_is_mut || fb.borrow_is_mut;
            m.borrow_target_id = fa.borrow_is_mut ? fa.borrow_target_id : fb.borrow_target_id;
            m.borrow_has_field = fa.borrow_has_field && fb.borrow_has_field &&
                                 oc_str_eq(fa.borrow_field, fb.borrow_field);
            m.borrow_field = m.borrow_has_field ? fa.borrow_field : OC_STR_LIT("");
            m.borrow_span = fa.borrow_span;
        } else if (fa.holds_borrow) {
            m.holds_borrow = true;
            m.borrow_is_mut = fa.borrow_is_mut;
            m.borrow_target_id = fa.borrow_target_id;
            m.borrow_has_field = fa.borrow_has_field;
            m.borrow_field = fa.borrow_field;
            m.borrow_span = fa.borrow_span;
        } else if (fb.holds_borrow) {
            m.holds_borrow = true;
            m.borrow_is_mut = fb.borrow_is_mut;
            m.borrow_target_id = fb.borrow_target_id;
            m.borrow_has_field = fb.borrow_has_field;
            m.borrow_field = fb.borrow_field;
            m.borrow_span = fb.borrow_span;
        }

        tmp.vars[i] = m;
    }

    size_t max_sf = oc_max_size(a->self_field_count, b->self_field_count);
    oc_flow_ensure_self_fields(&tmp, max_sf);
    for (size_t i = 0; i < max_sf; i++) {
        OcSelfFieldFlow sa = i < a->self_field_count ? a->self_fields[i] : (OcSelfFieldFlow){ 0 };
        OcSelfFieldFlow sb = i < b->self_field_count ? b->self_fields[i] : (OcSelfFieldFlow){ 0 };
        OcSelfFieldFlow sm = { 0 };
        if (sa.moved == OC_MOVE_NONE && sb.moved == OC_MOVE_NONE) {
            sm.moved = OC_MOVE_NONE;
        } else if (sa.moved == OC_MOVE_MOVED && sb.moved == OC_MOVE_MOVED) {
            sm.moved = OC_MOVE_MOVED;
            sm.move_span = sa.move_span;
        } else {
            sm.moved = OC_MOVE_MAYBE;
            sm.move_span = (sa.moved != OC_MOVE_NONE) ? sa.move_span : sb.move_span;
        }
        if (sa.defer_consumed && sb.defer_consumed) {
            sm.defer_consumed = true;
            sm.defer_scope_depth = sa.defer_scope_depth;
            sm.defer_span = sa.defer_span;
        }
        if (sa.errdefer_consumed && sb.errdefer_consumed) {
            sm.errdefer_consumed = true;
            sm.errdefer_scope_depth = sa.errdefer_scope_depth;
            sm.errdefer_span = sa.errdefer_span;
        }
        tmp.self_fields[i] = sm;
    }

    oc_flow_copy(dst, &tmp);
    oc_flow_free(&tmp);
}

void oc_flow_merge_moves_into(OcFlowState *dst, const OcFlowState *a, const OcFlowState *b) {
    OcFlowState tmp;
    oc_flow_init(&tmp);
    oc_flow_copy(&tmp, a);
    if (!b->terminated) {
        size_t n = oc_min_size(tmp.count, b->count);
        for (size_t i = 0; i < n; i++) {
            const OcLocalFlow *fb = &b->vars[i];
            OcLocalFlow *m = &tmp.vars[i];
            if (m->moved == OC_MOVE_NONE && fb->moved == OC_MOVE_NONE) {
                m->moved = OC_MOVE_NONE;
            } else if (m->moved == OC_MOVE_MOVED && fb->moved == OC_MOVE_MOVED) {
                m->moved = OC_MOVE_MOVED;
            } else {
                m->moved = OC_MOVE_MAYBE;
                if (fb->moved != OC_MOVE_NONE) m->move_span = fb->move_span;
            }
            m->may_hold_resource = m->may_hold_resource || fb->may_hold_resource;
            m->known_null = m->known_null && fb->known_null;
        }
        size_t nsf = oc_min_size(tmp.self_field_count, b->self_field_count);
        for (size_t i = 0; i < nsf; i++) {
            const OcSelfFieldFlow *sb = &b->self_fields[i];
            OcSelfFieldFlow *sm = &tmp.self_fields[i];
            if (sm->moved == OC_MOVE_NONE && sb->moved == OC_MOVE_NONE) {
                sm->moved = OC_MOVE_NONE;
            } else if (sm->moved == OC_MOVE_MOVED && sb->moved == OC_MOVE_MOVED) {
                sm->moved = OC_MOVE_MOVED;
            } else {
                sm->moved = OC_MOVE_MAYBE;
                if (sb->moved != OC_MOVE_NONE) sm->move_span = sb->move_span;
            }
        }
    }
    oc_flow_copy(dst, &tmp);
    oc_flow_free(&tmp);
}

void oc_flow_release_scope_borrows(OcSemaCtx *ctx, uint32_t min_depth) {
    size_t n = oc_min_size(ctx->fn.flow.count, ctx->fn.local_count);
    for (size_t i = 0; i < n; i++) {
        if (ctx->fn.locals[i] != NULL && ctx->fn.locals[i]->scope_depth >= min_depth) {
            ctx->fn.flow.vars[i].holds_borrow = false;
            ctx->fn.flow.vars[i].origin.loans = NULL;
        }
    }
}

/* --- Scoped Aliasing & Stack Escape Analysis --- */

static bool fields_overlap(bool a_has, OcStr a_field, bool b_has, OcStr b_field) {
    if (!a_has || !b_has) return true;
    return oc_str_eq(a_field, b_field);
}

/* Finds a live local (other than `root`) holding a loan on `root` that overlaps `field`;
 * with `only_mut`, only mutable loans count. Returns the holder and sets `*out_loan`. */
static const OcSymbol *find_loan_on(OcSemaCtx *ctx, const OcSymbol *root, bool has_field, OcStr field,
                                    bool only_mut, const OcLoan **out_loan) {
    size_t n = oc_min_size(ctx->fn.flow.count, ctx->fn.local_count);
    for (size_t i = 0; i < n; i++) {
        if (i == root->local_id || ctx->fn.locals[i] == NULL) continue;
        for (const OcLoan *l = ctx->fn.flow.vars[i].origin.loans; l != NULL; l = l->next) {
            if (l->root_id != root->local_id || l->is_deref) continue;
            if (only_mut && !l->is_mut) continue;
            if (!fields_overlap(has_field, field, l->has_field, l->field)) continue;
            *out_loan = l;
            return ctx->fn.locals[i];
        }
    }
    return NULL;
}

bool oc_sema_check_borrow(OcSemaCtx *ctx, const OcSymbol *root, bool has_field, OcStr field,
                          bool is_mut, OcSpan span) {
    if (ctx->fn.unsafe_depth > 0u || root == NULL || root->local_id == UINT32_MAX) {
        return true;
    }

    size_t n = oc_min_size(ctx->fn.flow.count, ctx->fn.local_count);
    for (size_t i = 0; i < n; i++) {
        const OcLocalFlow *lf = &ctx->fn.flow.vars[i];
        if (!lf->holds_borrow || lf->borrow_target_id != root->local_id) {
            continue;
        }
        if (!fields_overlap(has_field, field, lf->borrow_has_field, lf->borrow_field)) {
            continue;
        }
        if (is_mut || lf->borrow_is_mut) {
            const OcSymbol *holder = ctx->fn.locals[i];
            if (is_mut && lf->borrow_is_mut) {
                oc_sema_error(ctx, span,
                              "overlapping mutable alias: '" OC_STR_FMT "' is already mutably borrowed by '" OC_STR_FMT "'",
                              OC_STR_ARG(root->name), OC_STR_ARG(holder->name));
            } else if (is_mut) {
                oc_sema_error(ctx, span,
                              "cannot mutably borrow '" OC_STR_FMT "' while immutably borrowed by '" OC_STR_FMT "'",
                              OC_STR_ARG(root->name), OC_STR_ARG(holder->name));
            } else {
                oc_sema_error(ctx, span,
                              "cannot immutably borrow '" OC_STR_FMT "' while mutably borrowed by '" OC_STR_FMT "'",
                              OC_STR_ARG(root->name), OC_STR_ARG(holder->name));
            }
            oc_sema_note(ctx, lf->borrow_span, "active borrow '" OC_STR_FMT "' created here",
                         OC_STR_ARG(holder->name));
            return false;
        }
    }

    const OcLoan *l = NULL;
    const OcSymbol *holder = find_loan_on(ctx, root, has_field, field, !is_mut, &l);
    if (holder != NULL) {
        oc_sema_error(ctx, span,
                      "cannot %sborrow '" OC_STR_FMT "' while '" OC_STR_FMT "' holds a %s borrow of it",
                      is_mut ? "mutably " : "", OC_STR_ARG(root->name), OC_STR_ARG(holder->name),
                      l->is_mut ? "mutable" : "shared");
        oc_sema_note(ctx, l->span, "borrow of '" OC_STR_FMT "' held by '" OC_STR_FMT "' created here",
                     OC_STR_ARG(root->name), OC_STR_ARG(holder->name));
        return false;
    }
    return true;
}

bool oc_sema_check_direct_mutation_while_borrowed(OcSemaCtx *ctx, const OcSymbol *root,
                                               bool has_field, OcStr field, OcSpan span) {
    if (ctx->fn.unsafe_depth > 0u || root == NULL || root->local_id == UINT32_MAX) {
        return true;
    }
    size_t n = oc_min_size(ctx->fn.flow.count, ctx->fn.local_count);
    for (size_t i = 0; i < n; i++) {
        const OcLocalFlow *lf = &ctx->fn.flow.vars[i];
        if (!lf->holds_borrow || lf->borrow_target_id != root->local_id) {
            continue;
        }
        if (!fields_overlap(has_field, field, lf->borrow_has_field, lf->borrow_field)) {
            continue;
        }
        const OcSymbol *holder = ctx->fn.locals[i];
        oc_sema_error(ctx, span,
                      "cannot modify '" OC_STR_FMT "' while borrowed by '" OC_STR_FMT "'",
                      OC_STR_ARG(root->name), OC_STR_ARG(holder->name));
        oc_sema_note(ctx, lf->borrow_span, "active borrow '" OC_STR_FMT "' created here",
                     OC_STR_ARG(holder->name));
        return false;
    }
    const OcLoan *l = NULL;
    const OcSymbol *holder = find_loan_on(ctx, root, has_field, field, false, &l);
    if (holder != NULL) {
        oc_sema_error(ctx, span,
                      "cannot modify '" OC_STR_FMT "' while borrowed by '" OC_STR_FMT "'",
                      OC_STR_ARG(root->name), OC_STR_ARG(holder->name));
        oc_sema_note(ctx, l->span, "borrow of '" OC_STR_FMT "' held by '" OC_STR_FMT "' created here",
                     OC_STR_ARG(root->name), OC_STR_ARG(holder->name));
        return false;
    }
    return true;
}

bool oc_sema_check_move_while_borrowed(OcSemaCtx *ctx, const OcSymbol *root,
                                       bool has_field, OcStr field, OcSpan span) {
    if (ctx->fn.unsafe_depth > 0u || root == NULL || root->local_id == UINT32_MAX) {
        return true;
    }
    size_t n = oc_min_size(ctx->fn.flow.count, ctx->fn.local_count);
    for (size_t i = 0; i < n; i++) {
        const OcLocalFlow *lf = &ctx->fn.flow.vars[i];
        if (!lf->holds_borrow || lf->borrow_target_id != root->local_id) {
            continue;
        }
        if (!fields_overlap(has_field, field, lf->borrow_has_field, lf->borrow_field)) {
            continue;
        }
        const OcSymbol *holder = ctx->fn.locals[i];
        oc_sema_error(ctx, span,
                      "cannot move '" OC_STR_FMT "' while borrowed by '" OC_STR_FMT "'",
                      OC_STR_ARG(root->name), OC_STR_ARG(holder->name));
        oc_sema_note(ctx, lf->borrow_span, "active borrow '" OC_STR_FMT "' created here",
                     OC_STR_ARG(holder->name));
        return false;
    }
    const OcLoan *l = NULL;
    const OcSymbol *holder = find_loan_on(ctx, root, has_field, field, false, &l);
    if (holder != NULL) {
        oc_sema_error(ctx, span,
                      "cannot move '" OC_STR_FMT "' while '" OC_STR_FMT "' holds a %s borrow of it",
                      OC_STR_ARG(root->name), OC_STR_ARG(holder->name),
                      l->is_mut ? "mutable" : "shared");
        oc_sema_note(ctx, l->span, "borrow of '" OC_STR_FMT "' held by '" OC_STR_FMT "' created here",
                     OC_STR_ARG(root->name), OC_STR_ARG(holder->name));
        return false;
    }
    return true;
}

bool oc_sema_check_self_no_moved_fields(OcSemaCtx *ctx, OcSpan span) {
    if (ctx->fn.owner_struct == NULL || ctx->fn.flow.self_field_count == 0u) return true;
    size_t n = oc_min_size(ctx->fn.flow.self_field_count, ctx->fn.owner_struct->field_count);
    for (size_t i = 0; i < n; i++) {
        if (ctx->fn.flow.self_fields[i].moved != OC_MOVE_NONE) {
            oc_sema_error(ctx, span,
                          "cannot use 'self' after moving field 'self." OC_STR_FMT "'",
                          OC_STR_ARG(ctx->fn.owner_struct->fields[i].name));
            oc_sema_note(ctx, ctx->fn.flow.self_fields[i].move_span, "field moved here");
            return false;
        }
    }
    return true;
}

void oc_sema_consume_value(OcSemaCtx *ctx, const OcExpr *expr, const OcExprInfo *info) {
    if (expr == NULL || info == NULL || info->type == NULL ||
        oc_type_is_error(info->type) || !oc_type_is_owning(info->type)) {
        return;
    }
    if (!info->is_lvalue) {
        return; /* Already a freshly produced rvalue */
    }
    const OcExpr *u = oc_sema_unwrap_group(expr);
    if (u == NULL) return;

    /* 1. Direct local variable move: `x` */
    if (u->kind == OC_EXPR_IDENT && info->sym != NULL && info->sym->kind == OC_SYM_VAR &&
        info->sym->local_id != UINT32_MAX && info->sym->local_id < ctx->fn.flow.count) {
        const OcSymbol *sym = info->sym;
        OcLocalFlow *lf = &ctx->fn.flow.vars[sym->local_id];
        if (sym->is_scoped_resource) {
            oc_sema_error(ctx, expr->span,
                          "cannot move scoped resource '" OC_STR_FMT "' out of its 'with' block",
                          OC_STR_ARG(sym->name));
            oc_sema_note(ctx, sym->span,
                         "'" OC_STR_FMT "' is automatically cleaned up when its 'with' block exits",
                         OC_STR_ARG(sym->name));
            return;
        }
        if (lf->defer_consumed) {
            oc_sema_error(ctx, expr->span,
                          "cannot move '" OC_STR_FMT "' because it is consumed by 'defer' at scope exit",
                          OC_STR_ARG(sym->name));
            oc_sema_note(ctx, lf->defer_span, "deferred consumption registered here");
            return;
        }
        (void)oc_sema_check_move_while_borrowed(ctx, sym, false, OC_STR_LIT(""), expr->span);
        lf->moved = OC_MOVE_MOVED;
        lf->move_span = expr->span;
        lf->may_hold_resource = false;
        lf->known_null = false;
        lf->narrowed_type = NULL;
        lf->holds_borrow = false;
        lf->origin.loans = NULL;
        return;
    }

    /* 2. Whole `self` move */
    if (u->kind == OC_EXPR_SELF && ctx->fn.self_sym != NULL) {
        const OcSymbol *ss = ctx->fn.self_sym;
        if (ss->self_kind != OC_SELF_TAKE) {
            oc_sema_error(ctx, expr->span,
                          "cannot move out of borrowed 'self'; use 'take self' in the method signature");
            return;
        }
        (void)oc_sema_check_self_no_moved_fields(ctx, expr->span);
        if (ss->local_id != UINT32_MAX && ss->local_id < ctx->fn.flow.count) {
            OcLocalFlow *lf = &ctx->fn.flow.vars[ss->local_id];
            if (lf->defer_consumed) {
                oc_sema_error(ctx, expr->span,
                              "cannot move 'self' because it is consumed by 'defer' at scope exit");
                oc_sema_note(ctx, lf->defer_span, "deferred consumption registered here");
                return;
            }
            (void)oc_sema_check_move_while_borrowed(ctx, ss, false, OC_STR_LIT(""), expr->span);
            lf->moved = OC_MOVE_MOVED;
            lf->move_span = expr->span;
            lf->may_hold_resource = false;
            lf->holds_borrow = false;
            lf->origin.loans = NULL;
        }
        for (size_t i = 0; i < ctx->fn.flow.self_field_count; i++) {
            ctx->fn.flow.self_fields[i].moved = OC_MOVE_MOVED;
            ctx->fn.flow.self_fields[i].move_span = expr->span;
        }
        return;
    }

    /* 3. Direct field move out of `take self`: `self.field` */
    if (u->kind == OC_EXPR_FIELD && ctx->fn.self_sym != NULL &&
        ctx->fn.self_sym->self_kind == OC_SELF_TAKE && ctx->fn.owner_struct != NULL) {
        const OcExpr *ft = oc_sema_unwrap_group(u->as.field.target);
        if (ft != NULL && ft->kind == OC_EXPR_SELF) {
            size_t fidx = oc_sema_find_struct_field_idx(ctx->fn.owner_struct, u->as.field.field.name);
            if (fidx != SIZE_MAX && fidx < ctx->fn.flow.self_field_count) {
                OcSelfFieldFlow *sf = &ctx->fn.flow.self_fields[fidx];
                if (sf->defer_consumed) {
                    oc_sema_error(ctx, expr->span,
                                  "cannot move 'self." OC_STR_FMT "' because it is consumed by 'defer' at scope exit",
                                  OC_STR_ARG(u->as.field.field.name));
                    oc_sema_note(ctx, sf->defer_span, "deferred consumption registered here");
                    return;
                }
                (void)oc_sema_check_move_while_borrowed(ctx, ctx->fn.self_sym, true,
                                                        u->as.field.field.name, expr->span);
                sf->moved = OC_MOVE_MOVED;
                sf->move_span = expr->span;
                return;
            }
        }
    }

    /* 4. Raw/pointer bitwise move inside `unsafe` (e.g. `ptr[i]`, `dst.*`) */
    if (ctx->fn.unsafe_depth > 0u && info->lvalue_through_deref) {
        return;
    }

    /* 5. Disallowed move out of borrowed ref, slice, array element, or struct field */
    if (info->lvalue_through_deref) {
        oc_sema_error(ctx, expr->span,
                      "cannot move owning value of type '%s' out of a borrowed reference or slice",
                      oc_type_to_cstr(&ctx->env->res->arena, info->type));
        oc_sema_note(ctx, expr->span,
                     "borrow it instead, or use 'mem.replace' / 'mem.take' on a mutable reference");
    } else {
        oc_sema_error(ctx, expr->span,
                      "cannot partially move owning value of type '%s'",
                      oc_type_to_cstr(&ctx->env->res->arena, info->type));
        oc_sema_note(ctx, expr->span,
                     "partial moves out of fields or arrays are not allowed; use 'mem.replace' / 'mem.take', or consume the whole value");
    }
}

static void report_owning_leak(OcSemaCtx *ctx, const OcSymbol *sym, const OcLocalFlow *lf,
                               OcExitKind exit_kind, OcSpan exit_span) {
    bool maybe = (lf->moved == OC_MOVE_MAYBE || lf->init == OC_INIT_MAYBE);
    const char *verb = maybe ? "may not be consumed" : "is not consumed";
    switch (exit_kind) {
        case OC_EXIT_TRY:
            oc_sema_error(ctx, exit_span,
                          "owning variable '" OC_STR_FMT "' may be leaked if 'try' propagates an error",
                          OC_STR_ARG(sym->name));
            oc_sema_note(ctx, sym->span,
                         "'" OC_STR_FMT "' is declared here; add 'defer " OC_STR_FMT ".deinit()' or 'errdefer " OC_STR_FMT ".deinit()' before 'try', or bind it with 'with'",
                         OC_STR_ARG(sym->name), OC_STR_ARG(sym->name), OC_STR_ARG(sym->name));
            break;
        case OC_EXIT_RETURN:
            oc_sema_error(ctx, exit_span,
                          "owning variable '" OC_STR_FMT "' %s before 'return'",
                          OC_STR_ARG(sym->name), verb);
            oc_sema_note(ctx, sym->span,
                         "'" OC_STR_FMT "' is declared here; consume it, move it, or guard it with 'defer' / 'with'",
                         OC_STR_ARG(sym->name));
            break;
        case OC_EXIT_BREAK:
            oc_sema_error(ctx, exit_span,
                          "owning variable '" OC_STR_FMT "' %s before 'break'",
                          OC_STR_ARG(sym->name), verb);
            oc_sema_note(ctx, sym->span, "'" OC_STR_FMT "' is declared here", OC_STR_ARG(sym->name));
            break;
        case OC_EXIT_CONTINUE:
            oc_sema_error(ctx, exit_span,
                          "owning variable '" OC_STR_FMT "' %s before 'continue'",
                          OC_STR_ARG(sym->name), verb);
            oc_sema_note(ctx, sym->span, "'" OC_STR_FMT "' is declared here", OC_STR_ARG(sym->name));
            break;
        case OC_EXIT_SCOPE:
            oc_sema_error(ctx, exit_span,
                          "owning variable '" OC_STR_FMT "' %s before leaving this scope",
                          OC_STR_ARG(sym->name), verb);
            if (lf->moved == OC_MOVE_MAYBE) {
                oc_sema_note(ctx, lf->move_span,
                             "'" OC_STR_FMT "' is moved on one path here, but not on all paths",
                             OC_STR_ARG(sym->name));
            } else {
                oc_sema_note(ctx, sym->span,
                             "'" OC_STR_FMT "' is declared here; consume it with '.deinit()', move it, or bind with 'with' / 'defer'",
                             OC_STR_ARG(sym->name));
            }
            break;
    }
}

void oc_sema_check_scope_exit_ownership(OcSemaCtx *ctx, uint32_t min_depth, OcExitKind exit_kind,
                                       OcSpan exit_span, bool is_err_return,
                                       bool is_ambig_err_return) {
    size_t n = oc_min_size(ctx->fn.flow.count, ctx->fn.local_count);

    /* 1. On error exits (or ambiguous error-union returns), check errdefer doesn't use a moved local */
    if (is_err_return || is_ambig_err_return) {
        for (size_t i = 0; i < n; i++) {
            const OcSymbol *sym = ctx->fn.locals[i];
            if (sym == NULL || sym->scope_depth < min_depth) continue;
            const OcLocalFlow *lf = &ctx->fn.flow.vars[i];
            if (lf->errdefer_consumed && lf->errdefer_scope_depth >= min_depth &&
                lf->moved != OC_MOVE_NONE) {
                oc_sema_error(ctx, exit_span,
                              "owning variable '" OC_STR_FMT "' was moved before this error path, but 'errdefer' still consumes it",
                              OC_STR_ARG(sym->name));
                oc_sema_note(ctx, lf->move_span, "value moved here");
                oc_sema_note(ctx, lf->errdefer_span, "'errdefer' registered here");
            }
        }
        if (min_depth <= ctx->fn.scope_depth && ctx->fn.owner_struct != NULL) {
            size_t nf = oc_min_size(ctx->fn.flow.self_field_count, ctx->fn.owner_struct->field_count);
            for (size_t f = 0; f < nf; f++) {
                const OcSelfFieldFlow *sf = &ctx->fn.flow.self_fields[f];
                if (sf->errdefer_consumed && sf->errdefer_scope_depth >= min_depth &&
                    sf->moved != OC_MOVE_NONE) {
                    oc_sema_error(ctx, exit_span,
                                  "owning field 'self." OC_STR_FMT "' was moved before this error path, but 'errdefer' still consumes it",
                                  OC_STR_ARG(ctx->fn.owner_struct->fields[f].name));
                    oc_sema_note(ctx, sf->move_span, "field moved here");
                    oc_sema_note(ctx, sf->errdefer_span, "'errdefer' registered here");
                }
            }
        }
    }

    /* 2. Check every owning local leaving scope */
    for (size_t i = 0; i < n; i++) {
        const OcSymbol *sym = ctx->fn.locals[i];
        if (sym == NULL || sym->scope_depth < min_depth) continue;
        if (sym->is_self) continue; /* handled below */
        if (sym->is_scoped_resource) continue; /* `with` calls `deinit` */
        if (sym->type == NULL || oc_type_is_error(sym->type) || !oc_type_is_owning(sym->type)) {
            continue;
        }
        const OcLocalFlow *lf = &ctx->fn.flow.vars[i];
        if (lf->defer_consumed && lf->defer_scope_depth >= min_depth) continue;
        if (is_err_return && !is_ambig_err_return &&
            lf->errdefer_consumed && lf->errdefer_scope_depth >= min_depth) {
            continue;
        }
        if (lf->may_hold_resource) {
            report_owning_leak(ctx, sym, lf, exit_kind, exit_span);
        }
    }

    /* 3. Check `take self` (and its owning fields) when exiting the function */
    if (min_depth <= ctx->fn.scope_depth && ctx->fn.self_sym != NULL &&
        ctx->fn.self_sym->self_kind == OC_SELF_TAKE && ctx->fn.owner_struct != NULL &&
        ctx->fn.self_sym->type != NULL && oc_type_is_owning(ctx->fn.self_sym->type)) {
        const OcSymbol *ss = ctx->fn.self_sym;
        const OcLocalFlow *slf = (ss->local_id < ctx->fn.flow.count) ? &ctx->fn.flow.vars[ss->local_id] : NULL;
        bool whole_consumed = false;
        if (slf != NULL) {
            if (slf->moved == OC_MOVE_MOVED) whole_consumed = true;
            if (slf->defer_consumed && slf->defer_scope_depth >= min_depth) whole_consumed = true;
            if (is_err_return && !is_ambig_err_return &&
                slf->errdefer_consumed && slf->errdefer_scope_depth >= min_depth) {
                whole_consumed = true;
            }
        }
        if (!whole_consumed) {
            size_t nf = oc_min_size(ctx->fn.flow.self_field_count, ctx->fn.owner_struct->field_count);
            size_t owning_fields = 0;
            bool any_field_touched = false;
            for (size_t f = 0; f < nf; f++) {
                const OcType *fty = ctx->fn.owner_struct->fields[f].type;
                if (fty == NULL || oc_type_is_error(fty) || !oc_type_is_owning(fty)) continue;
                owning_fields++;
                const OcSelfFieldFlow *sf = &ctx->fn.flow.self_fields[f];
                if (sf->moved != OC_MOVE_NONE || sf->defer_consumed || sf->errdefer_consumed) {
                    any_field_touched = true;
                }
            }
            if (owning_fields > 0u && (ctx->fn.is_deinit || any_field_touched)) {
                for (size_t f = 0; f < nf; f++) {
                    const OcType *fty = ctx->fn.owner_struct->fields[f].type;
                    if (fty == NULL || oc_type_is_error(fty) || !oc_type_is_owning(fty)) continue;
                    const OcSelfFieldFlow *sf = &ctx->fn.flow.self_fields[f];
                    if (sf->moved == OC_MOVE_MOVED) continue;
                    if (sf->defer_consumed && sf->defer_scope_depth >= min_depth) continue;
                    if (is_err_return && !is_ambig_err_return &&
                        sf->errdefer_consumed && sf->errdefer_scope_depth >= min_depth) {
                        continue;
                    }
                    oc_sema_error(ctx, exit_span,
                                  "owning field 'self." OC_STR_FMT "' %s before exiting '" OC_STR_FMT "'",
                                  OC_STR_ARG(ctx->fn.owner_struct->fields[f].name),
                                  sf->moved == OC_MOVE_MAYBE ? "may not be consumed" : "is not consumed",
                                  OC_STR_ARG(ctx->fn.name));
                    oc_sema_note(ctx, ctx->fn.owner_struct->fields[f].span,
                                 "field '" OC_STR_FMT "' declared here",
                                 OC_STR_ARG(ctx->fn.owner_struct->fields[f].name));
                }
            } else if (!(ctx->fn.is_deinit && owning_fields == 0u)) {
                if (slf != NULL && slf->may_hold_resource) {
                    report_owning_leak(ctx, ss, slf, exit_kind, exit_span);
                }
            }
        }
    }

    /* 4. On normal block fallthrough, resolve inner-block defer/errdefer on outer locals */
    if (exit_kind == OC_EXIT_SCOPE) {
        for (size_t i = 0; i < n; i++) {
            const OcSymbol *sym = ctx->fn.locals[i];
            if (sym == NULL || sym->scope_depth >= min_depth) continue;
            OcLocalFlow *lf = &ctx->fn.flow.vars[i];
            if (lf->defer_consumed && lf->defer_scope_depth >= min_depth) {
                lf->moved = OC_MOVE_MOVED;
                lf->move_span = lf->defer_span;
                lf->may_hold_resource = false;
                lf->known_null = false;
                lf->narrowed_type = NULL;
                lf->defer_consumed = false;
            }
            if (lf->errdefer_consumed && lf->errdefer_scope_depth >= min_depth) {
                lf->errdefer_consumed = false;
            }
        }
        for (size_t f = 0; f < ctx->fn.flow.self_field_count; f++) {
            OcSelfFieldFlow *sf = &ctx->fn.flow.self_fields[f];
            if (sf->defer_consumed && sf->defer_scope_depth >= min_depth) {
                sf->moved = OC_MOVE_MOVED;
                sf->move_span = sf->defer_span;
                sf->defer_consumed = false;
            }
            if (sf->errdefer_consumed && sf->errdefer_scope_depth >= min_depth) {
                sf->errdefer_consumed = false;
            }
        }
    }
}

void oc_sema_check_try_exit_ownership(OcSemaCtx *ctx, OcSpan span) {
    if (!ctx->fn.in_fn) return;
    oc_sema_check_scope_exit_ownership(ctx, ctx->fn.scope_depth, OC_EXIT_TRY, span, true, false);
}

void oc_sema_check_scope_exit(OcSemaCtx *ctx, uint32_t min_depth, OcSpan span) {
    if (!ctx->fn.flow.terminated) {
        oc_sema_check_scope_exit_ownership(ctx, min_depth, OC_EXIT_SCOPE, span, false, false);
    }
}

void oc_sema_check_loop_backedge_ownership(OcSemaCtx *ctx, const OcFlowState *entry_flow,
                                          const OcFlowState *body_end_flow,
                                          const OcLoopTrack *track, uint32_t loop_depth,
                                          OcSpan loop_span) {
    bool has_back = false;
    OcFlowState back;
    oc_flow_init(&back);
    if (!body_end_flow->terminated) {
        oc_flow_copy(&back, body_end_flow);
        has_back = true;
    }
    if (track->has_continue) {
        if (!has_back) {
            oc_flow_copy(&back, &track->continue_flow);
            has_back = true;
        } else {
            OcFlowState merged;
            oc_flow_init(&merged);
            oc_flow_merge(ctx, &merged, &back, &track->continue_flow);
            oc_flow_copy(&back, &merged);
            oc_flow_free(&merged);
        }
    }
    if (!has_back) {
        oc_flow_free(&back);
        return;
    }

    size_t n = oc_min_size(oc_min_size(entry_flow->count, back.count), ctx->fn.local_count);
    for (size_t i = 0; i < n; i++) {
        const OcSymbol *sym = ctx->fn.locals[i];
        if (sym == NULL || sym->scope_depth >= loop_depth) continue;
        if (sym->type == NULL || oc_type_is_error(sym->type) || !oc_type_is_owning(sym->type)) {
            continue;
        }
        const OcLocalFlow *ef = &entry_flow->vars[i];
        const OcLocalFlow *bf = &back.vars[i];
        if (ef->may_hold_resource && bf->moved != OC_MOVE_NONE) {
            oc_sema_error(ctx, bf->move_span.end > bf->move_span.start ? bf->move_span : loop_span,
                          "owning variable '" OC_STR_FMT "' is moved inside loop and cannot be used on subsequent iterations",
                          OC_STR_ARG(sym->name));
            oc_sema_note(ctx, sym->span, "'" OC_STR_FMT "' is declared outside the loop here",
                         OC_STR_ARG(sym->name));
        } else if (!ef->may_hold_resource && bf->may_hold_resource) {
            oc_sema_error(ctx, loop_span,
                          "owning variable '" OC_STR_FMT "' is initialized inside loop without being consumed before the next iteration",
                          OC_STR_ARG(sym->name));
            oc_sema_note(ctx, sym->span, "'" OC_STR_FMT "' is declared outside the loop here",
                         OC_STR_ARG(sym->name));
        }
    }

    size_t nf = oc_min_size(entry_flow->self_field_count, back.self_field_count);
    if (ctx->fn.owner_struct != NULL && nf > 0u) {
        for (size_t f = 0; f < nf && f < ctx->fn.owner_struct->field_count; f++) {
            const OcType *fty = ctx->fn.owner_struct->fields[f].type;
            if (fty == NULL || !oc_type_is_owning(fty)) continue;
            if (entry_flow->self_fields[f].moved == OC_MOVE_NONE &&
                back.self_fields[f].moved != OC_MOVE_NONE) {
                oc_sema_error(ctx, back.self_fields[f].move_span,
                              "owning field 'self." OC_STR_FMT "' is moved inside loop and cannot be used on subsequent iterations",
                              OC_STR_ARG(ctx->fn.owner_struct->fields[f].name));
            }
        }
    }

    oc_flow_free(&back);
}

/* Stores a value's origin in a local's flow state; its direct root also becomes a loan
 * (typed by the local's own type), so mutation checks see it through any value shape */
void oc_flow_set_origin(OcSemaCtx *ctx, uint32_t id, OcRefOrigin o, OcSpan span) {
    if (id >= ctx->fn.flow.count) return;
    const OcType *ty = (id < ctx->fn.local_count && ctx->fn.locals[id] != NULL) ? ctx->fn.locals[id]->type : NULL;
    o.loans = oc_value_loans(ctx, o, ty, span);
    ctx->fn.flow.vars[id].origin = o;
}

void oc_sema_record_local_borrow(OcSemaCtx *ctx, uint32_t holder_id, const OcType *ty,
                                OcRefOrigin origin, OcSpan span) {
    if (holder_id >= ctx->fn.flow.count) return;
    ctx->fn.flow.vars[holder_id].holds_borrow = false;
    if (!origin.is_local || origin.local == NULL || origin.local->local_id == UINT32_MAX) {
        return;
    }
    bool is_ref = (ty->kind == OC_TY_PTR || ty->kind == OC_TY_SLICE || ty->kind == OC_TY_DYN_PTR);
    if (!is_ref) return;

    ctx->fn.flow.vars[holder_id].holds_borrow = true;
    ctx->fn.flow.vars[holder_id].borrow_is_mut = ty->as.ptr.is_mut;
    ctx->fn.flow.vars[holder_id].borrow_target_id = origin.local->local_id;
    ctx->fn.flow.vars[holder_id].borrow_has_field = origin.has_field;
    ctx->fn.flow.vars[holder_id].borrow_field = origin.field_name;
    ctx->fn.flow.vars[holder_id].borrow_span = span;
}

const OcSymbol *oc_sema_loan_root(const OcSemaCtx *ctx, const OcLoan *l) {
    return l->root_id < ctx->fn.local_count ? ctx->fn.locals[l->root_id] : NULL;
}

/* A borrow of a pointer / slice parameter (or `self` / `mut self`, which are `*Self` / `*mut Self`)
 * refers to the caller's data. By-value parameters, including `take self`, die with the call. */
static bool root_outlives_function(const OcSymbol *root) {
    if (root->is_self) {
        return root->self_kind == OC_SELF_REF || root->self_kind == OC_SELF_MUT_REF;
    }
    return root->is_param && root->type != NULL &&
           (root->type->kind == OC_TY_PTR || root->type->kind == OC_TY_SLICE ||
            root->type->kind == OC_TY_MANY_PTR || root->type->kind == OC_TY_STR ||
            root->type->kind == OC_TY_DYN_PTR);
}

static void report_temp_escape(OcSemaCtx *ctx, OcRefOrigin origin, OcSpan span, const char *how) {
    oc_sema_error(ctx, span, "reference to a temporary array %s", how);
    oc_sema_note(ctx, origin.temp_span,
                 "this array value is stored in a temporary that becomes invalid when function '"
                 OC_STR_FMT "' returns; copy it into storage that outlives the function",
                 OC_STR_ARG(ctx->fn.name));
}

void oc_sema_check_escape_return(OcSemaCtx *ctx, OcRefOrigin origin, OcSpan span) {
    if (ctx->fn.unsafe_depth > 0u) return;
    if (origin.is_temp) {
        report_temp_escape(ctx, origin, span, "escapes the function");
        return;
    }
    if (!origin.is_local || origin.local == NULL) {
        for (const OcLoan *l = origin.loans; l != NULL; l = l->next) {
            if (l->is_deref) continue;
            const OcSymbol *root = oc_sema_loan_root(ctx, l);
            if (root == NULL || root_outlives_function(root)) continue;
            /* A by-value parameter is a shallow copy: memory it merely refers to outlives it */
            if ((root->is_param || root->is_self) && !l->is_storage) continue;
            oc_sema_error(ctx, span,
                          "returned value borrows %s '" OC_STR_FMT "', which does not outlive function '" OC_STR_FMT "'",
                          root->is_scoped_resource ? "scoped resource" : "local variable",
                          OC_STR_ARG(root->name), OC_STR_ARG(ctx->fn.name));
            oc_sema_note(ctx, l->span, "borrow of '" OC_STR_FMT "' created here", OC_STR_ARG(root->name));
            return;
        }
        return;
    }
    if (origin.local->is_scoped_resource) {
        oc_sema_error(ctx, span,
                      "reference allocated from scoped arena '" OC_STR_FMT "' escapes function '" OC_STR_FMT "'",
                      OC_STR_ARG(origin.local->name), OC_STR_ARG(ctx->fn.name));
        oc_sema_note(ctx, origin.local->span,
                     "scoped arena '" OC_STR_FMT "' is destroyed when its 'with' block exits",
                     OC_STR_ARG(origin.local->name));
        return;
    }
    oc_sema_error(ctx, span,
                  "reference to local variable '" OC_STR_FMT "' escapes function '" OC_STR_FMT "'",
                  OC_STR_ARG(origin.local->name), OC_STR_ARG(ctx->fn.name));
    oc_sema_note(ctx, origin.local->span,
                 "local variable '" OC_STR_FMT "' is allocated on the stack here and becomes invalid on return",
                 OC_STR_ARG(origin.local->name));
}

void oc_sema_check_escape_assign(OcSemaCtx *ctx, uint32_t target_depth, const OcSymbol *target_sym,
                                 bool target_through_deref, OcRefOrigin rhs_origin, OcSpan span) {
    if (ctx->fn.unsafe_depth > 0u) return;
    if (target_through_deref && rhs_origin.is_temp) {
        report_temp_escape(ctx, rhs_origin, span, "escapes through pointer or slice assignment");
        return;
    }
    if (!rhs_origin.is_local || rhs_origin.local == NULL) {
        for (const OcLoan *l = rhs_origin.loans; l != NULL; l = l->next) {
            if (l->is_deref) continue;
            const OcSymbol *root = oc_sema_loan_root(ctx, l);
            if (root == NULL) continue;
            bool escapes = target_through_deref ? !root_outlives_function(root)
                                                : root->scope_depth > target_depth;
            if (!escapes) continue;
            oc_sema_error(ctx, span,
                          "assigned value borrows '" OC_STR_FMT "', which does not live as long as the %s",
                          OC_STR_ARG(root->name), target_through_deref ? "pointer target" : "assigned variable");
            oc_sema_note(ctx, l->span, "borrow of '" OC_STR_FMT "' created here", OC_STR_ARG(root->name));
            return;
        }
        return;
    }
    if (target_through_deref) {
        oc_sema_error(ctx, span,
                      "reference %s'" OC_STR_FMT "' escapes through pointer or slice assignment",
                      rhs_origin.local->is_scoped_resource ? "from scoped arena " : "to local variable ",
                      OC_STR_ARG(rhs_origin.local->name));
        oc_sema_note(ctx, rhs_origin.local->span,
                     "%s '" OC_STR_FMT "' declared here",
                     rhs_origin.local->is_scoped_resource ? "scoped arena" : "local variable",
                     OC_STR_ARG(rhs_origin.local->name));
        return;
    }
    if (rhs_origin.scope_depth > target_depth) {
        if (rhs_origin.local->is_scoped_resource) {
            if (target_sym != NULL) {
                oc_sema_error(ctx, span,
                              "reference allocated from scoped arena '" OC_STR_FMT "' escapes its 'with' scope into '" OC_STR_FMT "'",
                              OC_STR_ARG(rhs_origin.local->name), OC_STR_ARG(target_sym->name));
            } else {
                oc_sema_error(ctx, span,
                              "reference allocated from scoped arena '" OC_STR_FMT "' escapes its 'with' scope",
                              OC_STR_ARG(rhs_origin.local->name));
            }
            oc_sema_note(ctx, rhs_origin.local->span,
                         "scoped arena '" OC_STR_FMT "' is destroyed when its 'with' block exits",
                         OC_STR_ARG(rhs_origin.local->name));
            return;
        }
        if (target_sym != NULL) {
            oc_sema_error(ctx, span,
                          "reference to local variable '" OC_STR_FMT "' escapes its enclosing scope into '" OC_STR_FMT "'",
                          OC_STR_ARG(rhs_origin.local->name), OC_STR_ARG(target_sym->name));
        } else {
            oc_sema_error(ctx, span,
                          "reference to local variable '" OC_STR_FMT "' escapes its enclosing scope",
                          OC_STR_ARG(rhs_origin.local->name));
        }
        oc_sema_note(ctx, rhs_origin.local->span,
                     "local variable '" OC_STR_FMT "' declared in inner scope here",
                     OC_STR_ARG(rhs_origin.local->name));
    }
}


/* --- Call-Site Argument Aliasing Tracker --- */

static bool call_borrows_overlap(const OcCallArgBorrow *a, const OcCallArgBorrow *b) {
    if (a->root_id != b->root_id) return false;
    /* Several entries of one argument (its direct root and its loans) never conflict */
    if (a->span.start == b->span.start && a->span.end == b->span.end) return false;
    if (!a->is_mut && !b->is_mut) return false;
    if (a->has_field && b->has_field && !oc_str_eq(a->field, b->field)) {
        return false;
    }
    return true;
}

void oc_sema_check_call_arg_aliasing(OcSemaCtx *ctx, const OcCallArgBorrow *borrows, size_t count) {
    if (ctx->fn.unsafe_depth > 0u || count < 2u) return;
    for (size_t i = 0; i < count; i++) {
        for (size_t j = i + 1u; j < count; j++) {
            if (call_borrows_overlap(&borrows[i], &borrows[j])) {
                if (borrows[i].is_mut && borrows[j].is_mut) {
                    oc_sema_error(ctx, borrows[j].span,
                                  "overlapping mutable alias of '" OC_STR_FMT "' in call arguments",
                                  OC_STR_ARG(borrows[j].root_name));
                } else {
                    oc_sema_error(ctx, borrows[j].span,
                                  "'" OC_STR_FMT "' cannot be borrowed both mutably and immutably in the same call",
                                  OC_STR_ARG(borrows[j].root_name));
                }
                oc_sema_note(ctx, borrows[i].span, "previous borrow of '" OC_STR_FMT "' occurs here",
                             OC_STR_ARG(borrows[i].root_name));
                return;
            }
        }
    }
}

void oc_sema_call_borrow_push(OcSemaCtx *ctx, OcCallBorrowList *list, OcCallArgBorrow b) {
    if (list->count >= list->cap) {
        size_t nc = list->cap == 0 ? 8u : list->cap * 2u;
        OcCallArgBorrow *next = OC_ARENA_NEW_ARRAY(&ctx->env->res->arena, OcCallArgBorrow, nc);
        OC_ASSERT(next != NULL);
        if (list->count > 0) memcpy(next, list->items, list->count * sizeof(OcCallArgBorrow));
        list->items = next;
        list->cap = nc;
    }
    list->items[list->count++] = b;
}

/* Records what an argument borrows: for the same-call aliasing check (`buf.push_str(buf.as_str())`)
 * and, through `*result_loans`, for the call's result, which may hold any of those references. */
void oc_sema_record_arg_borrow_if_any(OcSemaCtx *ctx, const OcExprInfo *arg_info, const OcType *param_ty,
                                     OcSpan arg_span, OcCallBorrowList *borrows,
                                     const OcLoan **result_loans) {
    if (param_ty == NULL) return;
    const OcLoan *loans = oc_value_loans(ctx, arg_info->origin, param_ty, arg_span);
    *result_loans = oc_loans_merge(ctx, *result_loans, loans);
    for (const OcLoan *l = arg_info->origin.loans; l != NULL; l = l->next) {
        /* A copy of a pointer doesn't conflict with mutating through it; a reborrow into memory
         * its target owns does (`p.push_all(p.as_slice())`) */
        if (l->is_deref && !l->is_owned) continue;
        if (oc_type_can_hold_ref(param_ty) && l->root_id < ctx->fn.local_count && ctx->fn.locals[l->root_id] != NULL) {
            oc_sema_call_borrow_push(ctx, borrows, (OcCallArgBorrow){
                .root_id = l->root_id,
                .has_field = l->has_field,
                .field = l->field,
                .is_mut = l->is_mut && !l->is_deref,
                .span = arg_span,
                .root_name = ctx->fn.locals[l->root_id]->name
            });
        }
    }
    bool param_is_mut_ref = (param_ty->kind == OC_TY_PTR && param_ty->as.ptr.is_mut) ||
                            (param_ty->kind == OC_TY_SLICE && param_ty->as.ptr.is_mut) ||
                            (param_ty->kind == OC_TY_DYN_PTR && param_ty->as.ptr.is_mut);
    bool param_is_ref = param_is_mut_ref ||
                        param_ty->kind == OC_TY_PTR ||
                        param_ty->kind == OC_TY_SLICE ||
                        param_ty->kind == OC_TY_DYN_PTR;
    if (!param_is_ref) return;

    if (arg_info->origin.is_local && arg_info->origin.local != NULL &&
        arg_info->origin.local->local_id != UINT32_MAX) {
        oc_sema_call_borrow_push(ctx, borrows, (OcCallArgBorrow){
            .root_id = arg_info->origin.local->local_id,
            .has_field = arg_info->origin.has_field,
            .field = arg_info->origin.field_name,
            .is_mut = param_is_mut_ref,
            .span = arg_span,
            .root_name = arg_info->origin.local->name
        });
    } else if (arg_info->sym != NULL && arg_info->sym->local_id != UINT32_MAX &&
               (arg_info->type->kind == OC_TY_PTR || arg_info->type->kind == OC_TY_SLICE ||
                arg_info->type->kind == OC_TY_DYN_PTR)) {
        /* Passing the same slice/pointer variable twice (e.g. copy_slice(buf, buf)) */
        oc_sema_call_borrow_push(ctx, borrows, (OcCallArgBorrow){
            .root_id = arg_info->sym->local_id,
            .has_field = false,
            .field = OC_STR_LIT(""),
            .is_mut = param_is_mut_ref,
            .span = arg_span,
            .root_name = arg_info->sym->name
        });
    }
}


bool oc_sema_root_outlives_function(const OcSymbol *root) {
    return root != NULL && root_outlives_function(root);
}

/* --- Reborrows Through Pointer Locals --- */

static bool is_ref_type(const OcType *t) {
    if (t != NULL && t->kind == OC_TY_OPTIONAL) t = t->as.optional.inner;
    return t != NULL && (t->kind == OC_TY_PTR || t->kind == OC_TY_SLICE || t->kind == OC_TY_DYN_PTR);
}

/* A local whose value refers to memory elsewhere: a pointer, slice or `dyn` pointer local
 * (optionals included), or a `self` / `mut self` receiver */
bool oc_sema_is_ref_local(const OcSymbol *sym) {
    if (sym == NULL || sym->local_id == UINT32_MAX) return false;
    if (sym->is_self) return sym->self_kind == OC_SELF_REF || sym->self_kind == OC_SELF_MUT_REF;
    return is_ref_type(sym->type);
}

const OcLoan *oc_loans_add_deref(OcSemaCtx *ctx, const OcLoan *list, const OcSymbol *ptr, bool owned,
                                 bool has_field, OcStr field, OcSpan span) {
    if (!oc_sema_is_ref_local(ptr)) return list;
    OcLoan probe = { .root_id = ptr->local_id, .is_mut = false, .is_storage = false, .is_deref = true,
                     .is_owned = owned, .has_field = has_field, .field = field, .span = span, .next = NULL };
    if (loans_contain(list, &probe)) return list;
    OcLoan *n = OC_ARENA_NEW(&ctx->env->res->arena, OcLoan);
    OC_ASSERT(n != NULL);
    *n = probe;
    n->next = list;
    return n;
}

/* Narrows the field-less reborrows of `ptr_id` in `list` to `field` (a value read as `p.field`) */
const OcLoan *oc_loans_set_deref_field(OcSemaCtx *ctx, const OcLoan *list, uint32_t ptr_id, OcStr field) {
    bool any = false;
    for (const OcLoan *l = list; l != NULL; l = l->next) {
        if (l->is_deref && l->root_id == ptr_id && !l->has_field) { any = true; break; }
    }
    if (!any) return list;
    const OcLoan *out = NULL;
    for (const OcLoan *l = list; l != NULL; l = l->next) {
        OcLoan copy = *l;
        if (copy.is_deref && copy.root_id == ptr_id && !copy.has_field) {
            copy.has_field = true;
            copy.field = field;
        }
        if (loans_contain(out, &copy)) continue;
        OcLoan *n = OC_ARENA_NEW(&ctx->env->res->arena, OcLoan);
        OC_ASSERT(n != NULL);
        *n = copy;
        n->next = out;
        out = n;
    }
    return out;
}

const OcLoan *oc_loans_mark_owned(OcSemaCtx *ctx, const OcLoan *list, const OcType *ty,
                                  bool (*may_point_into)(OcSemaCtx *, const OcSymbol *, const OcType *)) {
    bool any = false;
    for (const OcLoan *l = list; l != NULL && !any; l = l->next) {
        if (l->is_deref && !l->is_owned) {
            const OcSymbol *p = oc_sema_loan_root(ctx, l);
            any = p != NULL && may_point_into(ctx, p, ty);
        }
    }
    if (!any) return list;
    const OcLoan *out = NULL;
    for (const OcLoan *l = list; l != NULL; l = l->next) {
        OcLoan copy = *l;
        if (copy.is_deref && !copy.is_owned) {
            const OcSymbol *p = oc_sema_loan_root(ctx, &copy);
            if (p != NULL && may_point_into(ctx, p, ty)) copy.is_owned = true;
        }
        if (loans_contain(out, &copy)) continue;
        OcLoan *n = OC_ARENA_NEW(&ctx->env->res->arena, OcLoan);
        OC_ASSERT(n != NULL);
        *n = copy;
        n->next = out;
        out = n;
    }
    return out;
}

/* Holds only copies of pointers (or references into their targets' own storage): mutating
 * through those pointers leaves it valid */
static bool holds_only_copies(const OcLocalFlow *lf) {
    bool any_deref = false;
    for (const OcLoan *l = lf->origin.loans; l != NULL; l = l->next) {
        if (!l->is_deref) continue;
        if (l->is_owned) return false;
        any_deref = true;
    }
    return any_deref;
}

/* `id` is the reference being used, or one it was derived from */
static bool is_ancestor_of_use(const OcRefOrigin *target, const OcSymbol *base, uint32_t id) {
    if (base != NULL && base->local_id == id) return true;
    for (const OcLoan *l = target->loans; l != NULL; l = l->next) {
        if (l->is_deref && l->root_id == id) return true;
    }
    return false;
}

/* Finds a live local, other than the reference in use and those it was derived from, holding
 * a loan on `root_id` (`deref`: a reborrow through pointer local `root_id`) */
static const OcSymbol *find_conflicting_holder(OcSemaCtx *ctx, uint32_t root_id, bool deref,
                                               bool has_field, OcStr field,
                                               const OcRefOrigin *target, const OcSymbol *base,
                                               OcSpan *out_span) {
    size_t n = oc_min_size(ctx->fn.flow.count, ctx->fn.local_count);
    for (size_t i = 0; i < n; i++) {
        if (i == root_id || ctx->fn.locals[i] == NULL) continue;
        if (is_ancestor_of_use(target, base, (uint32_t)i)) continue;
        const OcLocalFlow *lf = &ctx->fn.flow.vars[i];
        if (!deref && holds_only_copies(lf)) continue;
        if (!deref && lf->holds_borrow && lf->borrow_target_id == root_id &&
            fields_overlap(has_field, field, lf->borrow_has_field, lf->borrow_field)) {
            *out_span = lf->borrow_span;
            return ctx->fn.locals[i];
        }
        for (const OcLoan *l = lf->origin.loans; l != NULL; l = l->next) {
            if (l->root_id != root_id || l->is_deref != deref) continue;
            if (deref && !l->is_owned) continue;
            if (!fields_overlap(has_field, field, l->has_field, l->field)) continue;
            *out_span = l->span;
            return ctx->fn.locals[i];
        }
    }
    return NULL;
}

static void report_mut_use_conflict(OcSemaCtx *ctx, const OcSymbol *base, const OcSymbol *root,
                                    const OcSymbol *holder, OcSpan holder_span, OcSpan span) {
    if (root != NULL && (base == NULL || root != base)) {
        if (base != NULL) {
            oc_sema_error(ctx, span,
                          "cannot mutate '" OC_STR_FMT "' through '" OC_STR_FMT "' while '" OC_STR_FMT "' holds a borrow of it",
                          OC_STR_ARG(root->name), OC_STR_ARG(base->name), OC_STR_ARG(holder->name));
        } else {
            oc_sema_error(ctx, span,
                          "cannot mutate '" OC_STR_FMT "' through this reference while '" OC_STR_FMT "' holds a borrow of it",
                          OC_STR_ARG(root->name), OC_STR_ARG(holder->name));
        }
        oc_sema_note(ctx, holder_span, "borrow of '" OC_STR_FMT "' held by '" OC_STR_FMT "' created here",
                     OC_STR_ARG(root->name), OC_STR_ARG(holder->name));
    } else {
        oc_sema_error(ctx, span,
                      "cannot mutate through '" OC_STR_FMT "' while '" OC_STR_FMT "' holds a borrow derived from it",
                      OC_STR_ARG(base->name), OC_STR_ARG(holder->name));
        oc_sema_note(ctx, holder_span, "'" OC_STR_FMT "' borrows through '" OC_STR_FMT "' here",
                     OC_STR_ARG(holder->name), OC_STR_ARG(base->name));
    }
    oc_sema_note(ctx, span, "the call may reallocate or free memory that '" OC_STR_FMT "' points into",
                 OC_STR_ARG(holder->name));
}

void oc_sema_check_mut_use_through(OcSemaCtx *ctx, const OcSymbol *base, bool base_is_ref,
                                   bool has_field, OcStr field, OcRefOrigin target, OcSpan span) {
    if (ctx->fn.unsafe_depth > 0u) return;
    OcSpan hs = span;
    /* Values derived through the pointer itself (`let s = p.as_slice()`) */
    if (base != NULL && base_is_ref && oc_sema_is_ref_local(base)) {
        const OcSymbol *holder = find_conflicting_holder(ctx, base->local_id, true, has_field, field,
                                                         &target, base, &hs);
        if (holder != NULL) {
            report_mut_use_conflict(ctx, base, NULL, holder, hs, span);
            return;
        }
    }
    /* Other values borrowing the locals the reference points to */
    if (target.is_local && target.local != NULL && target.local->local_id != UINT32_MAX) {
        const OcSymbol *holder = find_conflicting_holder(ctx, target.local->local_id, false,
                                                         target.has_field, target.field_name,
                                                         &target, base, &hs);
        if (holder != NULL) {
            report_mut_use_conflict(ctx, base, target.local, holder, hs, span);
            return;
        }
    }
    for (const OcLoan *l = target.loans; l != NULL; l = l->next) {
        if (l->is_deref || !l->is_mut) continue;
        const OcSymbol *root = oc_sema_loan_root(ctx, l);
        if (root == NULL) continue;
        const OcSymbol *holder = find_conflicting_holder(ctx, l->root_id, false, l->has_field, l->field,
                                                         &target, base, &hs);
        if (holder != NULL) {
            report_mut_use_conflict(ctx, base, root, holder, hs, span);
            return;
        }
    }
}
