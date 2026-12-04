#include "sema/sema_internal.h"

#include <string.h>

/* --- Lightweight Narrowing State (Pass A: Type Checking) --- */

void oc_narrow_state_init(OcNarrowState *s) {
    s->narrowed = NULL;
    s->count = 0;
    s->cap = 0;
    s->terminated = false;
    s->warned_unreachable = false;
}

void oc_narrow_state_free(OcNarrowState *s) {
    if (s == NULL) return;
    free(s->narrowed);
    s->narrowed = NULL;
    s->count = 0;
    s->cap = 0;
    s->terminated = false;
    s->warned_unreachable = false;
}

void oc_narrow_state_ensure(OcNarrowState *s, size_t count) {
    if (count <= s->cap) {
        if (count > s->count) {
            memset(s->narrowed + s->count, 0, (count - s->count) * sizeof(OcType *));
            s->count = count;
        }
        return;
    }
    size_t nc = s->cap == 0 ? 16u : s->cap * 2u;
    while (nc < count) nc *= 2u;
    OcType **next = (OcType **)realloc(s->narrowed, nc * sizeof(OcType *));
    OC_ASSERT(next != NULL);
    memset(next + s->count, 0, (nc - s->count) * sizeof(OcType *));
    s->narrowed = next;
    s->cap = nc;
    s->count = count;
}

void oc_narrow_state_copy(OcNarrowState *dst, const OcNarrowState *src) {
    oc_narrow_state_ensure(dst, src->count);
    dst->count = src->count;
    if (src->count > 0) {
        memcpy(dst->narrowed, src->narrowed, src->count * sizeof(OcType *));
    }
    dst->terminated = src->terminated;
    dst->warned_unreachable = src->warned_unreachable;
}

void oc_narrow_state_merge(OcNarrowState *dst, const OcNarrowState *a, const OcNarrowState *b) {
    if (a->terminated && b->terminated) {
        oc_narrow_state_copy(dst, a);
        dst->terminated = true;
        return;
    }
    if (a->terminated) {
        oc_narrow_state_copy(dst, b);
        return;
    }
    if (b->terminated) {
        oc_narrow_state_copy(dst, a);
        return;
    }
    size_t n = oc_max_size(a->count, b->count);
    oc_narrow_state_ensure(dst, n);
    dst->count = n;
    dst->terminated = false;
    dst->warned_unreachable = a->warned_unreachable && b->warned_unreachable;
    for (size_t i = 0; i < n; i++) {
        OcType *ta = i < a->count ? a->narrowed[i] : NULL;
        OcType *tb = i < b->count ? b->narrowed[i] : NULL;
        dst->narrowed[i] = (ta != NULL && tb != NULL && oc_type_eq(ta, tb)) ? ta : NULL;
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
        if (id < ctx->fn.narrow.count) {
            if (facts->items[i].known_null) {
                ctx->fn.narrow.narrowed[id] = NULL;
            } else if (facts->items[i].narrowed_type != NULL) {
                ctx->fn.narrow.narrowed[id] = facts->items[i].narrowed_type;
            }
        }
    }
}

void oc_sema_apply_safety_null_facts(OcSemaCtx *ctx, const OcNarrowList *facts) {
    if (facts == NULL) return;
    for (size_t i = 0; i < facts->count; i++) {
        uint32_t id = facts->items[i].local_id;
        if (id < ctx->fn.flow.count) {
            if (facts->items[i].known_null) {
                ctx->fn.flow.vars[id].known_null = true;
                ctx->fn.flow.vars[id].may_hold_resource = false;
                ctx->fn.flow.vars[id].holds_borrow = false;
                ctx->fn.flow.vars[id].origin = oc_origin_none();
            } else if (facts->items[i].narrowed_type != NULL) {
                ctx->fn.flow.vars[id].known_null = false;
            }
        }
    }
}

/* Extracts null/non-null facts from an already type-checked condition (used by Pass B). */
void oc_sema_extract_null_facts(const OcSemaResult *res, const OcExpr *cond,
                                OcNarrowList *out_true, OcNarrowList *out_false) {
    const OcExpr *inner = oc_sema_unwrap_group(cond);
    if (inner == NULL) return;

    if (inner->kind == OC_EXPR_UNARY && inner->as.unary.op == OC_UNARY_LOG_NOT) {
        OcNarrowList sub_t = { 0 }, sub_f = { 0 };
        oc_sema_extract_null_facts(res, inner->as.unary.operand, &sub_t, &sub_f);
        narrow_list_append(out_true, &sub_f);
        narrow_list_append(out_false, &sub_t);
        oc_narrow_list_free(&sub_t);
        oc_narrow_list_free(&sub_f);
        return;
    }

    if (inner->kind == OC_EXPR_BINARY &&
        (inner->as.binary.op == OC_BIN_LOG_AND || inner->as.binary.op == OC_BIN_LOG_OR)) {
        bool is_and = (inner->as.binary.op == OC_BIN_LOG_AND);
        OcNarrowList lt = { 0 }, lf = { 0 }, rt = { 0 }, rf = { 0 };
        oc_sema_extract_null_facts(res, inner->as.binary.lhs, &lt, &lf);
        oc_sema_extract_null_facts(res, inner->as.binary.rhs, &rt, &rf);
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
        return;
    }

    if (inner->kind == OC_EXPR_BINARY &&
        (inner->as.binary.op == OC_BIN_EQ || inner->as.binary.op == OC_BIN_NEQ)) {
        const OcExpr *lhs = oc_sema_unwrap_group(inner->as.binary.lhs);
        const OcExpr *rhs = oc_sema_unwrap_group(inner->as.binary.rhs);
        const OcExpr *var_expr = NULL;
        if (lhs != NULL && rhs != NULL) {
            if (lhs->kind == OC_EXPR_IDENT && rhs->kind == OC_EXPR_NULL_LIT) var_expr = lhs;
            else if (rhs->kind == OC_EXPR_IDENT && lhs->kind == OC_EXPR_NULL_LIT) var_expr = rhs;
        }
        if (var_expr != NULL) {
            const OcSymbol *sym = oc_sema_expr_symbol(res, var_expr);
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
    }
}

OcExprInfo oc_sema_check_cond_with_narrowing(OcSemaCtx *ctx, const OcExpr *cond,
                                             OcNarrowList *out_true, OcNarrowList *out_false) {
    OcTypeTable *tt = &ctx->env->res->types;
    const OcExpr *inner = oc_sema_unwrap_group(cond);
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
        oc_sema_expr_res_mut(ctx->env->res, inner)->type = tt->ty_bool;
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

        OcNarrowState saved;
        oc_narrow_state_init(&saved);
        oc_narrow_state_copy(&saved, &ctx->fn.narrow);
        oc_sema_apply_narrowing(ctx, is_and ? &lt : &lf);

        OcExprInfo ri = oc_sema_check_cond_with_narrowing(ctx, inner->as.binary.rhs, &rt, &rf);
        if (!oc_type_is_error(ri.type) && ri.type->kind != OC_TY_BOOL) {
            oc_sema_report_type_mismatch(ctx, inner->as.binary.rhs->span, "logical operator",
                                         tt->ty_bool, ri.type);
        }

        oc_narrow_state_copy(&ctx->fn.narrow, &saved);
        oc_narrow_state_free(&saved);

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
        oc_sema_expr_res_mut(ctx->env->res, inner)->type = tt->ty_bool;
        return res;
    }

    /* Null comparisons: `p == null`, `p != null`, `null == p`, `null != p` */
    if (inner->kind == OC_EXPR_BINARY &&
        (inner->as.binary.op == OC_BIN_EQ || inner->as.binary.op == OC_BIN_NEQ)) {
        OcExprInfo res = oc_sema_check_expr_rvalue(ctx, cond, tt->ty_bool);
        const OcExpr *lhs = oc_sema_unwrap_group(inner->as.binary.lhs);
        const OcExpr *rhs = oc_sema_unwrap_group(inner->as.binary.rhs);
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
