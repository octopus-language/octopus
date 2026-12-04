#include "sema/sema_internal.h"
#include "sema/comptime.h"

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

static void oc_flow_ensure_self_fields(OcFlowState *f, size_t count) {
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
           a->has_field == b->has_field &&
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
        OcLoan *n = OC_ARENA_NEW(&ctx->res->arena, OcLoan);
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
    OcLoan *n = OC_ARENA_NEW(&ctx->res->arena, OcLoan);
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
            if (l->root_id == o.local->local_id) return out;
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
    size_t n = oc_min_size(ctx->flow.count, ctx->local_count);
    for (size_t i = 0; i < n; i++) {
        if (ctx->locals[i] != NULL && ctx->locals[i]->scope_depth >= min_depth) {
            ctx->flow.vars[i].holds_borrow = false;
            ctx->flow.vars[i].origin.loans = NULL;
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
    size_t n = oc_min_size(ctx->flow.count, ctx->local_count);
    for (size_t i = 0; i < n; i++) {
        if (i == root->local_id || ctx->locals[i] == NULL) continue;
        for (const OcLoan *l = ctx->flow.vars[i].origin.loans; l != NULL; l = l->next) {
            if (l->root_id != root->local_id) continue;
            if (only_mut && !l->is_mut) continue;
            if (!fields_overlap(has_field, field, l->has_field, l->field)) continue;
            *out_loan = l;
            return ctx->locals[i];
        }
    }
    return NULL;
}

bool oc_sema_check_borrow(OcSemaCtx *ctx, const OcSymbol *root, bool has_field, OcStr field,
                          bool is_mut, OcSpan span) {
    if (ctx->unsafe_depth > 0u || root == NULL || root->local_id == UINT32_MAX) {
        return true;
    }

    size_t n = oc_min_size(ctx->flow.count, ctx->local_count);
    for (size_t i = 0; i < n; i++) {
        const OcLocalFlow *lf = &ctx->flow.vars[i];
        if (!lf->holds_borrow || lf->borrow_target_id != root->local_id) {
            continue;
        }
        if (!fields_overlap(has_field, field, lf->borrow_has_field, lf->borrow_field)) {
            continue;
        }
        if (is_mut || lf->borrow_is_mut) {
            const OcSymbol *holder = ctx->locals[i];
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

static bool check_direct_mutation_while_borrowed(OcSemaCtx *ctx, const OcSymbol *root,
                                               bool has_field, OcStr field, OcSpan span) {
    if (ctx->unsafe_depth > 0u || root == NULL || root->local_id == UINT32_MAX) {
        return true;
    }
    size_t n = oc_min_size(ctx->flow.count, ctx->local_count);
    for (size_t i = 0; i < n; i++) {
        const OcLocalFlow *lf = &ctx->flow.vars[i];
        if (!lf->holds_borrow || lf->borrow_target_id != root->local_id) {
            continue;
        }
        if (!fields_overlap(has_field, field, lf->borrow_has_field, lf->borrow_field)) {
            continue;
        }
        const OcSymbol *holder = ctx->locals[i];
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

static const OcExpr *unwrap_group_expr(const OcExpr *e);

bool oc_sema_check_move_while_borrowed(OcSemaCtx *ctx, const OcSymbol *root,
                                       bool has_field, OcStr field, OcSpan span) {
    if (ctx->unsafe_depth > 0u || root == NULL || root->local_id == UINT32_MAX) {
        return true;
    }
    size_t n = oc_min_size(ctx->flow.count, ctx->local_count);
    for (size_t i = 0; i < n; i++) {
        const OcLocalFlow *lf = &ctx->flow.vars[i];
        if (!lf->holds_borrow || lf->borrow_target_id != root->local_id) {
            continue;
        }
        if (!fields_overlap(has_field, field, lf->borrow_has_field, lf->borrow_field)) {
            continue;
        }
        const OcSymbol *holder = ctx->locals[i];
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
    if (ctx->current_struct == NULL || ctx->flow.self_field_count == 0u) return true;
    size_t n = oc_min_size(ctx->flow.self_field_count, ctx->current_struct->field_count);
    for (size_t i = 0; i < n; i++) {
        if (ctx->flow.self_fields[i].moved != OC_MOVE_NONE) {
            oc_sema_error(ctx, span,
                          "cannot use 'self' after moving field 'self." OC_STR_FMT "'",
                          OC_STR_ARG(ctx->current_struct->fields[i].name));
            oc_sema_note(ctx, ctx->flow.self_fields[i].move_span, "field moved here");
            return false;
        }
    }
    return true;
}

static size_t find_struct_field_idx(const OcStructInfo *si, OcStr name) {
    if (si == NULL) return SIZE_MAX;
    for (size_t i = 0; i < si->field_count; i++) {
        if (oc_str_eq(si->fields[i].name, name)) return i;
    }
    return SIZE_MAX;
}

void oc_sema_consume_value(OcSemaCtx *ctx, const OcExpr *expr, const OcExprInfo *info) {
    if (expr == NULL || info == NULL || info->type == NULL ||
        oc_type_is_error(info->type) || !oc_type_is_owning(info->type)) {
        return;
    }
    if (!info->is_lvalue) {
        return; /* Already a freshly produced rvalue */
    }
    const OcExpr *u = unwrap_group_expr(expr);
    if (u == NULL) return;

    /* 1. Direct local variable move: `x` */
    if (u->kind == OC_EXPR_IDENT && info->sym != NULL && info->sym->kind == OC_SYM_VAR &&
        info->sym->local_id != UINT32_MAX && info->sym->local_id < ctx->flow.count) {
        const OcSymbol *sym = info->sym;
        OcLocalFlow *lf = &ctx->flow.vars[sym->local_id];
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
    if (u->kind == OC_EXPR_SELF && ctx->current_self_sym != NULL) {
        const OcSymbol *ss = ctx->current_self_sym;
        if (ss->self_kind != OC_SELF_TAKE) {
            oc_sema_error(ctx, expr->span,
                          "cannot move out of borrowed 'self'; use 'take self' in the method signature");
            return;
        }
        (void)oc_sema_check_self_no_moved_fields(ctx, expr->span);
        if (ss->local_id != UINT32_MAX && ss->local_id < ctx->flow.count) {
            OcLocalFlow *lf = &ctx->flow.vars[ss->local_id];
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
        for (size_t i = 0; i < ctx->flow.self_field_count; i++) {
            ctx->flow.self_fields[i].moved = OC_MOVE_MOVED;
            ctx->flow.self_fields[i].move_span = expr->span;
        }
        return;
    }

    /* 3. Direct field move out of `take self`: `self.field` */
    if (u->kind == OC_EXPR_FIELD && ctx->current_self_sym != NULL &&
        ctx->current_self_sym->self_kind == OC_SELF_TAKE && ctx->current_struct != NULL) {
        const OcExpr *ft = unwrap_group_expr(u->as.field.target);
        if (ft != NULL && ft->kind == OC_EXPR_SELF) {
            size_t fidx = find_struct_field_idx(ctx->current_struct, u->as.field.field.name);
            if (fidx != SIZE_MAX && fidx < ctx->flow.self_field_count) {
                OcSelfFieldFlow *sf = &ctx->flow.self_fields[fidx];
                if (sf->defer_consumed) {
                    oc_sema_error(ctx, expr->span,
                                  "cannot move 'self." OC_STR_FMT "' because it is consumed by 'defer' at scope exit",
                                  OC_STR_ARG(u->as.field.field.name));
                    oc_sema_note(ctx, sf->defer_span, "deferred consumption registered here");
                    return;
                }
                (void)oc_sema_check_move_while_borrowed(ctx, ctx->current_self_sym, true,
                                                        u->as.field.field.name, expr->span);
                sf->moved = OC_MOVE_MOVED;
                sf->move_span = expr->span;
                return;
            }
        }
    }

    /* 4. Raw/pointer bitwise move inside `unsafe` (e.g. `ptr[i]`, `dst.*`) */
    if (ctx->unsafe_depth > 0u && info->lvalue_through_deref) {
        return;
    }

    /* 5. Disallowed move out of borrowed ref, slice, array element, or struct field */
    if (info->lvalue_through_deref) {
        oc_sema_error(ctx, expr->span,
                      "cannot move owning value of type '%s' out of a borrowed reference or slice",
                      oc_type_to_cstr(&ctx->res->arena, info->type));
        oc_sema_note(ctx, expr->span,
                     "borrow it instead, or use 'mem.replace' / 'mem.take' on a mutable reference");
    } else {
        oc_sema_error(ctx, expr->span,
                      "cannot partially move owning value of type '%s'",
                      oc_type_to_cstr(&ctx->res->arena, info->type));
        oc_sema_note(ctx, expr->span,
                     "partial moves out of fields or arrays are not allowed; use 'mem.replace' / 'mem.take', or consume the whole value");
    }
}

typedef enum {
    OC_EXIT_SCOPE = 0,
    OC_EXIT_RETURN,
    OC_EXIT_BREAK,
    OC_EXIT_CONTINUE,
    OC_EXIT_TRY
} OcExitKind;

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

static void check_scope_exit_ownership(OcSemaCtx *ctx, uint32_t min_depth, OcExitKind exit_kind,
                                       OcSpan exit_span, bool is_err_return,
                                       bool is_ambig_err_return) {
    size_t n = oc_min_size(ctx->flow.count, ctx->local_count);

    /* 1. On error exits (or ambiguous error-union returns), check errdefer doesn't use a moved local */
    if (is_err_return || is_ambig_err_return) {
        for (size_t i = 0; i < n; i++) {
            const OcSymbol *sym = ctx->locals[i];
            if (sym == NULL || sym->scope_depth < min_depth) continue;
            const OcLocalFlow *lf = &ctx->flow.vars[i];
            if (lf->errdefer_consumed && lf->errdefer_scope_depth >= min_depth &&
                lf->moved != OC_MOVE_NONE) {
                oc_sema_error(ctx, exit_span,
                              "owning variable '" OC_STR_FMT "' was moved before this error path, but 'errdefer' still consumes it",
                              OC_STR_ARG(sym->name));
                oc_sema_note(ctx, lf->move_span, "value moved here");
                oc_sema_note(ctx, lf->errdefer_span, "'errdefer' registered here");
            }
        }
        if (min_depth <= ctx->fn_scope_depth && ctx->current_struct != NULL) {
            size_t nf = oc_min_size(ctx->flow.self_field_count, ctx->current_struct->field_count);
            for (size_t f = 0; f < nf; f++) {
                const OcSelfFieldFlow *sf = &ctx->flow.self_fields[f];
                if (sf->errdefer_consumed && sf->errdefer_scope_depth >= min_depth &&
                    sf->moved != OC_MOVE_NONE) {
                    oc_sema_error(ctx, exit_span,
                                  "owning field 'self." OC_STR_FMT "' was moved before this error path, but 'errdefer' still consumes it",
                                  OC_STR_ARG(ctx->current_struct->fields[f].name));
                    oc_sema_note(ctx, sf->move_span, "field moved here");
                    oc_sema_note(ctx, sf->errdefer_span, "'errdefer' registered here");
                }
            }
        }
    }

    /* 2. Check every owning local leaving scope */
    for (size_t i = 0; i < n; i++) {
        const OcSymbol *sym = ctx->locals[i];
        if (sym == NULL || sym->scope_depth < min_depth) continue;
        if (sym->is_self) continue; /* handled below */
        if (sym->is_scoped_resource) continue; /* `with` calls `deinit` */
        if (sym->type == NULL || oc_type_is_error(sym->type) || !oc_type_is_owning(sym->type)) {
            continue;
        }
        const OcLocalFlow *lf = &ctx->flow.vars[i];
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
    if (min_depth <= ctx->fn_scope_depth && ctx->current_self_sym != NULL &&
        ctx->current_self_sym->self_kind == OC_SELF_TAKE && ctx->current_struct != NULL &&
        ctx->current_self_sym->type != NULL && oc_type_is_owning(ctx->current_self_sym->type)) {
        const OcSymbol *ss = ctx->current_self_sym;
        const OcLocalFlow *slf = (ss->local_id < ctx->flow.count) ? &ctx->flow.vars[ss->local_id] : NULL;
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
            size_t nf = oc_min_size(ctx->flow.self_field_count, ctx->current_struct->field_count);
            size_t owning_fields = 0;
            bool any_field_touched = false;
            for (size_t f = 0; f < nf; f++) {
                const OcType *fty = ctx->current_struct->fields[f].type;
                if (fty == NULL || oc_type_is_error(fty) || !oc_type_is_owning(fty)) continue;
                owning_fields++;
                const OcSelfFieldFlow *sf = &ctx->flow.self_fields[f];
                if (sf->moved != OC_MOVE_NONE || sf->defer_consumed || sf->errdefer_consumed) {
                    any_field_touched = true;
                }
            }
            if (owning_fields > 0u && (ctx->current_fn_is_deinit || any_field_touched)) {
                for (size_t f = 0; f < nf; f++) {
                    const OcType *fty = ctx->current_struct->fields[f].type;
                    if (fty == NULL || oc_type_is_error(fty) || !oc_type_is_owning(fty)) continue;
                    const OcSelfFieldFlow *sf = &ctx->flow.self_fields[f];
                    if (sf->moved == OC_MOVE_MOVED) continue;
                    if (sf->defer_consumed && sf->defer_scope_depth >= min_depth) continue;
                    if (is_err_return && !is_ambig_err_return &&
                        sf->errdefer_consumed && sf->errdefer_scope_depth >= min_depth) {
                        continue;
                    }
                    oc_sema_error(ctx, exit_span,
                                  "owning field 'self." OC_STR_FMT "' %s before exiting '" OC_STR_FMT "'",
                                  OC_STR_ARG(ctx->current_struct->fields[f].name),
                                  sf->moved == OC_MOVE_MAYBE ? "may not be consumed" : "is not consumed",
                                  OC_STR_ARG(ctx->current_fn_name));
                    oc_sema_note(ctx, ctx->current_struct->fields[f].span,
                                 "field '" OC_STR_FMT "' declared here",
                                 OC_STR_ARG(ctx->current_struct->fields[f].name));
                }
            } else if (!(ctx->current_fn_is_deinit && owning_fields == 0u)) {
                if (slf != NULL && slf->may_hold_resource) {
                    report_owning_leak(ctx, ss, slf, exit_kind, exit_span);
                }
            }
        }
    }

    /* 4. On normal block fallthrough, resolve inner-block defer/errdefer on outer locals */
    if (exit_kind == OC_EXIT_SCOPE) {
        for (size_t i = 0; i < n; i++) {
            const OcSymbol *sym = ctx->locals[i];
            if (sym == NULL || sym->scope_depth >= min_depth) continue;
            OcLocalFlow *lf = &ctx->flow.vars[i];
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
        for (size_t f = 0; f < ctx->flow.self_field_count; f++) {
            OcSelfFieldFlow *sf = &ctx->flow.self_fields[f];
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
    if (!ctx->in_fn) return;
    check_scope_exit_ownership(ctx, ctx->fn_scope_depth, OC_EXIT_TRY, span, true, false);
}

void oc_sema_check_scope_exit(OcSemaCtx *ctx, uint32_t min_depth, OcSpan span) {
    if (!ctx->flow.terminated) {
        check_scope_exit_ownership(ctx, min_depth, OC_EXIT_SCOPE, span, false, false);
    }
}

static void check_loop_backedge_ownership(OcSemaCtx *ctx, const OcFlowState *entry_flow,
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

    size_t n = oc_min_size(oc_min_size(entry_flow->count, back.count), ctx->local_count);
    for (size_t i = 0; i < n; i++) {
        const OcSymbol *sym = ctx->locals[i];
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
    if (ctx->current_struct != NULL && nf > 0u) {
        for (size_t f = 0; f < nf && f < ctx->current_struct->field_count; f++) {
            const OcType *fty = ctx->current_struct->fields[f].type;
            if (fty == NULL || !oc_type_is_owning(fty)) continue;
            if (entry_flow->self_fields[f].moved == OC_MOVE_NONE &&
                back.self_fields[f].moved != OC_MOVE_NONE) {
                oc_sema_error(ctx, back.self_fields[f].move_span,
                              "owning field 'self." OC_STR_FMT "' is moved inside loop and cannot be used on subsequent iterations",
                              OC_STR_ARG(ctx->current_struct->fields[f].name));
            }
        }
    }

    oc_flow_free(&back);
}

/* Stores a value's origin in a local's flow state; its direct root also becomes a loan
 * (typed by the local's own type), so mutation checks see it through any value shape */
static void oc_flow_set_origin(OcSemaCtx *ctx, uint32_t id, OcRefOrigin o, OcSpan span) {
    if (id >= ctx->flow.count) return;
    const OcType *ty = (id < ctx->local_count && ctx->locals[id] != NULL) ? ctx->locals[id]->type : NULL;
    o.loans = oc_value_loans(ctx, o, ty, span);
    ctx->flow.vars[id].origin = o;
}

static void record_local_borrow(OcSemaCtx *ctx, uint32_t holder_id, const OcType *ty,
                                OcRefOrigin origin, OcSpan span) {
    if (holder_id >= ctx->flow.count) return;
    ctx->flow.vars[holder_id].holds_borrow = false;
    if (!origin.is_local || origin.local == NULL || origin.local->local_id == UINT32_MAX) {
        return;
    }
    bool is_ref = (ty->kind == OC_TY_PTR || ty->kind == OC_TY_SLICE || ty->kind == OC_TY_DYN_PTR);
    if (!is_ref) return;

    ctx->flow.vars[holder_id].holds_borrow = true;
    ctx->flow.vars[holder_id].borrow_is_mut = ty->as.ptr.is_mut;
    ctx->flow.vars[holder_id].borrow_target_id = origin.local->local_id;
    ctx->flow.vars[holder_id].borrow_has_field = origin.has_field;
    ctx->flow.vars[holder_id].borrow_field = origin.field_name;
    ctx->flow.vars[holder_id].borrow_span = span;
}

static const OcSymbol *loan_root(const OcSemaCtx *ctx, const OcLoan *l) {
    return l->root_id < ctx->local_count ? ctx->locals[l->root_id] : NULL;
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
                 OC_STR_ARG(ctx->current_fn_name));
}

void oc_sema_check_escape_return(OcSemaCtx *ctx, OcRefOrigin origin, OcSpan span) {
    if (ctx->unsafe_depth > 0u) return;
    if (origin.is_temp) {
        report_temp_escape(ctx, origin, span, "escapes the function");
        return;
    }
    if (!origin.is_local || origin.local == NULL) {
        for (const OcLoan *l = origin.loans; l != NULL; l = l->next) {
            const OcSymbol *root = loan_root(ctx, l);
            if (root == NULL || root_outlives_function(root)) continue;
            /* A by-value parameter is a shallow copy: memory it merely refers to outlives it */
            if ((root->is_param || root->is_self) && !l->is_storage) continue;
            oc_sema_error(ctx, span,
                          "returned value borrows %s '" OC_STR_FMT "', which does not outlive function '" OC_STR_FMT "'",
                          root->is_scoped_resource ? "scoped resource" : "local variable",
                          OC_STR_ARG(root->name), OC_STR_ARG(ctx->current_fn_name));
            oc_sema_note(ctx, l->span, "borrow of '" OC_STR_FMT "' created here", OC_STR_ARG(root->name));
            return;
        }
        return;
    }
    if (origin.local->is_scoped_resource) {
        oc_sema_error(ctx, span,
                      "reference allocated from scoped arena '" OC_STR_FMT "' escapes function '" OC_STR_FMT "'",
                      OC_STR_ARG(origin.local->name), OC_STR_ARG(ctx->current_fn_name));
        oc_sema_note(ctx, origin.local->span,
                     "scoped arena '" OC_STR_FMT "' is destroyed when its 'with' block exits",
                     OC_STR_ARG(origin.local->name));
        return;
    }
    oc_sema_error(ctx, span,
                  "reference to local variable '" OC_STR_FMT "' escapes function '" OC_STR_FMT "'",
                  OC_STR_ARG(origin.local->name), OC_STR_ARG(ctx->current_fn_name));
    oc_sema_note(ctx, origin.local->span,
                 "local variable '" OC_STR_FMT "' is allocated on the stack here and becomes invalid on return",
                 OC_STR_ARG(origin.local->name));
}

void oc_sema_check_escape_assign(OcSemaCtx *ctx, uint32_t target_depth, const OcSymbol *target_sym,
                                 bool target_through_deref, OcRefOrigin rhs_origin, OcSpan span) {
    if (ctx->unsafe_depth > 0u) return;
    if (target_through_deref && rhs_origin.is_temp) {
        report_temp_escape(ctx, rhs_origin, span, "escapes through pointer or slice assignment");
        return;
    }
    if (!rhs_origin.is_local || rhs_origin.local == NULL) {
        for (const OcLoan *l = rhs_origin.loans; l != NULL; l = l->next) {
            const OcSymbol *root = loan_root(ctx, l);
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

/* --- Flow-Sensitive Smart Narrowing --- */

static void narrow_list_push(OcNarrowList *list, uint32_t local_id, OcType *ty, bool known_null) {
    if (list == NULL || local_id == UINT32_MAX || (ty == NULL && !known_null)) return;
    if (list->count >= list->cap) {
        size_t new_cap = list->cap == 0 ? 8u : list->cap * 2u;
        OcNarrowFact *next = (OcNarrowFact *)realloc(list->items, new_cap * sizeof(OcNarrowFact));
        OC_ASSERT(next != NULL);
        list->items = next;
        list->cap = new_cap;
    }
    list->items[list->count++] = (OcNarrowFact){
        .local_id = local_id,
        .narrowed_type = ty,
        .known_null = known_null
    };
}

static void narrow_list_append(OcNarrowList *dst, const OcNarrowList *src) {
    if (dst == NULL || src == NULL) return;
    for (size_t i = 0; i < src->count; i++) {
        narrow_list_push(dst, src->items[i].local_id, src->items[i].narrowed_type,
                         src->items[i].known_null);
    }
}

void oc_narrow_list_free(OcNarrowList *list) {
    if (list == NULL) return;
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

void oc_sema_apply_narrowing(OcSemaCtx *ctx, const OcNarrowList *facts) {
    if (facts == NULL) return;
    for (size_t i = 0; i < facts->count; i++) {
        uint32_t id = facts->items[i].local_id;
        if (id < ctx->flow.count) {
            if (facts->items[i].known_null) {
                ctx->flow.vars[id].narrowed_type = NULL;
                ctx->flow.vars[id].known_null = true;
                ctx->flow.vars[id].may_hold_resource = false;
                ctx->flow.vars[id].holds_borrow = false;
                ctx->flow.vars[id].origin = oc_origin_none();
            } else if (facts->items[i].narrowed_type != NULL) {
                ctx->flow.vars[id].narrowed_type = facts->items[i].narrowed_type;
                ctx->flow.vars[id].known_null = false;
            }
        }
    }
}

static const OcExpr *unwrap_group_expr(const OcExpr *e) {
    while (e != NULL && e->kind == OC_EXPR_GROUP) {
        e = e->as.group.inner;
    }
    return e;
}

OcExprInfo oc_sema_check_cond_with_narrowing(OcSemaCtx *ctx, const OcExpr *cond,
                                             OcNarrowList *out_true, OcNarrowList *out_false) {
    OcTypeTable *tt = &ctx->res->types;
    const OcExpr *inner = unwrap_group_expr(cond);
    if (inner == NULL) {
        return (OcExprInfo){ .type = tt->ty_error };
    }

    /* Logical NOT: swap true/false narrowing facts */
    if (inner->kind == OC_EXPR_UNARY && inner->as.unary.op == OC_UNARY_LOG_NOT) {
        OcNarrowList sub_t = { 0 }, sub_f = { 0 };
        OcExprInfo oi = oc_sema_check_cond_with_narrowing(ctx, inner->as.unary.operand, &sub_t, &sub_f);
        if (!oc_type_is_error(oi.type) && oi.type->kind != OC_TY_BOOL) {
            oc_sema_report_type_mismatch(ctx, inner->as.unary.operand->span, "logical 'not'",
                                         tt->ty_bool, oi.type);
        }
        narrow_list_append(out_true, &sub_f);
        narrow_list_append(out_false, &sub_t);
        oc_narrow_list_free(&sub_t);
        oc_narrow_list_free(&sub_f);
        OcExprInfo res = { .type = tt->ty_bool };
        oc_ptrmap_put(&ctx->res->expr_types, &ctx->res->arena, inner, tt->ty_bool);
        return res;
    }

    /* Short-circuit AND / OR */
    if (inner->kind == OC_EXPR_BINARY &&
        (inner->as.binary.op == OC_BIN_LOG_AND || inner->as.binary.op == OC_BIN_LOG_OR)) {
        bool is_and = (inner->as.binary.op == OC_BIN_LOG_AND);
        OcNarrowList lt = { 0 }, lf = { 0 }, rt = { 0 }, rf = { 0 };
        OcExprInfo li = oc_sema_check_cond_with_narrowing(ctx, inner->as.binary.lhs, &lt, &lf);
        if (!oc_type_is_error(li.type) && li.type->kind != OC_TY_BOOL) {
            oc_sema_report_type_mismatch(ctx, inner->as.binary.lhs->span, "logical operator",
                                         tt->ty_bool, li.type);
        }

        OcFlowState saved;
        oc_flow_init(&saved);
        oc_flow_copy(&saved, &ctx->flow);
        oc_sema_apply_narrowing(ctx, is_and ? &lt : &lf);

        OcExprInfo ri = oc_sema_check_cond_with_narrowing(ctx, inner->as.binary.rhs, &rt, &rf);
        if (!oc_type_is_error(ri.type) && ri.type->kind != OC_TY_BOOL) {
            oc_sema_report_type_mismatch(ctx, inner->as.binary.rhs->span, "logical operator",
                                         tt->ty_bool, ri.type);
        }

        OcFlowState after_rhs;
        oc_flow_init(&after_rhs);
        oc_flow_copy(&after_rhs, &ctx->flow);
        oc_flow_merge_moves_into(&ctx->flow, &saved, &after_rhs);
        oc_flow_free(&after_rhs);
        oc_flow_free(&saved);

        if (is_and) {
            narrow_list_append(out_true, &lt);
            narrow_list_append(out_true, &rt);
        } else {
            narrow_list_append(out_false, &lf);
            narrow_list_append(out_false, &rf);
        }

        oc_narrow_list_free(&lt);
        oc_narrow_list_free(&lf);
        oc_narrow_list_free(&rt);
        oc_narrow_list_free(&rf);

        OcExprInfo res = { .type = tt->ty_bool };
        oc_ptrmap_put(&ctx->res->expr_types, &ctx->res->arena, inner, tt->ty_bool);
        return res;
    }

    /* Null comparisons: `p == null`, `p != null`, `null == p`, `null != p` */
    if (inner->kind == OC_EXPR_BINARY &&
        (inner->as.binary.op == OC_BIN_EQ || inner->as.binary.op == OC_BIN_NEQ)) {
        OcExprInfo res = oc_sema_check_expr_rvalue(ctx, cond, tt->ty_bool);
        const OcExpr *lhs = unwrap_group_expr(inner->as.binary.lhs);
        const OcExpr *rhs = unwrap_group_expr(inner->as.binary.rhs);
        const OcExpr *var_expr = NULL;

        if (lhs != NULL && rhs != NULL) {
            if (lhs->kind == OC_EXPR_IDENT && rhs->kind == OC_EXPR_NULL_LIT) {
                var_expr = lhs;
            } else if (rhs->kind == OC_EXPR_IDENT && lhs->kind == OC_EXPR_NULL_LIT) {
                var_expr = rhs;
            }
        }

        if (var_expr != NULL) {
            OcSymbol *sym = oc_scope_lookup(ctx->scope, var_expr->as.ident.name);
            if (sym != NULL && sym->kind == OC_SYM_VAR && sym->local_id != UINT32_MAX &&
                sym->type != NULL && sym->type->kind == OC_TY_OPTIONAL) {
                OcType *narrowed = sym->type->as.optional.inner;
                if (inner->as.binary.op == OC_BIN_EQ) {
                    narrow_list_push(out_true, sym->local_id, NULL, true);
                    narrow_list_push(out_false, sym->local_id, narrowed, false);
                } else {
                    narrow_list_push(out_true, sym->local_id, narrowed, false);
                    narrow_list_push(out_false, sym->local_id, NULL, true);
                }
            }
        }
        return res;
    }

    return oc_sema_check_expr_rvalue(ctx, cond, tt->ty_bool);
}

/* --- Loop Stack Helpers --- */

static void push_loop_track(OcSemaCtx *ctx, OcStr label, bool is_loop, OcYield *yield,
                            uint32_t scope_depth) {
    if (ctx->loop_stack_count >= ctx->loop_stack_cap) {
        size_t new_cap = ctx->loop_stack_cap == 0 ? 8u : ctx->loop_stack_cap * 2u;
        OcLoopTrack *next = (OcLoopTrack *)realloc(ctx->loop_stack, new_cap * sizeof(OcLoopTrack));
        OC_ASSERT(next != NULL);
        ctx->loop_stack = next;
        ctx->loop_stack_cap = new_cap;
    }
    OcLoopTrack *tr = &ctx->loop_stack[ctx->loop_stack_count++];
    tr->has_break = false;
    oc_flow_init(&tr->break_flow);
    tr->has_continue = false;
    oc_flow_init(&tr->continue_flow);
    tr->scope_depth = scope_depth;
    tr->label = label;
    tr->is_loop = is_loop;
    tr->yield = yield;
    ctx->loop_depth++;
}

/* The loop a `break` / `continue` leaves: the innermost one, or the one with `label` */
static OcLoopTrack *find_loop_track(OcSemaCtx *ctx, OcIdent label) {
    if (ctx->loop_stack_count == 0u) return NULL;
    if (label.name.len == 0u) return &ctx->loop_stack[ctx->loop_stack_count - 1u];
    for (size_t i = ctx->loop_stack_count; i > 0; i--) {
        if (oc_str_eq(ctx->loop_stack[i - 1u].label, label.name)) return &ctx->loop_stack[i - 1u];
    }
    oc_sema_error(ctx, label.span, "no enclosing loop is labeled '" OC_STR_FMT "'", OC_STR_ARG(label.name));
    return NULL;
}

/* --- Values of `if` / `match` / blocks / `loop` --- */

static void check_stmt_impl(OcSemaCtx *ctx, const OcStmt *stmt, OcYield *y);

void oc_yield_init(OcYield *y, OcSemaCtx *ctx, OcType *expected, const char *what) {
    memset(y, 0, sizeof(*y));
    y->expected = expected;
    y->what = what;
    y->scope_depth = ctx->scope != NULL ? ctx->scope->depth : 0u;
}

void oc_yield_free(OcYield *y) {
    free((void *)y->exprs);
    free(y->infos);
    y->exprs = NULL;
    y->infos = NULL;
    y->count = 0;
    y->cap = 0;
}

static void yield_push(OcYield *y, const OcExpr *e, OcExprInfo info) {
    if (y->count >= y->cap) {
        size_t nc = y->cap == 0 ? 4u : y->cap * 2u;
        const OcExpr **ne = (const OcExpr **)realloc((void *)y->exprs, nc * sizeof(*ne));
        OcExprInfo *ni = (OcExprInfo *)realloc(y->infos, nc * sizeof(*ni));
        OC_ASSERT(ne != NULL && ni != NULL);
        y->exprs = ne;
        y->infos = ni;
        y->cap = nc;
    }
    y->exprs[y->count] = e;
    y->infos[y->count] = info;
    y->count++;
}

/* A value leaving its block must not borrow a local declared inside the construct */
static void check_yield_escape(OcSemaCtx *ctx, const OcYield *y, OcRefOrigin o, OcSpan span) {
    if (ctx->unsafe_depth > 0u) return;
    const OcSymbol *root = NULL;
    OcSpan borrow_span = span;
    bool declared_note = false;
    if (o.is_local && o.local != NULL) {
        if (o.scope_depth > y->scope_depth) {
            root = o.local;
            borrow_span = o.local->span;
            declared_note = true;
        }
    } else {
        for (const OcLoan *l = o.loans; l != NULL; l = l->next) {
            const OcSymbol *r = loan_root(ctx, l);
            if (r != NULL && r->scope_depth > y->scope_depth) {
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

/* The type hint for the next value: the context's type, else the first concrete value's type */
static OcType *yield_hint(const OcYield *y) {
    if (y->expected != NULL) return y->expected;
    for (size_t i = 0; i < y->count; i++) {
        OcType *t = y->infos[i].type;
        if (oc_type_is_error(t)) continue;
        if (t->kind == OC_TY_NORETURN || t->kind == OC_TY_NULL ||
            t->kind == OC_TY_UNTYPED_INT || t->kind == OC_TY_UNTYPED_FLOAT) continue;
        return t;
    }
    return NULL;
}

static void yield_expr(OcSemaCtx *ctx, OcYield *y, const OcExpr *e) {
    if (e == NULL) return;
    OcExprInfo info = oc_sema_check_expr_rvalue(ctx, e, yield_hint(y));
    if (!oc_type_is_error(info.type) && info.type->kind == OC_TY_VOID) {
        oc_sema_error(ctx, e->span, "this expression has no value, but the %s needs one here", y->what);
        info.type = ctx->res->types.ty_error;
    }
    if (!oc_type_is_error(info.type) && oc_type_can_hold_ref(info.type)) {
        check_yield_escape(ctx, y, info.origin, e->span);
    }
    yield_push(y, e, info);
}

/* The common type of two values from different branches, or NULL if there is none */
static OcType *join_yield_types(OcSemaCtx *ctx, OcType *a, OcType *b) {
    OcTypeTable *tt = &ctx->res->types;
    if (oc_type_eq(a, b)) return a;
    if (a->kind == OC_TY_UNTYPED_INT && oc_type_is_int(b)) return b;
    if (b->kind == OC_TY_UNTYPED_INT && oc_type_is_int(a)) return a;
    if (a->kind == OC_TY_UNTYPED_FLOAT && oc_type_is_float(b)) return b;
    if (b->kind == OC_TY_UNTYPED_FLOAT && oc_type_is_float(a)) return a;
    if (a->kind == OC_TY_NULL || b->kind == OC_TY_NULL) {
        OcType *other = a->kind == OC_TY_NULL ? b : a;
        if (other->kind == OC_TY_OPTIONAL) return other;
        if (other->kind == OC_TY_VOID) return NULL;
        return oc_type_optional(tt, oc_sema_default_type(ctx, other));
    }
    if (oc_sema_is_assignable(a, b)) return a;
    if (oc_sema_is_assignable(b, a)) return b;
    return NULL;
}

OcExprInfo oc_yield_finalize(OcSemaCtx *ctx, OcYield *y) {
    OcTypeTable *tt = &ctx->res->types;
    OcExprInfo res;
    memset(&res, 0, sizeof(res));
    res.type = tt->ty_error;
    res.origin = oc_origin_none();

    size_t live = 0;
    for (size_t i = 0; i < y->count; i++) {
        if (oc_type_is_error(y->infos[i].type)) return res;
        if (y->infos[i].type->kind != OC_TY_NORETURN) live++;
    }
    if (live == 0u) {
        /* Every branch diverges (or one without a value was already reported) */
        if (ctx->flow.terminated) res.type = tt->ty_noreturn;
        return res;
    }

    OcType *target = NULL;
    if (y->expected != NULL && !oc_type_is_error(y->expected)) {
        bool all = true;
        for (size_t i = 0; i < y->count; i++) {
            OcType *t = y->infos[i].type;
            if (t->kind != OC_TY_NORETURN && !oc_sema_is_assignable(y->expected, t)) all = false;
        }
        if (all || y->force_expected) target = y->expected;
    }
    if (target == NULL) {
        size_t first = 0;
        while (y->infos[first].type->kind == OC_TY_NORETURN) first++;
        target = y->infos[first].type;
        for (size_t i = first + 1u; i < y->count; i++) {
            OcType *t = y->infos[i].type;
            if (t->kind == OC_TY_NORETURN) continue;
            OcType *j = join_yield_types(ctx, target, t);
            if (j == NULL) {
                oc_sema_error(ctx, y->exprs[i]->span,
                              "the branches of this %s have different types: '%s' and '%s'",
                              y->what, oc_type_to_cstr(&ctx->res->arena, target),
                              oc_type_to_cstr(&ctx->res->arena, t));
                oc_sema_note(ctx, y->exprs[first]->span, "the first value has type '%s'",
                             oc_type_to_cstr(&ctx->res->arena, target));
                return res;
            }
            target = j;
        }
        target = oc_sema_default_type(ctx, target);
    }

    bool ok = true;
    for (size_t i = 0; i < y->count; i++) {
        if (y->infos[i].type->kind == OC_TY_NORETURN) continue;
        if (!oc_sema_check_coerce(ctx, y->exprs[i], &y->infos[i], target, y->what)) {
            ok = false;
            continue;
        }
        res.origin = oc_origin_merge(ctx, res.origin, y->infos[i].origin);
    }
    if (ok) res.type = target;
    return res;
}

/* A statement in value position: an expression, or a construct whose branches give the value */
static void check_value_stmt(OcSemaCtx *ctx, const OcStmt *stmt, OcYield *y) {
    if (stmt == NULL) return;
    switch (stmt->kind) {
        case OC_STMT_EXPR:
            if (ctx->flow.terminated && !ctx->flow.warned_unreachable) {
                oc_sema_warning(ctx, stmt->span, "unreachable statement");
                ctx->flow.warned_unreachable = true;
            }
            yield_expr(ctx, y, stmt->as.expr_stmt.expr);
            return;
        case OC_STMT_BLOCK:
        case OC_STMT_IF:
        case OC_STMT_MATCH:
        case OC_STMT_LOOP:
        case OC_STMT_UNSAFE:
            check_stmt_impl(ctx, stmt, y);
            return;
        default:
            oc_sema_check_stmt(ctx, stmt);
            if (!ctx->flow.terminated) {
                oc_sema_error(ctx, stmt->span,
                              "the %s needs a value here: end the block with an expression", y->what);
            }
            return;
    }
}

void oc_sema_check_block_stmts(OcSemaCtx *ctx, const OcStmt *blk, OcYield *y) {
    if (blk == NULL || blk->kind != OC_STMT_BLOCK) return;
    size_t n = blk->as.block.stmt_count;
    for (size_t i = 0; i < n; i++) {
        const OcStmt *s = blk->as.block.stmts[i];
        if (y != NULL && i + 1u == n) {
            check_value_stmt(ctx, s, y);
        } else {
            oc_sema_check_stmt(ctx, s);
        }
    }
    if (y != NULL && n == 0u && !ctx->flow.terminated) {
        oc_sema_error(ctx, blk->span, "this block is empty, but the %s needs a value here", y->what);
    }
}

/* A block with its own scope; with `y`, its last statement gives the value */
static void check_scoped_block(OcSemaCtx *ctx, const OcStmt *block, OcScopeKind scope_kind, OcYield *y) {
    if (block == NULL || block->kind != OC_STMT_BLOCK) return;
    OcScope *prev_scope = ctx->scope;
    ctx->scope = oc_scope_new(&ctx->res->arena, prev_scope, scope_kind);
    uint32_t my_depth = ctx->scope->depth;
    oc_sema_check_block_stmts(ctx, block, y);
    if (!ctx->flow.terminated) {
        check_scope_exit_ownership(ctx, my_depth, OC_EXIT_SCOPE, block->span, false, false);
    }
    oc_flow_release_scope_borrows(ctx, my_depth);
    ctx->scope = prev_scope;
}

OcExprInfo oc_sema_check_value_stmt(OcSemaCtx *ctx, const OcStmt *stmt, OcType *expected) {
    const char *what = "block";
    switch (stmt->kind) {
        case OC_STMT_IF:     what = "'if' expression"; break;
        case OC_STMT_MATCH:  what = "'match' expression"; break;
        case OC_STMT_LOOP:   what = "'loop' expression"; break;
        case OC_STMT_UNSAFE: what = "'unsafe' block"; break;
        default: break;
    }
    OcYield y;
    oc_yield_init(&y, ctx, expected, what);
    check_stmt_impl(ctx, stmt, &y);
    OcExprInfo info = oc_yield_finalize(ctx, &y);
    oc_yield_free(&y);
    return info;
}

static OcLoopTrack pop_loop_track(OcSemaCtx *ctx) {
    OC_ASSERT(ctx->loop_stack_count > 0);
    ctx->loop_depth--;
    return ctx->loop_stack[--ctx->loop_stack_count];
}

/* --- Statement Checking --- */

static void check_binding_stmt(OcSemaCtx *ctx, const OcStmt *stmt) {
    OcTypeTable *tt = &ctx->res->types;
    OcIdent name = stmt->as.binding.name;
    bool is_discard = oc_str_eq_cstr(name.name, "_");
    bool is_var = (stmt->kind == OC_STMT_VAR);
    bool is_const = (stmt->kind == OC_STMT_CONST);

    OcType *ann_ty = stmt->as.binding.type_ann != NULL
        ? oc_sema_resolve_type(ctx, stmt->as.binding.type_ann)
        : NULL;

    OcExprInfo init_info;
    memset(&init_info, 0, sizeof(init_info));
    bool has_init = (stmt->as.binding.init != NULL);

    if (has_init) {
        init_info = oc_sema_check_expr_rvalue(ctx, stmt->as.binding.init, ann_ty);
    }

    OcType *final_ty = tt->ty_error;
    if (ann_ty != NULL && has_init) {
        oc_sema_check_coerce(ctx, stmt->as.binding.init, &init_info, ann_ty,
                             is_const ? "constant declaration" : "variable initialization");
        final_ty = ann_ty;
    } else if (ann_ty != NULL) {
        final_ty = ann_ty;
    } else if (has_init) {
        final_ty = oc_sema_default_type(ctx, init_info.type);
        if (init_info.type->kind == OC_TY_UNTYPED_INT && init_info.is_const &&
            init_info.const_val.kind == OC_CONST_INT &&
            !oc_int_type_fits_u64(final_ty, init_info.const_val.u64_val, init_info.const_val.is_negative)) {
            oc_sema_error(ctx, stmt->as.binding.init->span,
                          "integer literal overflows default type 'i32'; add an explicit type annotation (e.g. ': i64' or ': u64')");
        }
        if (final_ty->kind == OC_TY_NULL) {
            oc_sema_error(ctx, stmt->as.binding.init->span,
                          "cannot infer type of 'null'; add an explicit optional type annotation (e.g. ': ?T')");
            final_ty = tt->ty_error;
        } else if (final_ty->kind == OC_TY_VOID) {
            oc_sema_error(ctx, stmt->as.binding.init->span,
                          "cannot bind variable '" OC_STR_FMT "' to 'void' expression",
                          OC_STR_ARG(name.name));
            final_ty = tt->ty_error;
        }
    } else {
        oc_sema_error(ctx, stmt->span,
                      "variable '" OC_STR_FMT "' requires either a type annotation or an initializer",
                      OC_STR_ARG(name.name));
    }

    if (is_discard) {
        if (has_init && !oc_type_is_error(init_info.type) && oc_type_is_owning(init_info.type)) {
            oc_sema_error(ctx, stmt->as.binding.init->span,
                          "cannot discard owning value of type '%s' with '_'",
                          oc_type_to_cstr(&ctx->res->arena, init_info.type));
            oc_sema_note(ctx, stmt->span, "bind it to a variable and consume or '.deinit()' it");
        }
        return;
    }

    oc_ptrmap_put(&ctx->res->stmt_types, &ctx->res->arena, stmt, final_ty);

    OcSymbol *existing = oc_scope_lookup_local(ctx->scope, name.name);
    if (existing != NULL) {
        oc_sema_error(ctx, name.span, "duplicate declaration of '" OC_STR_FMT "' in this scope",
                      OC_STR_ARG(name.name));
        oc_sema_note(ctx, existing->span, "previous declaration of '" OC_STR_FMT "' is here",
                     OC_STR_ARG(existing->name));
        return;
    }

    OcSymbol *sym = oc_sema_alloc_symbol(ctx, is_const ? OC_SYM_CONST : OC_SYM_VAR, name.name, name.span);
    sym->type = final_ty;
    sym->is_mut = is_var;
    sym->stmt_decl = stmt;
    sym->is_resolved = true;
    if (is_const && !oc_type_is_error(final_ty) && oc_type_is_owning(final_ty)) {
        oc_sema_error(ctx, name.span,
                      "constant '" OC_STR_FMT "' cannot have owning type '%s'",
                      OC_STR_ARG(name.name), oc_type_to_cstr(&ctx->res->arena, final_ty));
    } else if (is_const && has_init && init_info.is_const) {
        sym->const_val = init_info.const_val;
    } else if (is_const && has_init && !oc_type_is_error(final_ty)) {
        oc_sema_check_const_initializer(ctx, stmt->as.binding.init, name.name);
    }

    oc_scope_insert(ctx->scope, sym);

    if (!is_const) {
        uint32_t id = oc_sema_register_local(ctx, sym, has_init ? OC_INIT_INIT : OC_INIT_UNINIT);
        if (has_init) {
            /* Copying an existing local *mut / []mut variable creates an overlapping mutable alias */
            const OcExpr *init_unw = unwrap_group_expr(stmt->as.binding.init);
            bool init_is_ref_var = (init_unw != NULL && init_unw->kind == OC_EXPR_IDENT);
            bool final_is_mut_ref = (final_ty->kind == OC_TY_PTR || final_ty->kind == OC_TY_SLICE ||
                                     final_ty->kind == OC_TY_DYN_PTR) &&
                                    final_ty->as.ptr.is_mut;
            if (init_is_ref_var && final_is_mut_ref && init_info.origin.is_local) {
                oc_sema_check_borrow(ctx, init_info.origin.local, init_info.origin.has_field,
                                     init_info.origin.field_name, true, stmt->as.binding.init->span);
            }
            oc_flow_set_origin(ctx, id, init_info.origin, stmt->span);
            record_local_borrow(ctx, id, final_ty, init_info.origin, stmt->span);
            /* If initialized with a concrete non-null T for an optional ?T, start narrowed;
             * if initialized with `null`, mark known_null so an owning `?T` doesn't leak. */
            if (final_ty->kind == OC_TY_OPTIONAL && !oc_type_is_error(init_info.type)) {
                if (init_info.type->kind == OC_TY_NULL ||
                    (init_unw != NULL && init_unw->kind == OC_EXPR_NULL_LIT)) {
                    ctx->flow.vars[id].known_null = true;
                    ctx->flow.vars[id].may_hold_resource = false;
                } else if (init_info.type->kind != OC_TY_OPTIONAL) {
                    ctx->flow.vars[id].narrowed_type = final_ty->as.optional.inner;
                }
            }
        }
    }
}

static void check_assign_stmt(OcSemaCtx *ctx, const OcStmt *stmt) {
    OcTypeTable *tt = &ctx->res->types;
    OcAssignOp op = stmt->as.assign.op;
    const OcExpr *lhs = stmt->as.assign.lhs;
    const OcExpr *rhs = stmt->as.assign.rhs;
    const OcExpr *lhs_unwrapped = unwrap_group_expr(lhs);

    bool is_bare_ident_plain_eq = (op == OC_ASSIGN_EQ && lhs_unwrapped != NULL &&
                                   lhs_unwrapped->kind == OC_EXPR_IDENT);

    /* Discard assignment `_ = expr` */
    if (is_bare_ident_plain_eq && oc_str_eq_cstr(lhs_unwrapped->as.ident.name, "_")) {
        OcExprInfo ri = oc_sema_check_expr_rvalue(ctx, rhs, NULL);
        if (!oc_type_is_error(ri.type) && oc_type_is_owning(ri.type)) {
            oc_sema_error(ctx, rhs->span,
                          "cannot discard owning value of type '%s' with '_'",
                          oc_type_to_cstr(&ctx->res->arena, ri.type));
            oc_sema_note(ctx, stmt->span, "bind it to a variable and consume or '.deinit()' it");
        }
        return;
    }

    /* For bare ident plain `=`, inspect symbol without requiring prior initialization,
     * and check RHS BEFORE marking LHS initialized so `x = x + 1` catches uninit `x`! */
    OcExprInfo li;
    OcType *expected_rhs = NULL;
    if (is_bare_ident_plain_eq) {
        li = oc_sema_check_expr(ctx, lhs, NULL);
        /* Use declared type (not narrowed type) so `p = null` works on `var p: ?*T` */
        if (li.sym != NULL && li.sym->type != NULL) {
            expected_rhs = li.sym->type;
            li.type = li.sym->type;
        } else {
            expected_rhs = li.type;
        }
    } else {
        li = oc_sema_check_expr_place(ctx, lhs);
        expected_rhs = li.type;
    }

    /* Release old borrow held by bare LHS variable before checking RHS (allows `p = &mut y` or `p = &mut x`) */
    if (is_bare_ident_plain_eq && li.sym != NULL && li.sym->local_id != UINT32_MAX &&
        li.sym->local_id < ctx->flow.count) {
        ctx->flow.vars[li.sym->local_id].holds_borrow = false;
    }

    OcExprInfo ri = oc_sema_check_expr_rvalue(ctx, rhs, expected_rhs);

    if (oc_type_is_error(li.type)) {
        return;
    }

    /* Check lvalue & mutability with smart fix-its */
    if (!li.is_lvalue) {
        if (li.sym != NULL && li.sym->kind == OC_SYM_CONST) {
            oc_sema_error(ctx, lhs->span, "cannot assign to constant '" OC_STR_FMT "'",
                          OC_STR_ARG(li.sym->name));
        } else {
            oc_sema_error(ctx, lhs->span, "cannot assign to non-lvalue expression");
        }
        return;
    }

    if (!li.is_mut_lvalue) {
        if (li.lvalue_through_deref) {
            if (lhs_unwrapped != NULL && lhs_unwrapped->kind == OC_EXPR_INDEX) {
                oc_sema_error(ctx, lhs->span,
                              "cannot assign to element of immutable slice; use '[]mut T' to allow mutation");
            } else if (li.lvalue_root != NULL && li.lvalue_root->is_self) {
                oc_sema_error(ctx, lhs->span,
                              "cannot mutate field through immutable 'self'; use 'mut self' in method signature");
            } else {
                oc_sema_error(ctx, lhs->span,
                              "cannot assign through immutable pointer; use '*mut T' to allow mutation");
            }
        } else if (li.lvalue_root != NULL && li.lvalue_root->is_self) {
            oc_sema_error(ctx, lhs->span,
                          "cannot mutate through immutable 'self'; use 'mut self' in method signature");
        } else if (li.lvalue_root != NULL && li.lvalue_root->is_param) {
            oc_sema_error(ctx, lhs->span,
                          "cannot assign to immutable parameter '" OC_STR_FMT "'",
                          OC_STR_ARG(li.lvalue_root->name));
        } else if (li.lvalue_root != NULL) {
            oc_sema_error(ctx, lhs->span,
                          "cannot assign to immutable variable '" OC_STR_FMT "'",
                          OC_STR_ARG(li.lvalue_root->name));
            oc_sema_note(ctx, li.lvalue_root->span,
                         "help: declare '" OC_STR_FMT "' as mutable with 'var " OC_STR_FMT " ...'",
                         OC_STR_ARG(li.lvalue_root->name),
                         OC_STR_ARG(li.lvalue_root->name));
        } else {
            oc_sema_error(ctx, lhs->span, "cannot assign to immutable location");
        }
        return;
    }

    /* Check aliasing conflict: direct mutation of a currently borrowed local */
    if (!li.lvalue_through_deref && li.lvalue_root != NULL) {
        check_direct_mutation_while_borrowed(ctx, li.lvalue_root,
                                             li.has_lvalue_field, li.lvalue_field, lhs->span);
    }

    /* Compound assignment operator validation */
    if (op != OC_ASSIGN_EQ) {
        bool int_only = (op == OC_ASSIGN_MOD || op == OC_ASSIGN_BIT_AND ||
                         op == OC_ASSIGN_BIT_OR || op == OC_ASSIGN_BIT_XOR ||
                         op == OC_ASSIGN_SHL || op == OC_ASSIGN_SHR);
        if (int_only && !oc_type_is_int(li.type)) {
            oc_sema_error(ctx, stmt->span,
                          "compound assignment '%s' requires integer type, found '%s'",
                          oc_assign_op_str(op), oc_type_to_cstr(&ctx->res->arena, li.type));
            return;
        }
        if (!int_only && !oc_type_is_numeric(li.type)) {
            oc_sema_error(ctx, stmt->span,
                          "compound assignment '%s' requires numeric type, found '%s'",
                          oc_assign_op_str(op), oc_type_to_cstr(&ctx->res->arena, li.type));
            return;
        }
        if (op == OC_ASSIGN_SHL || op == OC_ASSIGN_SHR) {
            if (!oc_type_is_error(ri.type) && !oc_type_is_int(ri.type)) {
                oc_sema_error(ctx, rhs->span, "shift amount must be an integer, found '%s'",
                              oc_type_to_cstr(&ctx->res->arena, ri.type));
            }
            return;
        }
    }

    oc_sema_check_coerce(ctx, rhs, &ri, expected_rhs, "assignment");

    /* Escape analysis for pointer/slice/ref-bearing assignments */
    uint32_t target_depth = li.lvalue_root != NULL ? li.lvalue_root->scope_depth : ctx->fn_scope_depth;
    oc_sema_check_escape_assign(ctx, target_depth, li.lvalue_root,
                                li.lvalue_through_deref, ri.origin, stmt->span);

    /* Storing a borrowing value into part of a local: the local now holds those loans too */
    if (!is_bare_ident_plain_eq && !li.lvalue_through_deref && li.lvalue_root != NULL &&
        li.lvalue_root->local_id != UINT32_MAX && li.lvalue_root->local_id < ctx->flow.count) {
        OcRefOrigin *ro = &ctx->flow.vars[li.lvalue_root->local_id].origin;
        ro->loans = oc_loans_merge(ctx, ro->loans, oc_value_loans(ctx, ri.origin, expected_rhs, stmt->span));
    }

    /* Update flow state for bare local variable assignment (checked AFTER RHS so `v = f(v)` works) */
    if (is_bare_ident_plain_eq && li.sym != NULL && li.sym->local_id != UINT32_MAX &&
        li.sym->local_id < ctx->flow.count) {
        uint32_t id = li.sym->local_id;
        OcLocalFlow *lf = &ctx->flow.vars[id];
        if (!oc_type_is_error(expected_rhs) && oc_type_is_owning(expected_rhs)) {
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
        const OcExpr *rhs_unw = unwrap_group_expr(rhs);
        bool is_null_rhs = (expected_rhs->kind == OC_TY_OPTIONAL) &&
                           (ri.type->kind == OC_TY_NULL ||
                            (rhs_unw != NULL && rhs_unw->kind == OC_EXPR_NULL_LIT));
        lf->known_null = is_null_rhs;
        lf->may_hold_resource = !oc_type_is_error(expected_rhs) &&
                                oc_type_is_owning(expected_rhs) && !is_null_rhs;
        oc_flow_set_origin(ctx, id, ri.origin, stmt->span);
        record_local_borrow(ctx, id, expected_rhs, ri.origin, stmt->span);

        if (expected_rhs->kind == OC_TY_OPTIONAL) {
            if (!oc_type_is_error(ri.type) && !is_null_rhs &&
                ri.type->kind != OC_TY_OPTIONAL) {
                lf->narrowed_type = expected_rhs->as.optional.inner;
            } else {
                lf->narrowed_type = NULL;
            }
        }
    } else if (op == OC_ASSIGN_EQ && !oc_type_is_error(expected_rhs) && oc_type_is_owning(expected_rhs)) {
        /* Overwriting a field, array element, slice element, or deref of owning type */
        bool handled = false;
        if (lhs_unwrapped != NULL && lhs_unwrapped->kind == OC_EXPR_FIELD &&
            ctx->current_self_sym != NULL && ctx->current_self_sym->self_kind == OC_SELF_TAKE &&
            ctx->current_struct != NULL) {
            const OcExpr *ft = unwrap_group_expr(lhs_unwrapped->as.field.target);
            if (ft != NULL && ft->kind == OC_EXPR_SELF) {
                size_t fidx = find_struct_field_idx(ctx->current_struct, lhs_unwrapped->as.field.field.name);
                if (fidx != SIZE_MAX && fidx < ctx->flow.self_field_count &&
                    ctx->flow.self_fields[fidx].moved == OC_MOVE_MOVED) {
                    ctx->flow.self_fields[fidx].moved = OC_MOVE_NONE;
                    handled = true;
                }
            }
        }
        if (!handled && !(ctx->unsafe_depth > 0u && li.lvalue_through_deref)) {
            oc_sema_error(ctx, lhs->span,
                          "cannot overwrite owning value of type '%s' without consuming the previous value",
                          oc_type_to_cstr(&ctx->res->arena, expected_rhs));
            oc_sema_note(ctx, lhs->span,
                         "use 'mem.replace' or 'mem.take' to swap out the previous owning value");
        }
    }
    OC_UNUSED(tt);
}

static void check_return_stmt(OcSemaCtx *ctx, const OcStmt *stmt) {
    OcTypeTable *tt = &ctx->res->types;
    if (ctx->defer_depth > 0u) {
        oc_sema_error(ctx, stmt->span, "'return' is not allowed inside 'defer' or 'errdefer'");
        return;
    }
    if (!ctx->in_fn || ctx->current_ret_type == NULL) {
        oc_sema_error(ctx, stmt->span, "'return' outside of function");
        return;
    }

    OcType *ret_ty = ctx->current_ret_type;
    bool accepts_bare_return = (ret_ty->kind == OC_TY_VOID) ||
                               (ret_ty->kind == OC_TY_ERROR_UNION &&
                                ret_ty->as.error_union.ok_type->kind == OC_TY_VOID);

    bool is_err_return = false;
    bool is_ambig_err_return = false;
    if (stmt->as.ret.value == NULL) {
        if (!accepts_bare_return && !oc_type_is_error(ret_ty)) {
            oc_sema_error(ctx, stmt->span,
                          "expected return value of type '%s'",
                          oc_type_to_cstr(&ctx->res->arena, ret_ty));
        }
    } else {
        OcExprInfo vi = oc_sema_check_expr_rvalue(ctx, stmt->as.ret.value, ret_ty);
        if (ret_ty->kind == OC_TY_ERROR_UNION && !oc_type_is_error(vi.type)) {
            if (vi.type->kind == OC_TY_ERROR_SET || vi.type->kind == OC_TY_ANY_ERROR) {
                is_err_return = true;
            } else if (vi.type->kind == OC_TY_ERROR_UNION) {
                is_ambig_err_return = true;
            }
        }
        if (ret_ty->kind == OC_TY_VOID && !oc_type_is_error(vi.type) &&
            vi.type->kind != OC_TY_VOID && vi.type->kind != OC_TY_NORETURN) {
            oc_sema_error(ctx, stmt->as.ret.value->span,
                          "function '" OC_STR_FMT "' returns 'void' and cannot return a value of type '%s'",
                          OC_STR_ARG(ctx->current_fn_name),
                          oc_type_to_cstr(&ctx->res->arena, vi.type));
        } else {
            oc_sema_check_coerce(ctx, stmt->as.ret.value, &vi, ret_ty, "return statement");
            oc_sema_check_escape_return(ctx, vi.origin, stmt->as.ret.value->span);
        }
    }

    check_scope_exit_ownership(ctx, ctx->fn_scope_depth, OC_EXIT_RETURN, stmt->span,
                               is_err_return, is_ambig_err_return);
    ctx->flow.terminated = true;
    OC_UNUSED(tt);
}

static void check_if_stmt(OcSemaCtx *ctx, const OcStmt *stmt, OcYield *y) {
    OcTypeTable *tt = &ctx->res->types;
    if (y != NULL && stmt->as.if_stmt.else_branch == NULL) {
        oc_sema_error(ctx, stmt->span, "an 'if' used as a value needs an 'else' branch");
    }

    if (stmt->as.if_stmt.is_if_let) {
        OcExprInfo ci = oc_sema_check_expr_rvalue(ctx, stmt->as.if_stmt.cond, NULL);
        OcType *unwrapped = tt->ty_error;
        if (!oc_type_is_error(ci.type)) {
            if (ci.type->kind != OC_TY_OPTIONAL) {
                oc_sema_error(ctx, stmt->as.if_stmt.cond->span,
                              "'if let' expects an optional expression, found '%s'",
                              oc_type_to_cstr(&ctx->res->arena, ci.type));
            } else {
                unwrapped = ci.type->as.optional.inner;
            }
        }

        OcFlowState base_flow, then_flow, else_flow;
        oc_flow_init(&base_flow);
        oc_flow_init(&then_flow);
        oc_flow_init(&else_flow);
        oc_flow_copy(&base_flow, &ctx->flow);

        /* Then branch with unwrapped immutable binding */
        OcScope *prev_scope = ctx->scope;
        ctx->scope = oc_scope_new(&ctx->res->arena, prev_scope, OC_SCOPE_BLOCK);
        uint32_t block_depth = ctx->scope->depth;

        OcIdent bname = stmt->as.if_stmt.binding_name;
        if (!oc_str_eq_cstr(bname.name, "_")) {
            OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, bname.name, bname.span);
            sym->type = unwrapped;
            sym->is_mut = false;
            oc_scope_insert(ctx->scope, sym);
            uint32_t bid = oc_sema_register_local(ctx, sym, OC_INIT_INIT);
            oc_flow_set_origin(ctx, bid, ci.origin, stmt->span);
        } else if (!oc_type_is_error(unwrapped) && oc_type_is_owning(unwrapped)) {
            oc_sema_error(ctx, bname.span,
                          "cannot discard owning value of type '%s' in 'if let _ = ...'",
                          oc_type_to_cstr(&ctx->res->arena, unwrapped));
        }
        oc_sema_check_block_stmts(ctx, stmt->as.if_stmt.then_block, y);
        if (!ctx->flow.terminated) {
            check_scope_exit_ownership(ctx, block_depth, OC_EXIT_SCOPE,
                                       stmt->as.if_stmt.then_block->span, false, false);
        }
        oc_flow_release_scope_borrows(ctx, block_depth);
        ctx->scope = prev_scope;
        oc_flow_copy(&then_flow, &ctx->flow);

        /* Else branch */
        oc_flow_copy(&ctx->flow, &base_flow);
        if (stmt->as.if_stmt.else_branch != NULL) {
            if (y != NULL) check_value_stmt(ctx, stmt->as.if_stmt.else_branch, y);
            else oc_sema_check_stmt(ctx, stmt->as.if_stmt.else_branch);
        }
        oc_flow_copy(&else_flow, &ctx->flow);

        oc_flow_merge(ctx, &ctx->flow, &then_flow, &else_flow);
        oc_flow_free(&base_flow);
        oc_flow_free(&then_flow);
        oc_flow_free(&else_flow);
        return;
    }

    /* Regular `if cond { ... } else { ... }` with flow-sensitive smart narrowing */
    OcNarrowList t_facts = { 0 }, f_facts = { 0 };
    OcExprInfo ci = oc_sema_check_cond_with_narrowing(ctx, stmt->as.if_stmt.cond, &t_facts, &f_facts);
    if (!oc_type_is_error(ci.type) && ci.type->kind != OC_TY_BOOL) {
        oc_sema_report_type_mismatch(ctx, stmt->as.if_stmt.cond->span, "'if' condition",
                                     tt->ty_bool, ci.type);
    }

    OcFlowState base_flow, then_flow, else_flow;
    oc_flow_init(&base_flow);
    oc_flow_init(&then_flow);
    oc_flow_init(&else_flow);
    oc_flow_copy(&base_flow, &ctx->flow);

    /* Then branch */
    oc_sema_apply_narrowing(ctx, &t_facts);
    check_scoped_block(ctx, stmt->as.if_stmt.then_block, OC_SCOPE_BLOCK, y);
    oc_flow_copy(&then_flow, &ctx->flow);

    /* Else branch (or implicit fallthrough if absent) */
    oc_flow_copy(&ctx->flow, &base_flow);
    oc_sema_apply_narrowing(ctx, &f_facts);
    if (stmt->as.if_stmt.else_branch != NULL) {
        if (y != NULL) check_value_stmt(ctx, stmt->as.if_stmt.else_branch, y);
        else oc_sema_check_stmt(ctx, stmt->as.if_stmt.else_branch);
    }
    oc_flow_copy(&else_flow, &ctx->flow);

    oc_flow_merge(ctx, &ctx->flow, &then_flow, &else_flow);

    oc_narrow_list_free(&t_facts);
    oc_narrow_list_free(&f_facts);
    oc_flow_free(&base_flow);
    oc_flow_free(&then_flow);
    oc_flow_free(&else_flow);
}

static void check_while_stmt(OcSemaCtx *ctx, const OcStmt *stmt) {
    OcTypeTable *tt = &ctx->res->types;
    OcNarrowList t_facts = { 0 }, f_facts = { 0 };
    OcFlowState pre_cond_flow, base_flow, body_flow;
    oc_flow_init(&pre_cond_flow);
    oc_flow_init(&base_flow);
    oc_flow_init(&body_flow);
    oc_flow_copy(&pre_cond_flow, &ctx->flow);

    OcExprInfo ci;
    if (stmt->as.while_stmt.is_while_let) {
        ci = oc_sema_check_expr_rvalue(ctx, stmt->as.while_stmt.cond, NULL);
        if (!oc_type_is_error(ci.type) && ci.type->kind != OC_TY_OPTIONAL) {
            oc_sema_error(ctx, stmt->as.while_stmt.cond->span,
                          "'while let' expects an optional expression, found '%s'",
                          oc_type_to_cstr(&ctx->res->arena, ci.type));
            ci.type = tt->ty_error;
        }
    } else {
        ci = oc_sema_check_cond_with_narrowing(ctx, stmt->as.while_stmt.cond, &t_facts, &f_facts);
        if (!oc_type_is_error(ci.type) && ci.type->kind != OC_TY_BOOL) {
            oc_sema_report_type_mismatch(ctx, stmt->as.while_stmt.cond->span, "'while' condition",
                                         tt->ty_bool, ci.type);
        }
    }

    oc_flow_copy(&base_flow, &ctx->flow);

    oc_sema_apply_narrowing(ctx, &t_facts);
    uint32_t body_depth = ctx->scope->depth + 1u;
    push_loop_track(ctx, stmt->label.name, false, NULL, body_depth);
    if (stmt->as.while_stmt.is_while_let) {
        OcScope *prev_scope = ctx->scope;
        ctx->scope = oc_scope_new(&ctx->res->arena, prev_scope, OC_SCOPE_LOOP);
        uint32_t loop_depth = ctx->scope->depth;
        OcIdent bname = stmt->as.while_stmt.binding_name;
        OcType *inner_ty = oc_type_is_error(ci.type) ? tt->ty_error : ci.type->as.optional.inner;
        if (!oc_str_eq_cstr(bname.name, "_")) {
            OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, bname.name, bname.span);
            sym->type = inner_ty;
            sym->is_mut = false;
            oc_scope_insert(ctx->scope, sym);
            uint32_t bid = oc_sema_register_local(ctx, sym, OC_INIT_INIT);
            oc_flow_set_origin(ctx, bid, ci.origin, stmt->span);
        } else if (!oc_type_is_error(inner_ty) && oc_type_is_owning(inner_ty)) {
            oc_sema_error(ctx, bname.span,
                          "cannot discard owning value of type '%s' in 'while let _ = ...'",
                          oc_type_to_cstr(&ctx->res->arena, inner_ty));
        }
        oc_sema_check_block_stmts(ctx, stmt->as.while_stmt.body, NULL);
        if (!ctx->flow.terminated) {
            check_scope_exit_ownership(ctx, loop_depth, OC_EXIT_SCOPE,
                                       stmt->as.while_stmt.body->span, false, false);
        }
        oc_flow_release_scope_borrows(ctx, loop_depth);
        ctx->scope = prev_scope;
    } else if (stmt->as.while_stmt.body != NULL) {
        oc_sema_check_block(ctx, stmt->as.while_stmt.body, OC_SCOPE_LOOP);
    }
    OcLoopTrack track = pop_loop_track(ctx);
    oc_flow_copy(&body_flow, &ctx->flow);

    check_loop_backedge_ownership(ctx, &pre_cond_flow, &body_flow, &track, body_depth, stmt->span);

    /* Condition may be false on entry, so merge base_flow with body_flow and break_flow */
    oc_flow_copy(&ctx->flow, &base_flow);
    oc_sema_apply_narrowing(ctx, &f_facts);
    if (track.has_break) {
        OcFlowState merged;
        oc_flow_init(&merged);
        oc_flow_merge(ctx, &merged, &ctx->flow, &track.break_flow);
        oc_flow_copy(&ctx->flow, &merged);
        oc_flow_free(&merged);
    }
    /* Variables initialized inside the body become MAYBE if they were UNINIT before */
    size_t n = oc_min_size(ctx->flow.count, body_flow.count);
    for (size_t i = 0; i < n; i++) {
        if (ctx->flow.vars[i].init == OC_INIT_UNINIT && body_flow.vars[i].init != OC_INIT_UNINIT) {
            ctx->flow.vars[i].init = OC_INIT_MAYBE;
        }
        /* If loop body invalidated narrowing, clear it */
        if (body_flow.vars[i].narrowed_type == NULL && base_flow.vars[i].narrowed_type != NULL) {
            ctx->flow.vars[i].narrowed_type = NULL;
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

/* `for x in it` where `it` (or `*mut` to it) implements `Iterator[T]`: the loop calls
 * `it.next()` until it returns null. Returns false if the type is not an iterator. */
static bool check_for_iterator(OcSemaCtx *ctx, const OcStmt *stmt, const OcExprInfo *iter_info,
                               OcType **out_elem) {
    const OcExpr *iterable = stmt->as.for_stmt.iterable;
    OcType *it_ty = iter_info->type;
    bool through_ptr = false;
    if (it_ty->kind == OC_TY_PTR) {
        through_ptr = true;
        it_ty = it_ty->as.ptr.elem;
    }
    if (ctx->res->iface_iterator_item == NULL) return false;
    OcImplInfo *impl = oc_sema_find_impl_of(ctx, it_ty, ctx->res->iface_iterator_item);
    if (impl == NULL || impl->bad || !impl->members_ready || impl->method_count != 1u) return false;
    const OcMethodInfo *m = &impl->methods[0];
    if (m->fn_type == NULL || m->fn_type->kind != OC_TY_FN) return false;
    OcType *ret = m->fn_type->as.fn_type.ret_type;
    if (ret->kind != OC_TY_OPTIONAL) return false;
    *out_elem = ret->as.optional.inner;

    if (through_ptr) {
        if (!iter_info->type->as.ptr.is_mut) {
            oc_sema_error(ctx, iterable->span,
                          "cannot iterate through immutable pointer '%s'; 'next' needs '*mut %s'",
                          oc_type_to_cstr(&ctx->res->arena, iter_info->type),
                          oc_type_to_cstr(&ctx->res->arena, it_ty));
        }
    } else if (iter_info->is_lvalue) {
        if (!iter_info->is_mut_lvalue) {
            oc_sema_error(ctx, iterable->span, "cannot iterate over immutable iterator of type '%s'",
                          oc_type_to_cstr(&ctx->res->arena, it_ty));
            if (iter_info->lvalue_root != NULL && !iter_info->lvalue_root->is_param) {
                oc_sema_note(ctx, iter_info->lvalue_root->span,
                             "help: declare '" OC_STR_FMT "' as mutable with 'var " OC_STR_FMT " ...'",
                             OC_STR_ARG(iter_info->lvalue_root->name), OC_STR_ARG(iter_info->lvalue_root->name));
            }
        } else if (iter_info->lvalue_root != NULL && iter_info->lvalue_root->local_id != UINT32_MAX &&
                   !iter_info->lvalue_through_deref) {
            oc_sema_check_borrow(ctx, iter_info->lvalue_root, iter_info->has_lvalue_field,
                                 iter_info->lvalue_field, true, iterable->span);
        }
    } else if (oc_type_is_owning(it_ty)) {
        oc_sema_error(ctx, iterable->span,
                      "cannot iterate over a temporary owning iterator of type '%s'; bind it to a 'var' first",
                      oc_type_to_cstr(&ctx->res->arena, it_ty));
    }

    oc_sema_use_impl_method(ctx, impl, m, iterable->span);
    OcForIter *fi = OC_ARENA_NEW(&ctx->res->arena, OcForIter);
    OC_ASSERT(fi != NULL);
    memset(fi, 0, sizeof(*fi));
    oc_sema_fill_method_call(ctx, &fi->next, impl, m);
    fi->iter_type = iter_info->type;
    fi->item_type = ret;
    oc_ptrmap_put(&ctx->res->for_iters, &ctx->res->arena, stmt, fi);
    return true;
}

static void check_for_stmt(OcSemaCtx *ctx, const OcStmt *stmt) {
    OcTypeTable *tt = &ctx->res->types;
    OcExprInfo iter_info = oc_sema_check_expr_place(ctx, stmt->as.for_stmt.iterable);
    OcType *elem_ty = tt->ty_error;

    if (!oc_type_is_error(iter_info.type)) {
        if (iter_info.type->kind == OC_TY_RANGE) {
            elem_ty = iter_info.type->as.range.elem;
        } else if (iter_info.type->kind == OC_TY_SLICE) {
            elem_ty = iter_info.type->as.ptr.elem;
        } else if (iter_info.type->kind == OC_TY_ARRAY) {
            elem_ty = iter_info.type->as.array.elem;
        } else if (iter_info.type->kind == OC_TY_STR) {
            elem_ty = tt->ty_u8;
        } else if (!check_for_iterator(ctx, stmt, &iter_info, &elem_ty)) {
            oc_sema_error(ctx, stmt->as.for_stmt.iterable->span,
                          "cannot iterate over type '%s'; expected range, slice, array, 'str', "
                          "or a type that implements 'Iterator'",
                          oc_type_to_cstr(&ctx->res->arena, iter_info.type));
        }
    }
    if (!oc_type_is_error(elem_ty) && oc_type_is_owning(elem_ty)) {
        oc_sema_error(ctx, stmt->as.for_stmt.iterable->span,
                      "cannot iterate by value over owning element type '%s'",
                      oc_type_to_cstr(&ctx->res->arena, elem_ty));
        oc_sema_note(ctx, stmt->span,
                     "iterate by index (e.g. 'for i in 0..xs.len') and borrow each element");
        elem_ty = tt->ty_error;
    }

    OcFlowState base_flow, body_flow;
    oc_flow_init(&base_flow);
    oc_flow_init(&body_flow);
    oc_flow_copy(&base_flow, &ctx->flow);

    OcScope *prev_scope = ctx->scope;
    ctx->scope = oc_scope_new(&ctx->res->arena, prev_scope, OC_SCOPE_LOOP);
    uint32_t loop_scope_depth = ctx->scope->depth;

    if (stmt->as.for_stmt.has_index) {
        OcIdent ix = stmt->as.for_stmt.index_var;
        if (!oc_str_eq_cstr(ix.name, "_")) {
            OcSymbol *isym = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, ix.name, ix.span);
            isym->type = tt->ty_usize;
            isym->is_mut = false;
            oc_scope_insert(ctx->scope, isym);
            (void)oc_sema_register_local(ctx, isym, OC_INIT_INIT);
        }
    }

    OcIdent iv = stmt->as.for_stmt.iter_var;
    if (!oc_str_eq_cstr(iv.name, "_")) {
        OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, iv.name, iv.span);
        sym->type = elem_ty;
        sym->is_mut = false;
        if (stmt->as.for_stmt.has_index &&
            oc_str_eq(iv.name, stmt->as.for_stmt.index_var.name)) {
            oc_sema_error(ctx, iv.span, "the index and the element of a 'for' loop need different names");
        }
        oc_scope_insert(ctx->scope, sym);
        uint32_t id = oc_sema_register_local(ctx, sym, OC_INIT_INIT);
        if (oc_type_can_hold_ref(elem_ty)) {
            oc_flow_set_origin(ctx, id, iter_info.origin, stmt->span);
        }
    }

    push_loop_track(ctx, stmt->label.name, false, NULL, loop_scope_depth);
    oc_sema_check_block_stmts(ctx, stmt->as.for_stmt.body, NULL);
    if (!ctx->flow.terminated) {
        check_scope_exit_ownership(ctx, loop_scope_depth, OC_EXIT_SCOPE,
                                   stmt->as.for_stmt.body->span, false, false);
    }
    OcLoopTrack track = pop_loop_track(ctx);
    oc_flow_copy(&body_flow, &ctx->flow);
    oc_flow_release_scope_borrows(ctx, loop_scope_depth);
    ctx->scope = prev_scope;

    check_loop_backedge_ownership(ctx, &base_flow, &body_flow, &track, loop_scope_depth, stmt->span);

    /* Loop might execute 0 times, so merge base_flow with break_flow and mark MAYBE for body inits */
    oc_flow_copy(&ctx->flow, &base_flow);
    if (track.has_break) {
        OcFlowState merged;
        oc_flow_init(&merged);
        oc_flow_merge(ctx, &merged, &ctx->flow, &track.break_flow);
        oc_flow_copy(&ctx->flow, &merged);
        oc_flow_free(&merged);
    }
    size_t n = oc_min_size(ctx->flow.count, body_flow.count);
    for (size_t i = 0; i < n; i++) {
        if (ctx->flow.vars[i].init == OC_INIT_UNINIT && body_flow.vars[i].init != OC_INIT_UNINIT) {
            ctx->flow.vars[i].init = OC_INIT_MAYBE;
        }
    }

    oc_flow_free(&track.break_flow);
    oc_flow_free(&track.continue_flow);
    oc_flow_free(&base_flow);
    oc_flow_free(&body_flow);
}

static void check_loop_stmt(OcSemaCtx *ctx, const OcStmt *stmt, OcYield *y) {
    OcFlowState base_flow, body_flow;
    oc_flow_init(&base_flow);
    oc_flow_init(&body_flow);
    oc_flow_copy(&base_flow, &ctx->flow);

    uint32_t body_depth = ctx->scope->depth + 1u;
    push_loop_track(ctx, stmt->label.name, true, y, body_depth);
    if (stmt->as.loop_stmt.body != NULL) {
        oc_sema_check_block(ctx, stmt->as.loop_stmt.body, OC_SCOPE_LOOP);
    }
    OcLoopTrack track = pop_loop_track(ctx);
    oc_flow_copy(&body_flow, &ctx->flow);

    check_loop_backedge_ownership(ctx, &base_flow, &body_flow, &track, body_depth, stmt->span);

    if (!track.has_break) {
        /* Infinite loop with no break diverges */
        ctx->flow.terminated = true;
    } else {
        oc_flow_copy(&ctx->flow, &track.break_flow);
        ctx->flow.terminated = false;
    }
    oc_flow_free(&track.break_flow);
    oc_flow_free(&track.continue_flow);
    oc_flow_free(&base_flow);
    oc_flow_free(&body_flow);
}

static void check_match_stmt(OcSemaCtx *ctx, const OcStmt *stmt, OcYield *y) {
    OcExprInfo subj = oc_sema_check_expr_rvalue(ctx, stmt->as.match_stmt.subject, NULL);
    OcType *sty = subj.type;
    size_t arm_count = stmt->as.match_stmt.arm_count;

    /* Detect if subject is an optional local variable for null-pattern narrowing */
    const OcExpr *subj_unwrapped = unwrap_group_expr(stmt->as.match_stmt.subject);
    const OcSymbol *subj_opt_local = NULL;
    if (subj_unwrapped != NULL && subj_unwrapped->kind == OC_EXPR_IDENT &&
        !oc_type_is_error(sty) && sty->kind == OC_TY_OPTIONAL) {
        OcSymbol *s = oc_scope_lookup(ctx->scope, subj_unwrapped->as.ident.name);
        if (s != NULL && s->kind == OC_SYM_VAR && s->local_id != UINT32_MAX) {
            subj_opt_local = s;
        }
    }

    bool *enum_covered = NULL;
    size_t enum_vcount = 0;
    if (!oc_type_is_error(sty) && sty->kind == OC_TY_ENUM) {
        enum_vcount = sty->as.enum_info->variant_count;
    } else if (!oc_type_is_error(sty) && sty->kind == OC_TY_ERROR_SET) {
        enum_vcount = sty->as.error_set_info->variant_count; /* named error sets are closed */
    }
    if (enum_vcount > 0) {
        enum_covered = (bool *)calloc(enum_vcount, sizeof(bool));
        OC_ASSERT(enum_covered != NULL);
    }

    bool has_wildcard = false;
    bool seen_true = false;
    bool seen_false = false;
    bool seen_null = false;

    OcFlowState base_flow, merged_flow;
    oc_flow_init(&base_flow);
    oc_flow_init(&merged_flow);
    oc_flow_copy(&base_flow, &ctx->flow);
    bool have_merged = false;

    for (size_t i = 0; i < arm_count; i++) {
        const OcMatchArm *arm = &stmt->as.match_stmt.arms[i];
        const OcPattern *pat = arm->pattern;

        if (has_wildcard) {
            oc_sema_warning(ctx, arm->span, "unreachable match arm");
        }

        oc_flow_copy(&ctx->flow, &base_flow);
        OcScope *prev_scope = ctx->scope;
        ctx->scope = oc_scope_new(&ctx->res->arena, prev_scope, OC_SCOPE_BLOCK);
        uint32_t arm_depth = ctx->scope->depth;

        if (pat != NULL) {
            switch (pat->kind) {
                case OC_PAT_WILDCARD:
                    has_wildcard = true;
                    if (!oc_type_is_error(sty) && oc_type_is_owning(sty)) {
                        if (sty->kind == OC_TY_ENUM) {
                            const OcEnumInfo *ei = sty->as.enum_info;
                            for (size_t v = 0; v < ei->variant_count; v++) {
                                if (enum_covered != NULL && enum_covered[v]) continue;
                                bool has_own = false;
                                for (size_t p = 0; p < ei->variants[v].payload_count; p++) {
                                    if (oc_type_is_owning(ei->variants[v].payload_types[p])) {
                                        has_own = true;
                                        break;
                                    }
                                }
                                if (has_own) {
                                    oc_sema_error(ctx, pat->span,
                                                  "wildcard '_' cannot discard owning variant '" OC_STR_FMT "." OC_STR_FMT "'; match and consume its payload explicitly",
                                                  OC_STR_ARG(ei->name), OC_STR_ARG(ei->variants[v].name));
                                }
                            }
                        } else {
                            oc_sema_error(ctx, pat->span,
                                          "wildcard '_' cannot discard owning value of type '%s'; bind and consume it",
                                          oc_type_to_cstr(&ctx->res->arena, sty));
                        }
                    }
                    if (seen_null && subj_opt_local != NULL &&
                        subj_opt_local->local_id < ctx->flow.count) {
                        ctx->flow.vars[subj_opt_local->local_id].narrowed_type = sty->as.optional.inner;
                    }
                    break;

                case OC_PAT_LIT: {
                    OcExprInfo li = oc_sema_check_expr_rvalue(ctx, pat->as.lit_expr, sty);
                    oc_sema_check_coerce(ctx, pat->as.lit_expr, &li, sty, "match pattern");
                    if (pat->as.lit_expr != NULL) {
                        if (pat->as.lit_expr->kind == OC_EXPR_NULL_LIT) {
                            seen_null = true;
                        } else if (pat->as.lit_expr->kind == OC_EXPR_BOOL_LIT) {
                            if (pat->as.lit_expr->as.bool_val) seen_true = true;
                            else seen_false = true;
                        }
                    }
                    break;
                }

                case OC_PAT_PATH: {
                    size_t sc = pat->as.path.segment_count;
                    size_t bc = pat->as.path.binding_count;

                    if (!oc_type_is_error(sty) && sty->kind == OC_TY_ENUM) {
                        const OcEnumInfo *ei = sty->as.enum_info;
                        OcIdent vname = pat->as.path.segments[sc - 1u];
                        if (pat->as.path.generic_arg_count > 0 && sc >= 2u) {
                            OcTypeNode pty_node;
                            memset(&pty_node, 0, sizeof(pty_node));
                            pty_node.kind = OC_TYPE_INSTANCE;
                            pty_node.span = pat->span;
                            pty_node.as.instance.segments = pat->as.path.segments;
                            pty_node.as.instance.segment_count = sc - 1u;
                            pty_node.as.instance.args = pat->as.path.generic_args;
                            pty_node.as.instance.arg_count = pat->as.path.generic_arg_count;
                            OcType *pat_ty = oc_sema_resolve_type(ctx, &pty_node);
                            if (!oc_type_is_error(pat_ty) && !oc_type_eq(pat_ty, sty)) {
                                oc_sema_error(ctx, pat->span,
                                              "pattern enum '%s' does not match subject type '" OC_STR_FMT "'",
                                              oc_type_to_cstr(&ctx->res->arena, pat_ty),
                                              OC_STR_ARG(ei->name));
                            }
                        } else if (sc == 2u) {
                            OcStr expected_base = ei->base_name.len > 0 ? ei->base_name : ei->name;
                            if (!oc_str_eq(pat->as.path.segments[0].name, expected_base) &&
                                !oc_str_eq(pat->as.path.segments[0].name, ei->name)) {
                                oc_sema_error(ctx, pat->as.path.segments[0].span,
                                              "pattern enum '" OC_STR_FMT "' does not match subject type '" OC_STR_FMT "'",
                                              OC_STR_ARG(pat->as.path.segments[0].name),
                                              OC_STR_ARG(ei->name));
                            }
                        } else if (sc == 3u) {
                            OcStr expected_base = ei->base_name.len > 0 ? ei->base_name : ei->name;
                            if (!oc_str_eq(pat->as.path.segments[1].name, expected_base)) {
                                oc_sema_error(ctx, pat->as.path.segments[1].span,
                                              "pattern enum '" OC_STR_FMT "' does not match subject type '" OC_STR_FMT "'",
                                              OC_STR_ARG(pat->as.path.segments[1].name),
                                              OC_STR_ARG(ei->name));
                            }
                        } else if (sc > 3u) {
                            oc_sema_error(ctx, pat->span, "invalid enum pattern path");
                        }

                        const OcEnumVariantInfo *v = oc_enum_find_variant(ei, vname.name);
                        if (v == NULL) {
                            OcStr *vnames = NULL;
                            if (ei->variant_count > 0) {
                                vnames = OC_ARENA_NEW_ARRAY(&ctx->res->arena, OcStr, ei->variant_count);
                                for (size_t k = 0; k < ei->variant_count; k++) {
                                    vnames[k] = ei->variants[k].name;
                                }
                            }
                            OcStr sug = oc_find_closest_name(vname.name, vnames, ei->variant_count);
                            if (sug.len > 0) {
                                oc_sema_error(ctx, vname.span,
                                              "enum '" OC_STR_FMT "' has no variant '" OC_STR_FMT "'; did you mean '" OC_STR_FMT "'?",
                                              OC_STR_ARG(ei->name), OC_STR_ARG(vname.name), OC_STR_ARG(sug));
                            } else {
                                oc_sema_error(ctx, vname.span,
                                              "enum '" OC_STR_FMT "' has no variant '" OC_STR_FMT "'",
                                              OC_STR_ARG(ei->name), OC_STR_ARG(vname.name));
                            }
                        } else {
                            if (enum_covered != NULL && v->tag_value < enum_vcount) {
                                if (enum_covered[v->tag_value]) {
                                    oc_sema_warning(ctx, pat->span,
                                                    "duplicate match arm for variant '" OC_STR_FMT "." OC_STR_FMT "'",
                                                    OC_STR_ARG(ei->name), OC_STR_ARG(v->name));
                                }
                                enum_covered[v->tag_value] = true;
                            }
                            if (bc != v->payload_count) {
                                oc_sema_error(ctx, pat->span,
                                              "variant '" OC_STR_FMT "." OC_STR_FMT "' has %zu payload%s, but pattern binds %zu",
                                              OC_STR_ARG(ei->name), OC_STR_ARG(v->name),
                                              v->payload_count, v->payload_count == 1u ? "" : "s", bc);
                            }
                            size_t nbind = oc_min_size(bc, v->payload_count);
                            for (size_t b = 0; b < nbind; b++) {
                                OcIdent bid = pat->as.path.bindings[b];
                                if (oc_str_eq_cstr(bid.name, "_")) {
                                    if (oc_type_is_owning(v->payload_types[b])) {
                                        oc_sema_error(ctx, bid.span,
                                                      "cannot discard owning payload of type '%s' with '_'; bind and consume it",
                                                      oc_type_to_cstr(&ctx->res->arena, v->payload_types[b]));
                                    }
                                    continue;
                                }
                                OcSymbol *bsym = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, bid.name, bid.span);
                                bsym->type = v->payload_types[b];
                                bsym->is_mut = false;
                                if (!oc_scope_insert(ctx->scope, bsym)) {
                                    oc_sema_error(ctx, bid.span, "duplicate pattern binding '" OC_STR_FMT "'",
                                                  OC_STR_ARG(bid.name));
                                } else {
                                    uint32_t lid = oc_sema_register_local(ctx, bsym, OC_INIT_INIT);
                                    if (oc_type_can_hold_ref(bsym->type)) {
                                        oc_flow_set_origin(ctx, lid, subj.origin, stmt->span);
                                    }
                                }
                            }
                        }
                    } else if (!oc_type_is_error(sty) && sty->kind == OC_TY_ERROR_SET) {
                        const OcErrorSetInfo *ei = sty->as.error_set_info;
                        OcIdent vname = pat->as.path.segments[sc - 1u];
                        if (sc >= 2u && !oc_str_eq(pat->as.path.segments[sc - 2u].name, ei->name)) {
                            oc_sema_error(ctx, pat->as.path.segments[sc - 2u].span,
                                          "pattern error set '" OC_STR_FMT "' does not match subject type '" OC_STR_FMT "'",
                                          OC_STR_ARG(pat->as.path.segments[sc - 2u].name), OC_STR_ARG(ei->name));
                        } else if (bc > 0u) {
                            oc_sema_error(ctx, pat->span, "error set variants carry no payload to bind");
                        }
                        size_t vidx = ei->variant_count;
                        for (size_t k = 0; k < ei->variant_count; k++) {
                            if (oc_str_eq(ei->variants[k].name, vname.name)) {
                                vidx = k;
                                break;
                            }
                        }
                        if (vidx == ei->variant_count) {
                            oc_sema_error(ctx, vname.span,
                                          "error set '" OC_STR_FMT "' has no variant '" OC_STR_FMT "'",
                                          OC_STR_ARG(ei->name), OC_STR_ARG(vname.name));
                        } else if (enum_covered != NULL) {
                            if (enum_covered[vidx]) {
                                oc_sema_warning(ctx, pat->span,
                                                "duplicate match arm for error '" OC_STR_FMT "." OC_STR_FMT "'",
                                                OC_STR_ARG(ei->name), OC_STR_ARG(vname.name));
                            }
                            enum_covered[vidx] = true;
                        }
                    } else if (sc == 1u && bc == 0u) {
                        /* Catch-all variable binding pattern (e.g. `val => ...`) */
                        has_wildcard = true;
                        OcIdent bid = pat->as.path.segments[0];
                        OcType *bind_ty = (seen_null && !oc_type_is_error(sty) && sty->kind == OC_TY_OPTIONAL)
                            ? sty->as.optional.inner
                            : sty;
                        OcSymbol *bsym = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, bid.name, bid.span);
                        bsym->type = bind_ty;
                        bsym->is_mut = false;
                        oc_scope_insert(ctx->scope, bsym);
                        uint32_t lid = oc_sema_register_local(ctx, bsym, OC_INIT_INIT);
                        oc_flow_set_origin(ctx, lid, subj.origin, stmt->span);
                    } else if (!oc_type_is_error(sty)) {
                        oc_sema_error(ctx, pat->span,
                                      "path pattern cannot match value of type '%s'",
                                      oc_type_to_cstr(&ctx->res->arena, sty));
                    }
                    break;
                }
            }
        }

        if (arm->body_block != NULL) {
            oc_sema_check_block_stmts(ctx, arm->body_block, y);
        } else if (arm->body_stmt != NULL) {
            oc_sema_check_stmt(ctx, arm->body_stmt);
        } else if (arm->body_expr != NULL) {
            if (y != NULL) {
                yield_expr(ctx, y, arm->body_expr);
            } else if (arm->body_expr->kind == OC_EXPR_STMT) {
                /* `X => if c { ... }` in a statement `match` is just a statement */
                oc_sema_check_stmt(ctx, arm->body_expr->as.stmt_expr.stmt);
            } else {
                oc_sema_check_expr_rvalue(ctx, arm->body_expr, NULL);
            }
        }

        if (!ctx->flow.terminated) {
            check_scope_exit_ownership(ctx, arm_depth, OC_EXIT_SCOPE, arm->span, false, false);
        }
        oc_flow_release_scope_borrows(ctx, arm_depth);
        ctx->scope = prev_scope;

        if (!have_merged) {
            oc_flow_copy(&merged_flow, &ctx->flow);
            have_merged = true;
        } else {
            OcFlowState next_m;
            oc_flow_init(&next_m);
            oc_flow_merge(ctx, &next_m, &merged_flow, &ctx->flow);
            oc_flow_copy(&merged_flow, &next_m);
            oc_flow_free(&next_m);
        }
    }

    /* Exhaustiveness verification */
    bool exhaustive = has_wildcard;
    if (!oc_type_is_error(sty)) {
        if (sty->kind == OC_TY_ENUM && !has_wildcard) {
            const OcEnumInfo *ei = sty->as.enum_info;
            OcStrBuf missing;
            oc_strbuf_init(&missing);
            size_t miss_count = 0;
            for (size_t v = 0; v < enum_vcount; v++) {
                if (!enum_covered[v]) {
                    if (miss_count > 0) oc_strbuf_push_cstr(&missing, ", ");
                    oc_strbuf_push_str(&missing, ei->name);
                    oc_strbuf_push_char(&missing, '.');
                    oc_strbuf_push_str(&missing, ei->variants[v].name);
                    miss_count++;
                }
            }
            if (miss_count > 0) {
                oc_sema_error(ctx, stmt->span,
                              "non-exhaustive match on enum '" OC_STR_FMT "': missing %s",
                              OC_STR_ARG(ei->name), oc_strbuf_cstr(&missing));
            } else {
                exhaustive = true;
            }
            oc_strbuf_free(&missing);
        } else if (sty->kind == OC_TY_ERROR_SET && !has_wildcard) {
            const OcErrorSetInfo *ei = sty->as.error_set_info;
            OcStrBuf missing;
            oc_strbuf_init(&missing);
            size_t miss_count = 0;
            for (size_t v = 0; v < enum_vcount; v++) {
                if (!enum_covered[v]) {
                    if (miss_count > 0) oc_strbuf_push_cstr(&missing, ", ");
                    oc_strbuf_push_str(&missing, ei->name);
                    oc_strbuf_push_char(&missing, '.');
                    oc_strbuf_push_str(&missing, ei->variants[v].name);
                    miss_count++;
                }
            }
            if (miss_count > 0) {
                oc_sema_error(ctx, stmt->span,
                              "non-exhaustive match on error set '" OC_STR_FMT "': missing %s",
                              OC_STR_ARG(ei->name), oc_strbuf_cstr(&missing));
            } else {
                exhaustive = true;
            }
            oc_strbuf_free(&missing);
        } else if (sty->kind == OC_TY_BOOL && !has_wildcard) {
            if (seen_true && seen_false) {
                exhaustive = true;
            } else {
                oc_sema_error(ctx, stmt->span,
                              "non-exhaustive match on 'bool': missing '%s'",
                              seen_true ? "false" : "true");
            }
        } else if (!has_wildcard) {
            oc_sema_error(ctx, stmt->span,
                          "non-exhaustive match on '%s'; add a '_' wildcard arm",
                          oc_type_to_cstr(&ctx->res->arena, sty));
        }
    } else {
        exhaustive = true;
    }

    if (have_merged && exhaustive) {
        oc_flow_copy(&ctx->flow, &merged_flow);
    } else if (have_merged) {
        OcFlowState next_m;
        oc_flow_init(&next_m);
        oc_flow_merge(ctx, &next_m, &base_flow, &merged_flow);
        oc_flow_copy(&ctx->flow, &next_m);
        oc_flow_free(&next_m);
    } else {
        oc_flow_copy(&ctx->flow, &base_flow);
    }

    free(enum_covered);
    oc_flow_free(&base_flow);
    oc_flow_free(&merged_flow);
}

void oc_sema_check_block(OcSemaCtx *ctx, const OcStmt *block, OcScopeKind scope_kind) {
    check_scoped_block(ctx, block, scope_kind, NULL);
}

void oc_sema_check_stmt(OcSemaCtx *ctx, const OcStmt *stmt) {
    check_stmt_impl(ctx, stmt, NULL);
}

/* `y` is non-NULL when the statement is used as a value (see check_value_stmt) */
static void check_stmt_impl(OcSemaCtx *ctx, const OcStmt *stmt, OcYield *y) {
    if (stmt == NULL) return;

    if (ctx->flow.terminated && !ctx->flow.warned_unreachable) {
        oc_sema_warning(ctx, stmt->span, "unreachable statement");
        ctx->flow.warned_unreachable = true;
    }

    switch (stmt->kind) {
        case OC_STMT_BLOCK:
            check_scoped_block(ctx, stmt, OC_SCOPE_BLOCK, y);
            break;

        case OC_STMT_LET:
        case OC_STMT_VAR:
        case OC_STMT_CONST:
            check_binding_stmt(ctx, stmt);
            break;

        case OC_STMT_RETURN:
            check_return_stmt(ctx, stmt);
            break;

        case OC_STMT_DEFER:
        case OC_STMT_ERRDEFER: {
            bool is_errdefer = (stmt->kind == OC_STMT_ERRDEFER);
            if (is_errdefer &&
                (!ctx->in_fn || ctx->current_ret_type == NULL ||
                 ctx->current_ret_type->kind != OC_TY_ERROR_UNION)) {
                oc_sema_error(ctx, stmt->span,
                              "'errdefer' can only be used in functions returning an error union");
            }
            ctx->defer_depth++;
            OcFlowState saved;
            oc_flow_init(&saved);
            oc_flow_copy(&saved, &ctx->flow);
            oc_sema_check_stmt(ctx, stmt->as.defer_stmt.body);

            /* Record which owning bindings/fields this defer/errdefer definitely consumes */
            uint32_t ddepth = ctx->scope != NULL ? ctx->scope->depth : 0u;
            size_t n = oc_min_size(saved.count, ctx->flow.count);
            for (size_t i = 0; i < n; i++) {
                if (saved.vars[i].moved != OC_MOVE_MOVED && ctx->flow.vars[i].moved == OC_MOVE_MOVED) {
                    if (is_errdefer) {
                        if (saved.vars[i].defer_consumed || saved.vars[i].errdefer_consumed) {
                            const OcSymbol *s = i < ctx->local_count ? ctx->locals[i] : NULL;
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
                            const OcSymbol *s = i < ctx->local_count ? ctx->locals[i] : NULL;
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
            size_t nf = oc_min_size(saved.self_field_count, ctx->flow.self_field_count);
            for (size_t f = 0; f < nf; f++) {
                if (saved.self_fields[f].moved != OC_MOVE_MOVED &&
                    ctx->flow.self_fields[f].moved == OC_MOVE_MOVED) {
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

            oc_flow_copy(&ctx->flow, &saved);
            oc_flow_free(&saved);
            ctx->defer_depth--;
            break;
        }

        case OC_STMT_BREAK: {
            OcLoopTrack *tr = NULL;
            if (ctx->defer_depth > 0u) {
                oc_sema_error(ctx, stmt->span, "'break' is not allowed inside 'defer' or 'errdefer'");
            } else if (ctx->loop_depth == 0u) {
                oc_sema_error(ctx, stmt->span, "'break' outside of loop");
            } else {
                tr = find_loop_track(ctx, stmt->as.jump.label);
            }
            const OcExpr *bval = stmt->as.jump.value;
            if (bval != NULL) {
                if (tr != NULL && tr->yield != NULL) {
                    yield_expr(ctx, tr->yield, bval);
                } else {
                    if (tr != NULL && !tr->is_loop) {
                        oc_sema_error(ctx, bval->span,
                                      "only 'loop' can produce a value with 'break', not 'for' or 'while'");
                    } else if (tr != NULL) {
                        oc_sema_error(ctx, bval->span,
                                      "'break' has a value, but this 'loop' is not used as a value");
                    }
                    oc_sema_check_expr_rvalue(ctx, bval, NULL);
                }
            } else if (tr != NULL && tr->yield != NULL) {
                oc_sema_error(ctx, stmt->span,
                              "this 'loop' is used as a value, so 'break' needs one: 'break <value>'");
            }
            if (tr != NULL) {
                check_scope_exit_ownership(ctx, tr->scope_depth, OC_EXIT_BREAK, stmt->span, false, false);
                /* Resolve any inner-loop defers on outer locals before recording break_flow */
                OcFlowState cur_copy;
                oc_flow_init(&cur_copy);
                oc_flow_copy(&cur_copy, &ctx->flow);
                cur_copy.terminated = false;
                size_t cn = oc_min_size(cur_copy.count, ctx->local_count);
                for (size_t i = 0; i < cn; i++) {
                    if (ctx->locals[i] != NULL && ctx->locals[i]->scope_depth < tr->scope_depth) {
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
            ctx->flow.terminated = true;
            break;
        }

        case OC_STMT_CONTINUE: {
            OcLoopTrack *tr = NULL;
            if (ctx->defer_depth > 0u) {
                oc_sema_error(ctx, stmt->span, "'continue' is not allowed inside 'defer' or 'errdefer'");
            } else if (ctx->loop_depth == 0u) {
                oc_sema_error(ctx, stmt->span, "'continue' outside of loop");
            } else {
                tr = find_loop_track(ctx, stmt->as.jump.label);
            }
            if (tr != NULL) {
                check_scope_exit_ownership(ctx, tr->scope_depth, OC_EXIT_CONTINUE, stmt->span, false, false);
                OcFlowState cur_copy;
                oc_flow_init(&cur_copy);
                oc_flow_copy(&cur_copy, &ctx->flow);
                cur_copy.terminated = false;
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
            ctx->flow.terminated = true;
            break;
        }

        case OC_STMT_ASSERT: {
            OcNarrowList t_facts = { 0 }, f_facts = { 0 };
            OcExprInfo ci = oc_sema_check_cond_with_narrowing(ctx, stmt->as.assert_stmt.cond, &t_facts, &f_facts);
            if (!oc_type_is_error(ci.type) && ci.type->kind != OC_TY_BOOL) {
                oc_sema_report_type_mismatch(ctx, stmt->as.assert_stmt.cond->span, "'assert' condition",
                                             ctx->res->types.ty_bool, ci.type);
            }
            if (stmt->as.assert_stmt.msg != NULL) {
                (void)oc_sema_check_panic_message(ctx, stmt->as.assert_stmt.msg);
            }
            if (ci.is_const && ci.const_val.kind == OC_CONST_BOOL && !ci.const_val.bool_val) {
                ctx->flow.terminated = true; /* `assert(false)` always panics */
            } else {
                oc_sema_apply_narrowing(ctx, &t_facts); /* After `assert(x != null)`, `x` is not null */
            }
            oc_narrow_list_free(&t_facts);
            oc_narrow_list_free(&f_facts);
            break;
        }

        case OC_STMT_IF:
            check_if_stmt(ctx, stmt, y);
            break;

        case OC_STMT_WHILE:
            check_while_stmt(ctx, stmt);
            break;

        case OC_STMT_FOR:
            check_for_stmt(ctx, stmt);
            break;

        case OC_STMT_LOOP:
            check_loop_stmt(ctx, stmt, y);
            break;

        case OC_STMT_MATCH:
            check_match_stmt(ctx, stmt, y);
            break;

        case OC_STMT_UNSAFE: {
            size_t entry_idx = oc_sema_add_unsafe_entry(ctx, OC_UNSAFE_BLOCK, stmt->span,
                                                        ctx->current_fn_name, OC_STR_LIT(""));
            size_t prev_idx = ctx->active_unsafe_entry_idx;
            bool prev_has = ctx->has_active_unsafe_entry;
            ctx->active_unsafe_entry_idx = entry_idx;
            ctx->has_active_unsafe_entry = true;
            ctx->unsafe_depth++;

            check_scoped_block(ctx, stmt->as.unsafe_stmt.body, OC_SCOPE_BLOCK, y);

            ctx->unsafe_depth--;
            ctx->active_unsafe_entry_idx = prev_idx;
            ctx->has_active_unsafe_entry = prev_has;
            break;
        }

        case OC_STMT_WITH: {
            OcExprInfo init_info = oc_sema_check_expr_rvalue(ctx, stmt->as.with_stmt.init, NULL);
            OcType *res_ty = oc_sema_default_type(ctx, init_info.type);
            oc_ptrmap_put(&ctx->res->stmt_types, &ctx->res->arena, stmt, res_ty);

            /* If the scoped resource is a struct with `deinit(take self)`, ensure
             * `deinit` is type-checked and lowered for automatic cleanup on scope exit. */
            bool has_valid_deinit = false;
            if (res_ty != NULL && res_ty->kind == OC_TY_STRUCT) {
                const OcStructInfo *si = res_ty->as.struct_info;
                const OcMethodInfo *dm = oc_struct_find_method(si, OC_STR_LIT("deinit"));
                if (dm != NULL && !dm->is_generic && dm->self_kind == OC_SELF_TAKE &&
                    dm->fn_type != NULL && dm->fn_type->as.fn_type.param_count == 0u) {
                    oc_sema_ensure_inst_method_checked(ctx, si, dm, stmt->span);
                    has_valid_deinit = true;
                }
            }
            if (res_ty != NULL && !oc_type_is_error(res_ty) && oc_type_is_owning(res_ty) && !has_valid_deinit) {
                oc_sema_error(ctx, stmt->as.with_stmt.init->span,
                              "'with' requires a struct with 'fn deinit(take self)', but '%s' has none",
                              oc_type_to_cstr(&ctx->res->arena, res_ty));
            }

            OcScope *prev_scope = ctx->scope;
            ctx->scope = oc_scope_new(&ctx->res->arena, prev_scope, OC_SCOPE_BLOCK);
            uint32_t with_depth = ctx->scope->depth;

            OcIdent bname = stmt->as.with_stmt.binding_name;
            if (!oc_str_eq_cstr(bname.name, "_")) {
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, bname.name, bname.span);
                sym->type = res_ty;
                sym->is_mut = true;
                sym->is_scoped_resource = true;
                sym->stmt_decl = stmt;
                sym->is_resolved = true;
                oc_scope_insert(ctx->scope, sym);
                uint32_t id = oc_sema_register_local(ctx, sym, OC_INIT_INIT);
                oc_flow_set_origin(ctx, id, init_info.origin, stmt->span);
            }

            if (stmt->as.with_stmt.body != NULL && stmt->as.with_stmt.body->kind == OC_STMT_BLOCK) {
                for (size_t i = 0; i < stmt->as.with_stmt.body->as.block.stmt_count; i++) {
                    oc_sema_check_stmt(ctx, stmt->as.with_stmt.body->as.block.stmts[i]);
                }
            }

            if (!ctx->flow.terminated) {
                check_scope_exit_ownership(ctx, with_depth, OC_EXIT_SCOPE, stmt->span, false, false);
            }
            oc_flow_release_scope_borrows(ctx, with_depth);
            ctx->scope = prev_scope;
            break;
        }

        case OC_STMT_COMPTIME_IF: {
            OcExprInfo ci = oc_sema_check_expr_rvalue(ctx, stmt->as.comptime_if.cond, ctx->res->types.ty_bool);
            if (!oc_type_is_error(ci.type) && ci.type->kind != OC_TY_BOOL) {
                oc_sema_report_type_mismatch(ctx, stmt->as.comptime_if.cond->span, "'comptime if' condition",
                                             ctx->res->types.ty_bool, ci.type);
            }
            OcConstVal cv;
            memset(&cv, 0, sizeof(cv));
            bool taken = false;
            if (oc_comptime_eval_expr(ctx, stmt->as.comptime_if.cond, &cv)) {
                taken = (cv.kind == OC_CONST_BOOL) ? cv.bool_val : (cv.u64_val != 0u);
            }
            uint64_t *stored = OC_ARENA_NEW(&ctx->res->arena, uint64_t);
            OC_ASSERT(stored != NULL);
            *stored = taken ? 1u : 0u;
            oc_ptrmap_put(&ctx->res->expr_consts, &ctx->res->arena, stmt, stored);
            if (taken) {
                if (stmt->as.comptime_if.then_block != NULL) {
                    oc_sema_check_block(ctx, stmt->as.comptime_if.then_block, OC_SCOPE_BLOCK);
                }
            } else if (stmt->as.comptime_if.else_branch != NULL) {
                oc_sema_check_stmt(ctx, stmt->as.comptime_if.else_branch);
            }
            break;
        }

        case OC_STMT_COMPTIME_ASSERT: {
            OcExprInfo ci = oc_sema_check_expr_rvalue(ctx, stmt->as.comptime_assert.cond, ctx->res->types.ty_bool);
            if (!oc_type_is_error(ci.type) && ci.type->kind != OC_TY_BOOL) {
                oc_sema_report_type_mismatch(ctx, stmt->as.comptime_assert.cond->span, "'comptime assert' condition",
                                             ctx->res->types.ty_bool, ci.type);
                break;
            }
            OcConstVal cv;
            memset(&cv, 0, sizeof(cv));
            if (oc_comptime_eval_expr(ctx, stmt->as.comptime_assert.cond, &cv)) {
                bool ok = (cv.kind == OC_CONST_BOOL) ? cv.bool_val : (cv.u64_val != 0u);
                if (!ok) {
                    if (stmt->as.comptime_assert.has_msg) {
                        oc_sema_error(ctx, stmt->span, "comptime assertion failed: " OC_STR_FMT,
                                      OC_STR_ARG(stmt->as.comptime_assert.msg));
                    } else {
                        oc_sema_error(ctx, stmt->span, "comptime assertion failed");
                    }
                }
            }
            break;
        }

        case OC_STMT_ASSIGN:
            check_assign_stmt(ctx, stmt);
            break;

        case OC_STMT_EXPR: {
            OcExprInfo ei = oc_sema_check_expr_rvalue(ctx, stmt->as.expr_stmt.expr, NULL);
            if (!oc_type_is_error(ei.type) && oc_type_is_owning(ei.type)) {
                oc_sema_error(ctx, stmt->as.expr_stmt.expr->span,
                              "owning value of type '%s' is discarded without being consumed",
                              oc_type_to_cstr(&ctx->res->arena, ei.type));
                oc_sema_note(ctx, stmt->span, "bind it to a variable and consume or '.deinit()' it");
            }
            break;
        }
    }
}

/* --- Function & Method Body Entry --- */

void oc_sema_check_fn_body(OcSemaCtx *ctx, const OcItem *fn_item, OcType *fn_type,
                           OcStructInfo *owner_struct) {
    if (fn_item == NULL || fn_item->as.fn_decl.body == NULL) {
        return;
    }

    OcScope *prev_scope = ctx->scope;
    ctx->scope = oc_scope_new(&ctx->res->arena, prev_scope, OC_SCOPE_FN);
    ctx->fn_scope_depth = ctx->scope->depth;

    /* Reset per-function local table and flow state */
    ctx->local_count = 0;
    ctx->flow.count = 0;
    oc_flow_ensure_self_fields(&ctx->flow, 0u);
    ctx->flow.terminated = false;
    ctx->flow.warned_unreachable = false;
    ctx->loop_depth = 0;
    ctx->defer_depth = 0;
    ctx->unsafe_depth = 0;
    ctx->has_active_unsafe_entry = false;

    ctx->in_fn = true;
    ctx->current_fn_name = fn_item->as.fn_decl.name.name;
    ctx->current_ret_type = fn_type->as.fn_type.ret_type;
    ctx->current_struct = owner_struct;
    ctx->current_self_sym = NULL;
    ctx->current_fn_is_deinit = (owner_struct != NULL &&
                                 oc_str_eq_cstr(fn_item->as.fn_decl.name.name, "deinit"));

    /* Format qualified name for method audit/diagnostics (e.g. Counter.tick) */
    if (owner_struct != NULL) {
        OcStrBuf qname;
        oc_strbuf_init(&qname);
        oc_strbuf_push_str(&qname, owner_struct->name);
        oc_strbuf_push_char(&qname, '.');
        oc_strbuf_push_str(&qname, fn_item->as.fn_decl.name.name);
        char *copy = oc_arena_strdup_n(&ctx->res->arena, oc_strbuf_cstr(&qname), qname.len);
        if (copy != NULL) {
            ctx->current_fn_name = oc_str_from_parts(copy, qname.len);
        }
        oc_strbuf_free(&qname);
    }

    /* Bind parameters into function scope */
    size_t sig_idx = 0;
    for (size_t i = 0; i < fn_item->as.fn_decl.param_count; i++) {
        const OcParam *p = &fn_item->as.fn_decl.params[i];
        if (p->is_self) {
            const OcImplInfo *impl = (const OcImplInfo *)oc_ptrmap_get(&ctx->res->impl_fn_owner, fn_item);
            if (owner_struct != NULL || impl != NULL) {
                OcType *self_ty = impl != NULL ? impl->target : owner_struct->self_type;
                if (self_ty == NULL) {
                    OcSymbol *struct_sym = oc_scope_lookup(ctx->cur_module_scope, owner_struct->name);
                    self_ty = struct_sym != NULL ? struct_sym->type : ctx->res->types.ty_error;
                }
                OcSymbol *ss = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, OC_STR_LIT("self"), p->span);
                ss->type = self_ty;
                ss->is_mut = (p->self_kind == OC_SELF_MUT_REF || p->self_kind == OC_SELF_TAKE);
                ss->is_param = true;
                ss->is_self = true;
                ss->self_kind = p->self_kind;
                oc_scope_insert(ctx->scope, ss);
                oc_sema_register_local(ctx, ss, OC_INIT_INIT);
                if (p->self_kind == OC_SELF_TAKE && owner_struct != NULL && owner_struct->field_count > 0u) {
                    oc_flow_ensure_self_fields(&ctx->flow, owner_struct->field_count);
                }
                ctx->current_self_sym = ss;
            }
            continue;
        }

        OcType *pty = sig_idx < fn_type->as.fn_type.param_count
            ? fn_type->as.fn_type.params[sig_idx]
            : ctx->res->types.ty_error;
        sig_idx++;

        if (oc_str_eq_cstr(p->name.name, "_")) {
            if (!oc_type_is_error(pty) && oc_type_is_owning(pty)) {
                oc_sema_error(ctx, p->name.span,
                              "cannot discard owning parameter of type '%s' with '_'",
                              oc_type_to_cstr(&ctx->res->arena, pty));
            }
            continue;
        }
        OcSymbol *ps = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, p->name.name, p->name.span);
        ps->type = pty;
        ps->is_mut = false;
        ps->is_param = true;
        if (oc_scope_insert(ctx->scope, ps)) {
            oc_sema_register_local(ctx, ps, OC_INIT_INIT);
        }
    }

    /* Check body statements directly inside function scope */
    const OcStmt *body = fn_item->as.fn_decl.body;
    if (body->kind == OC_STMT_BLOCK) {
        for (size_t i = 0; i < body->as.block.stmt_count; i++) {
            oc_sema_check_stmt(ctx, body->as.block.stmts[i]);
        }
    }

    if (!ctx->flow.terminated) {
        check_scope_exit_ownership(ctx, ctx->fn_scope_depth, OC_EXIT_SCOPE,
                                   fn_item->as.fn_decl.name.span, false, false);
    }

    /* Missing return check for non-void functions */
    OcType *ret = ctx->current_ret_type;
    bool needs_explicit_return = (ret != NULL) &&
                                 !oc_type_is_error(ret) &&
                                 (ret->kind != OC_TY_VOID) &&
                                 !(ret->kind == OC_TY_ERROR_UNION &&
                                   ret->as.error_union.ok_type->kind == OC_TY_VOID);
    if (needs_explicit_return && !ctx->flow.terminated) {
        oc_sema_error(ctx, fn_item->as.fn_decl.name.span,
                      "function '" OC_STR_FMT "' may exit without returning a value of type '%s'",
                      OC_STR_ARG(ctx->current_fn_name),
                      oc_type_to_cstr(&ctx->res->arena, ret));
    }

    ctx->in_fn = false;
    ctx->current_struct = NULL;
    ctx->current_self_sym = NULL;
    ctx->current_fn_is_deinit = false;
    ctx->scope = prev_scope;
}
