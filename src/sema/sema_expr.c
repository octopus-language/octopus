#include "sema/sema_internal.h"
#include "sema/comptime.h"

#include <inttypes.h>
#include <limits.h>
#include <string.h>

OcExprInfo oc_sema_make_expr_info(OcType *type) {
    OcExprInfo info;
    memset(&info, 0, sizeof(info));
    info.type = type;
    return info;
}

void oc_sema_record_expr_result(OcSemaCtx *ctx, const OcExpr *expr, const OcExprInfo *info) {
    if (expr == NULL) return;
    OcExprRes *r = oc_sema_expr_res_mut(ctx->env->res, expr);
    r->type = info->type;
    if (info->sym != NULL) {
        r->sym = info->sym;
    }
    if (info->is_const && info->const_val.kind != OC_CONST_NONE) {
        r->is_folded = true;
        r->const_val = info->const_val;
    }
}


/* --- Core Expression Checking --- */

/* A top-level constant that is not a folded scalar lives in read-only static data: it is an
 * immutable place, so `&TABLE` and slices of it are valid everywhere (they don't dangle) */
static void mark_data_const_place(OcSymbol *sym, OcExprInfo *info) {
    if (sym->const_val.kind != OC_CONST_NONE || sym->item_decl == NULL ||
        sym->item_decl->kind != OC_ITEM_CONST || sym->type == NULL || oc_type_is_error(sym->type)) {
        return;
    }
    info->is_lvalue = true;
    info->is_mut_lvalue = false;
    info->lvalue_root = sym;
}

static OcExprInfo check_field_expr(OcSemaCtx *ctx, const OcExpr *expr) {
    OcTypeTable *tt = &ctx->env->res->types;
    OcExprInfo tinfo = oc_sema_check_expr_impl(ctx, expr->as.field.target, NULL, true);
    OcIdent field = expr->as.field.field;
    if (oc_type_is_error(tinfo.type)) {
        return oc_sema_make_expr_info(tt->ty_error);
    }

    /* Imported module member access: `mod.Symbol` (const, type, enum, error set, fn) */
    if (tinfo.sym != NULL && tinfo.sym->kind == OC_SYM_IMPORT && tinfo.sym->module_scope != NULL) {
        OcSymbol *msym = oc_scope_lookup_local(tinfo.sym->module_scope, field.name);
        if (msym == NULL) {
            OcStr sug = oc_scope_find_closest(tinfo.sym->module_scope, field.name, false);
            if (sug.len == 0) sug = oc_scope_find_closest(tinfo.sym->module_scope, field.name, true);
            if (sug.len > 0) {
                oc_sema_error(ctx, field.span,
                              "module '" OC_STR_FMT "' has no member '" OC_STR_FMT "'; did you mean '" OC_STR_FMT "'?",
                              OC_STR_ARG(tinfo.sym->name), OC_STR_ARG(field.name), OC_STR_ARG(sug));
            } else {
                oc_sema_error(ctx, field.span,
                              "module '" OC_STR_FMT "' has no member '" OC_STR_FMT "'",
                              OC_STR_ARG(tinfo.sym->name), OC_STR_ARG(field.name));
            }
            return oc_sema_make_expr_info(tt->ty_error);
        }
        if (!msym->is_pub) {
            oc_sema_error(ctx, field.span,
                          "symbol '" OC_STR_FMT "' in module '" OC_STR_FMT "' is private; mark it 'pub' to export",
                          OC_STR_ARG(field.name), OC_STR_ARG(tinfo.sym->name));
        }
        OcExprInfo res = oc_sema_make_expr_info(msym->is_generic ? tt->ty_void
                                        : (msym->type != NULL ? msym->type : tt->ty_error));
        res.sym = msym;
        if (msym->kind == OC_SYM_CONST && msym->const_val.kind != OC_CONST_NONE) {
            res.is_const = true;
            res.const_val = msym->const_val;
        }
        if (msym->kind == OC_SYM_CONST) mark_data_const_place(msym, &res);
        if (msym->kind == OC_SYM_VAR) {
            res.is_lvalue = true;
            res.is_mut_lvalue = true;
            res.lvalue_root = msym;
        }
        return res;
    }

    /* Type-level member access: Enum.Variant or ErrorSet.Variant */
    if (tinfo.sym != NULL && tinfo.sym->kind == OC_SYM_TYPE) {
        if (tinfo.sym->is_generic) {
            oc_sema_error(ctx, expr->as.field.target->span,
                          "generic type '" OC_STR_FMT "' requires explicit type arguments before '." OC_STR_FMT "'",
                          OC_STR_ARG(tinfo.sym->name), OC_STR_ARG(field.name));
            return oc_sema_make_expr_info(tt->ty_error);
        }
        if (tinfo.type->kind == OC_TY_ENUM) {
            const OcEnumInfo *ei = tinfo.type->as.enum_info;
            const OcEnumVariantInfo *v = oc_enum_find_variant(ei, field.name);
            if (v == NULL) {
                oc_sema_report_unknown_enum_variant(ctx, field.span, ei, field.name);
                return oc_sema_make_expr_info(tt->ty_error);
            }
            if (v->payload_count > 0) {
                oc_sema_error(ctx, expr->span,
                              "enum variant '" OC_STR_FMT "." OC_STR_FMT "' requires %zu payload argument%s",
                              OC_STR_ARG(ei->name), OC_STR_ARG(v->name),
                              v->payload_count, v->payload_count == 1u ? "" : "s");
                return oc_sema_make_expr_info(tt->ty_error);
            }
            return oc_sema_make_expr_info(tinfo.type);
        }

        if (tinfo.type->kind == OC_TY_ERROR_SET) {
            const OcErrorSetInfo *ei = tinfo.type->as.error_set_info;
            if (!oc_error_set_has_variant(ei, field.name)) {
                oc_sema_report_unknown_error_variant(ctx, field.span, ei, field.name);
                return oc_sema_make_expr_info(tt->ty_error);
            }
            return oc_sema_make_expr_info(tinfo.type);
        }

        oc_sema_error(ctx, field.span, "type '%s' has no member '" OC_STR_FMT "'",
                      oc_type_to_cstr(&ctx->env->res->arena, tinfo.type), OC_STR_ARG(field.name));
        return oc_sema_make_expr_info(tt->ty_error);
    }

    /* Optional value guard: give helpful unwrap hint */
    if (tinfo.type->kind == OC_TY_OPTIONAL) {
        oc_sema_error(ctx, expr->span,
                      "cannot access field '" OC_STR_FMT "' on optional type '%s'; "
                      "unwrap with 'if let', 'orelse', or a null check first",
                      OC_STR_ARG(field.name), oc_type_to_cstr(&ctx->env->res->arena, tinfo.type));
        return oc_sema_make_expr_info(tt->ty_error);
    }

    /* Built-in properties on slices, str, and fixed arrays */
    if (tinfo.type->kind == OC_TY_SLICE) {
        if (oc_str_eq_cstr(field.name, "len")) {
            return oc_sema_make_expr_info(tt->ty_usize);
        }
        if (oc_str_eq_cstr(field.name, "ptr")) {
            return oc_sema_make_expr_info(
                oc_type_many_ptr(tt, tinfo.type->as.ptr.elem, tinfo.type->as.ptr.is_mut));
        }
        oc_sema_error(ctx, field.span, "slice type '%s' has no field '" OC_STR_FMT "' (available: 'len', 'ptr')",
                      oc_type_to_cstr(&ctx->env->res->arena, tinfo.type), OC_STR_ARG(field.name));
        return oc_sema_make_expr_info(tt->ty_error);
    }

    if (tinfo.type->kind == OC_TY_STR) {
        if (oc_str_eq_cstr(field.name, "len")) {
            return oc_sema_make_expr_info(tt->ty_usize);
        }
        if (oc_str_eq_cstr(field.name, "ptr")) {
            return oc_sema_make_expr_info(oc_type_many_ptr(tt, tt->ty_u8, false));
        }
        oc_sema_error(ctx, field.span, "'str' has no field '" OC_STR_FMT "' (available: 'len', 'ptr')",
                      OC_STR_ARG(field.name));
        return oc_sema_make_expr_info(tt->ty_error);
    }

    if (tinfo.type->kind == OC_TY_ARRAY) {
        if (oc_str_eq_cstr(field.name, "len")) {
            OcExprInfo res = oc_sema_make_expr_info(tt->ty_usize);
            res.is_const = true;
            res.const_val = (OcConstVal){
                .kind = OC_CONST_INT,
                .u64_val = tinfo.type->as.array.len,
                .i64_val = (int64_t)tinfo.type->as.array.len,
                .is_negative = false
            };
            return res;
        }
        oc_sema_error(ctx, field.span, "array type '%s' has no field '" OC_STR_FMT "' (available: 'len')",
                      oc_type_to_cstr(&ctx->env->res->arena, tinfo.type), OC_STR_ARG(field.name));
        return oc_sema_make_expr_info(tt->ty_error);
    }

    /* Auto-deref single-item non-null pointer *T / *mut T */
    OcType *base_ty = tinfo.type;
    bool is_lvalue = tinfo.is_lvalue;
    bool is_mut_lvalue = tinfo.is_mut_lvalue;
    bool through_deref = tinfo.lvalue_through_deref;
    if (base_ty->kind == OC_TY_PTR) {
        is_lvalue = true;
        is_mut_lvalue = base_ty->as.ptr.is_mut;
        through_deref = true;
        base_ty = base_ty->as.ptr.elem;
    }

    if (base_ty->kind != OC_TY_STRUCT) {
        oc_sema_error(ctx, field.span, "cannot access field '" OC_STR_FMT "' on type '%s'",
                      OC_STR_ARG(field.name), oc_type_to_cstr(&ctx->env->res->arena, tinfo.type));
        return oc_sema_make_expr_info(tt->ty_error);
    }

    const OcStructInfo *si = base_ty->as.struct_info;
    const OcStructFieldInfo *finfo = oc_struct_find_field(si, field.name);
    if (finfo == NULL) {
        oc_sema_report_unknown_struct_field(ctx, field.span, si, field.name);
        return oc_sema_make_expr_info(tt->ty_error);
    }
    if (!oc_sema_struct_member_visible(ctx, si, finfo->is_pub)) {
        oc_sema_error(ctx, field.span,
                      "field '" OC_STR_FMT "' of struct '" OC_STR_FMT "' is private to its module",
                      OC_STR_ARG(field.name), OC_STR_ARG(si->name));
        oc_sema_note(ctx, finfo->span, "declared here without 'pub'");
    }

    if (si->is_union && ctx->fn.union_write_target != expr) {
        /* Which field a union holds is not tracked: reading one reinterprets its bytes */
        oc_sema_record_unsafe_op(ctx, OC_UNSAFE_OP_UNION_READ, expr->span, "reading a union field");
    }

    OcExprRes *fr = oc_sema_expr_res_mut(ctx->env->res, expr);
    fr->is_struct_field = true;
    fr->field_through_deref = through_deref;

    OcExprInfo res = oc_sema_make_expr_info(finfo->type);
    res.is_lvalue = is_lvalue;
    res.is_mut_lvalue = is_mut_lvalue;
    res.lvalue_root = tinfo.lvalue_root;
    res.lvalue_through_deref = through_deref;
    if (!through_deref && !tinfo.has_lvalue_field) {
        res.has_lvalue_field = true;
        res.lvalue_field = field.name;
    } else {
        res.has_lvalue_field = tinfo.has_lvalue_field;
        res.lvalue_field = tinfo.lvalue_field;
    }
    return res;
}

/* Folds `li op ri` for a concrete integer type with the same semantics as run time
 * (oc_int_eval). An operation on constants that is certain to panic is a compile error. */
static void fold_concrete_int_binary(OcSemaCtx *ctx, const OcExpr *expr, OcType *t, OcBinaryOp op,
                                     const OcExprInfo *li, const OcExprInfo *ri, OcExprInfo *res) {
    if (!li->is_const || !ri->is_const ||
        li->const_val.kind != OC_CONST_INT || ri->const_val.kind != OC_CONST_INT) {
        return;
    }
    OcIntOp iop = OC_INTOP_ADD;
    switch (op) {
        case OC_BIN_ADD:      iop = OC_INTOP_ADD; break;
        case OC_BIN_SUB:      iop = OC_INTOP_SUB; break;
        case OC_BIN_MUL:      iop = OC_INTOP_MUL; break;
        case OC_BIN_WRAP_ADD: iop = OC_INTOP_WRAP_ADD; break;
        case OC_BIN_WRAP_SUB: iop = OC_INTOP_WRAP_SUB; break;
        case OC_BIN_WRAP_MUL: iop = OC_INTOP_WRAP_MUL; break;
        case OC_BIN_DIV:      iop = OC_INTOP_DIV; break;
        case OC_BIN_MOD:      iop = OC_INTOP_MOD; break;
        case OC_BIN_BIT_AND:  iop = OC_INTOP_AND; break;
        case OC_BIN_BIT_OR:   iop = OC_INTOP_OR; break;
        case OC_BIN_BIT_XOR:  iop = OC_INTOP_XOR; break;
        case OC_BIN_SHL:      iop = OC_INTOP_SHL; break;
        case OC_BIN_SHR:      iop = OC_INTOP_SHR; break;
        default: return;
    }
    const OcConstVal *a = &li->const_val;
    const OcConstVal *b = &ri->const_val;
    uint64_t abits = a->is_negative ? (uint64_t)a->i64_val : a->u64_val;
    uint64_t bbits = b->is_negative ? (uint64_t)b->i64_val : b->u64_val;
    uint64_t r = 0;
    switch (oc_int_eval(t, iop, abits, bbits, &r)) {
        case OC_INTEVAL_OK:
            break;
        case OC_INTEVAL_OVERFLOW:
            oc_sema_error(ctx, expr->span, "integer overflow in constant expression of type '%s'",
                          oc_type_to_cstr(&ctx->env->res->arena, t));
            return;
        case OC_INTEVAL_DIV_ZERO:
            oc_sema_error(ctx, expr->as.binary.rhs->span, "division by zero");
            return;
        case OC_INTEVAL_SHIFT_RANGE:
            return; /* reported by the shift check */
    }
    bool neg = oc_type_is_signed_int(t) && (int64_t)r < 0;
    res->is_const = true;
    res->const_val = (OcConstVal){
        .kind = OC_CONST_INT,
        .u64_val = neg ? (0u - r) : r,
        .i64_val = (int64_t)r,
        .is_negative = neg
    };
}

/* `a == b` / `a < b` on a struct or enum type with an `Eq` / `Ord` impl: a call of `eq` / `cmp`
 * with both operands borrowed */
static bool try_check_op_call(OcSemaCtx *ctx, const OcExpr *expr, const OcExprInfo *li,
                              const OcExprInfo *ri, OcType *ty, bool is_cmp) {
    OC_UNUSED(li);
    OC_UNUSED(ri);
    if (ty->kind != OC_TY_STRUCT && ty->kind != OC_TY_ENUM) return false;
    OcInterfaceInfo *iface = is_cmp ? ctx->env->res->iface_ord : ctx->env->res->iface_eq;
    OcImplInfo *impl = oc_sema_find_impl(ctx, ty, iface);
    if (impl == NULL || impl->bad || !impl->members_ready || impl->method_count == 0) return false;
    const OcMethodInfo *m = &impl->methods[0];
    oc_sema_use_impl_method(ctx, impl, m, expr->span);
    OcOpCall *oc = OC_ARENA_NEW(&ctx->env->res->arena, OcOpCall);
    OC_ASSERT(oc != NULL);
    memset(oc, 0, sizeof(*oc));
    oc_sema_fill_method_call(ctx, &oc->call, impl, m);
    oc->is_cmp = is_cmp;
    oc->ordering = ctx->env->res->ty_ordering;
    oc_sema_expr_res_mut(ctx->env->res, expr)->op_call = oc;
    return true;
}

static OcExprInfo check_cmp_operand(OcSemaCtx *ctx, const OcExpr *e, OcType *hint) {
    OcExprInfo info = oc_sema_check_expr_impl(ctx, e, hint, true);
    if (info.sym != NULL && info.sym->is_generic) {
        oc_sema_error(ctx, e->span, "generic %s '" OC_STR_FMT "' requires explicit type arguments",
                      info.sym->kind == OC_SYM_FN ? "function" : "type", OC_STR_ARG(info.sym->name));
        info.type = ctx->env->res->types.ty_error;
    }
    return info;
}

static void consume_cmp_operands(OcSemaCtx *ctx, const OcExpr *expr, OcExprInfo *li, OcExprInfo *ri) {
    OC_UNUSED(ctx);
    OC_UNUSED(expr);
    OC_UNUSED(li);
    OC_UNUSED(ri);
}

static OcExprInfo check_binary_expr(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected) {
    OcTypeTable *tt = &ctx->env->res->types;
    OcBinaryOp op = expr->as.binary.op;

    /* Logical AND / OR with short-circuit flow-sensitive narrowing */
    if (op == OC_BIN_LOG_AND || op == OC_BIN_LOG_OR) {
        OcNarrowList lhs_t = { 0 }, lhs_f = { 0 };
        OcExprInfo li = oc_sema_check_cond_with_narrowing(ctx, expr->as.binary.lhs, &lhs_t, &lhs_f);
        if (!oc_type_is_error(li.type) && li.type->kind != OC_TY_BOOL) {
            oc_sema_report_type_mismatch(ctx, expr->as.binary.lhs->span, "logical operator",
                                         tt->ty_bool, li.type);
        }

        OcNarrowState saved;
        oc_narrow_state_init(&saved);
        oc_narrow_state_copy(&saved, &ctx->fn.narrow);
        oc_sema_apply_narrowing(ctx, op == OC_BIN_LOG_AND ? &lhs_t : &lhs_f);

        OcExprInfo ri = oc_sema_check_expr_rvalue(ctx, expr->as.binary.rhs, tt->ty_bool);
        if (!oc_type_is_error(ri.type) && ri.type->kind != OC_TY_BOOL) {
            oc_sema_report_type_mismatch(ctx, expr->as.binary.rhs->span, "logical operator",
                                         tt->ty_bool, ri.type);
        }

        oc_narrow_state_copy(&ctx->fn.narrow, &saved);
        oc_narrow_state_free(&saved);
        oc_narrow_list_free(&lhs_t);
        oc_narrow_list_free(&lhs_f);

        OcExprInfo res = oc_sema_make_expr_info(tt->ty_bool);
        if (li.is_const && ri.is_const &&
            li.const_val.kind == OC_CONST_BOOL && ri.const_val.kind == OC_CONST_BOOL) {
            res.is_const = true;
            res.const_val.kind = OC_CONST_BOOL;
            res.const_val.bool_val = (op == OC_BIN_LOG_AND)
                ? (li.const_val.bool_val && ri.const_val.bool_val)
                : (li.const_val.bool_val || ri.const_val.bool_val);
        }
        return res;
    }

    /* Check LHS & RHS; propagate concrete type to untyped literal peer */
    OcType *hint = (op == OC_BIN_EQ || op == OC_BIN_NEQ || op == OC_BIN_LT ||
                    op == OC_BIN_LE || op == OC_BIN_GT || op == OC_BIN_GE)
        ? NULL
        : oc_sema_unwrap_expected_for_literal(expected);

    /* Comparing an optional against `null` only inspects its tag; do not move an owning `?T` */
    const OcExpr *lhs_u = oc_sema_unwrap_group(expr->as.binary.lhs);
    const OcExpr *rhs_u = oc_sema_unwrap_group(expr->as.binary.rhs);
    bool is_null_cmp = (op == OC_BIN_EQ || op == OC_BIN_NEQ) && lhs_u != NULL && rhs_u != NULL &&
                       ((lhs_u->kind == OC_EXPR_NULL_LIT) != (rhs_u->kind == OC_EXPR_NULL_LIT));
    bool is_cmp_op = !is_null_cmp && op >= OC_BIN_EQ && op <= OC_BIN_GE;

    OcExprInfo li;
    if (is_null_cmp && lhs_u->kind != OC_EXPR_NULL_LIT) {
        li = oc_sema_check_expr_place(ctx, expr->as.binary.lhs);
        if (!li.is_lvalue && !oc_type_is_error(li.type) && oc_type_is_owning(li.type)) {
            oc_sema_error(ctx, expr->as.binary.lhs->span,
                          "comparing temporary owning optional of type '%s' against 'null' would leak it; bind it or use 'if let'",
                          oc_type_to_cstr(&ctx->env->res->arena, li.type));
        }
    } else if (is_cmp_op) {
        li = check_cmp_operand(ctx, expr->as.binary.lhs, hint);
    } else {
        li = oc_sema_check_expr_rvalue(ctx, expr->as.binary.lhs, hint);
    }
    OcType *rhs_hint = hint;
    if (rhs_hint == NULL && !oc_type_is_error(li.type)) {
        if (oc_type_is_concrete_int(li.type) || li.type->kind == OC_TY_F32 || li.type->kind == OC_TY_F64) {
            rhs_hint = li.type;
        } else if ((op == OC_BIN_EQ || op == OC_BIN_NEQ) && li.type->kind == OC_TY_OPTIONAL) {
            rhs_hint = li.type;
        }
    }
    OcExprInfo ri;
    if (is_null_cmp && rhs_u->kind != OC_EXPR_NULL_LIT) {
        ri = oc_sema_check_expr_place(ctx, expr->as.binary.rhs);
        if (!ri.is_lvalue && !oc_type_is_error(ri.type) && oc_type_is_owning(ri.type)) {
            oc_sema_error(ctx, expr->as.binary.rhs->span,
                          "comparing temporary owning optional of type '%s' against 'null' would leak it; bind it or use 'if let'",
                          oc_type_to_cstr(&ctx->env->res->arena, ri.type));
        }
    } else if (is_cmp_op) {
        ri = check_cmp_operand(ctx, expr->as.binary.rhs, rhs_hint);
        consume_cmp_operands(ctx, expr, &li, &ri);
    } else {
        ri = oc_sema_check_expr_rvalue(ctx, expr->as.binary.rhs, rhs_hint);
    }

    if (oc_type_is_error(li.type) || oc_type_is_error(ri.type)) {
        bool is_cmp = (op >= OC_BIN_EQ && op <= OC_BIN_GE);
        return oc_sema_make_expr_info(is_cmp ? tt->ty_bool : tt->ty_error);
    }

    /* Pointer arithmetic: [*]T + int / [*]T - int (requires unsafe) */
    if ((op == OC_BIN_ADD || op == OC_BIN_SUB) && li.type->kind == OC_TY_MANY_PTR) {
        oc_sema_record_unsafe_op(ctx, OC_UNSAFE_OP_PTR_ARITH, expr->span, "pointer arithmetic");
        if (!oc_type_is_int(ri.type)) {
            oc_sema_error(ctx, expr->as.binary.rhs->span,
                          "pointer arithmetic offset must be an integer, found '%s'",
                          oc_type_to_cstr(&ctx->env->res->arena, ri.type));
            return oc_sema_make_expr_info(tt->ty_error);
        }
        return oc_sema_make_expr_info(li.type);
    }

    /* Disallow pointer arithmetic on single-item pointer *T */
    if ((op == OC_BIN_ADD || op == OC_BIN_SUB) && li.type->kind == OC_TY_PTR) {
        oc_sema_error(ctx, expr->span,
                      "pointer arithmetic is not allowed on single-item pointer '%s'; use '[*]%s' inside 'unsafe'",
                      oc_type_to_cstr(&ctx->env->res->arena, li.type),
                      oc_type_to_cstr(&ctx->env->res->arena, li.type->as.ptr.elem));
        return oc_sema_make_expr_info(tt->ty_error);
    }

    /* Unify untyped numeric literals with concrete numeric peers */
    OcType *lt = li.type;
    OcType *rt = ri.type;
    bool retype_ok = true;
    if (lt->kind == OC_TY_UNTYPED_INT && oc_type_is_concrete_int(rt)) {
        if (li.is_const) retype_ok = oc_sema_check_int_const_range(ctx, expr->as.binary.lhs->span, &li.const_val, rt);
        lt = rt;
    } else if (rt->kind == OC_TY_UNTYPED_INT && oc_type_is_concrete_int(lt)) {
        if (ri.is_const) retype_ok = oc_sema_check_int_const_range(ctx, expr->as.binary.rhs->span, &ri.const_val, lt);
        rt = lt;
    } else if (lt->kind == OC_TY_UNTYPED_FLOAT && (rt->kind == OC_TY_F32 || rt->kind == OC_TY_F64)) {
        lt = rt;
    } else if (rt->kind == OC_TY_UNTYPED_FLOAT && (lt->kind == OC_TY_F32 || lt->kind == OC_TY_F64)) {
        rt = lt;
    }

    /* Re-type an untyped constant side against its concrete peer so that lowering
     * evaluates the operation at the unified width (e.g. `3 > x` with `x: i64` must
     * compare as i64, not truncate `x` to the literal's default `i32`). Untyped
     * operands are pure constant expressions, so checking them again is side-effect free. */
    if (retype_ok && lt != li.type && li.is_const) {
        li = oc_sema_check_expr_rvalue(ctx, expr->as.binary.lhs, lt);
        li.type = lt;
        oc_sema_record_expr_result(ctx, expr->as.binary.lhs, &li);
    }
    if (retype_ok && rt != ri.type && ri.is_const) {
        ri = oc_sema_check_expr_rvalue(ctx, expr->as.binary.rhs, rt);
        ri.type = rt;
        oc_sema_record_expr_result(ctx, expr->as.binary.rhs, &ri);
    }

    /* Equality / Inequality */
    if (op == OC_BIN_EQ || op == OC_BIN_NEQ) {
        bool ok = false;
        if (is_null_cmp && (lt->kind == OC_TY_OPTIONAL || rt->kind == OC_TY_OPTIONAL)) {
            ok = true;
        } else if (oc_type_eq(lt, rt)) {
            ok = oc_type_is_numeric(lt) || lt->kind == OC_TY_BOOL || lt->kind == OC_TY_STR ||
                 oc_type_is_pointer_like(lt) || (lt->kind == OC_TY_OPTIONAL && !oc_type_is_owning(lt)) ||
                 lt->kind == OC_TY_ERROR_SET || lt->kind == OC_TY_ANY_ERROR ||
                 (lt->kind == OC_TY_ENUM && !lt->as.enum_info->has_payloads) ||
                 lt->kind == OC_TY_FN;
        } else if ((lt->kind == OC_TY_OPTIONAL && rt->kind == OC_TY_NULL) ||
                   (rt->kind == OC_TY_OPTIONAL && lt->kind == OC_TY_NULL)) {
            ok = true;
        } else if (lt->kind == OC_TY_OPTIONAL && oc_sema_is_assignable(lt->as.optional.inner, rt)) {
            ok = true;
        } else if (rt->kind == OC_TY_OPTIONAL && oc_sema_is_assignable(rt->as.optional.inner, lt)) {
            ok = true;
        } else if (lt->kind == OC_TY_PTR && rt->kind == OC_TY_PTR &&
                   oc_type_eq(lt->as.ptr.elem, rt->as.ptr.elem)) {
            ok = true;
        }

        if (!ok && oc_type_eq(lt, rt) && try_check_op_call(ctx, expr, &li, &ri, lt, false)) {
            return oc_sema_make_expr_info(tt->ty_bool);
        }
        if (!ok && oc_type_eq(lt, rt)) {
            oc_sema_report_operator_not_defined(ctx, expr->span, op == OC_BIN_EQ ? "==" : "!=", lt);
        } else if (!ok) {
            oc_sema_report_type_mismatch(ctx, expr->span, "comparison", lt, rt);
        }
        OcExprInfo res = oc_sema_make_expr_info(tt->ty_bool);
        if (ok && li.is_const && ri.is_const &&
            li.const_val.kind == OC_CONST_INT && ri.const_val.kind == OC_CONST_INT) {
            bool eq = (li.const_val.is_negative == ri.const_val.is_negative) &&
                      (li.const_val.u64_val == ri.const_val.u64_val);
            res.is_const = true;
            res.const_val.kind = OC_CONST_BOOL;
            res.const_val.bool_val = (op == OC_BIN_EQ) ? eq : !eq;
        } else if (ok && li.is_const && ri.is_const &&
                   li.const_val.kind == OC_CONST_STR && ri.const_val.kind == OC_CONST_STR) {
            bool eq = oc_str_eq(li.const_val.str_val, ri.const_val.str_val);
            res.is_const = true;
            res.const_val.kind = OC_CONST_BOOL;
            res.const_val.bool_val = (op == OC_BIN_EQ) ? eq : !eq;
        }
        return res;
    }

    /* Ordering comparisons */
    if (op == OC_BIN_LT || op == OC_BIN_LE || op == OC_BIN_GT || op == OC_BIN_GE) {
        if (!oc_type_eq(lt, rt)) {
            oc_sema_report_type_mismatch(ctx, expr->span, "comparison", lt, rt);
        } else if (!oc_type_is_numeric(lt) && lt->kind != OC_TY_STR &&
                   !try_check_op_call(ctx, expr, &li, &ri, lt, true)) {
            static const char *const ord_ops[] = { "<", "<=", ">", ">=" };
            oc_sema_report_operator_not_defined(ctx, expr->span, ord_ops[op - OC_BIN_LT], lt);
        }
        return oc_sema_make_expr_info(tt->ty_bool);
    }

    /* Shifts */
    if (op == OC_BIN_SHL || op == OC_BIN_SHR) {
        if (!oc_type_is_int(lt)) {
            oc_sema_error(ctx, expr->as.binary.lhs->span,
                          "shift operator requires integer left operand, found '%s'",
                          oc_type_to_cstr(&ctx->env->res->arena, lt));
            return oc_sema_make_expr_info(tt->ty_error);
        }
        if (!oc_type_is_int(rt)) {
            oc_sema_error(ctx, expr->as.binary.rhs->span,
                          "shift amount must be an integer, found '%s'",
                          oc_type_to_cstr(&ctx->env->res->arena, rt));
            return oc_sema_make_expr_info(tt->ty_error);
        }
        if (ri.is_const && ri.const_val.kind == OC_CONST_INT && ri.const_val.is_negative) {
            oc_sema_error(ctx, expr->as.binary.rhs->span, "shift amount cannot be negative");
            return oc_sema_make_expr_info(lt);
        }
        if (oc_type_is_concrete_int(lt) && ri.is_const && ri.const_val.kind == OC_CONST_INT) {
            uint64_t ignored = 0;
            if (oc_int_eval(lt, OC_INTOP_SHL, 0u, ri.const_val.u64_val, &ignored) == OC_INTEVAL_SHIFT_RANGE) {
                oc_sema_error(ctx, expr->as.binary.rhs->span,
                              "shift amount %" PRIu64 " is out of range for '%s'",
                              ri.const_val.u64_val, oc_type_to_cstr(&ctx->env->res->arena, lt));
                return oc_sema_make_expr_info(lt);
            }
        }
        OcExprInfo res = oc_sema_make_expr_info(lt);
        if (oc_type_is_concrete_int(lt)) {
            fold_concrete_int_binary(ctx, expr, lt, op, &li, &ri, &res);
            return res;
        }
        if (li.is_const && ri.is_const &&
            li.const_val.kind == OC_CONST_INT && ri.const_val.kind == OC_CONST_INT &&
            !li.const_val.is_negative && !ri.const_val.is_negative && ri.const_val.u64_val < 64u) {
            uint64_t v = (op == OC_BIN_SHL)
                ? (li.const_val.u64_val << ri.const_val.u64_val)
                : (li.const_val.u64_val >> ri.const_val.u64_val);
            res.is_const = true;
            res.const_val = (OcConstVal){
                .kind = OC_CONST_INT, .u64_val = v, .i64_val = (int64_t)v, .is_negative = false
            };
        }
        return res;
    }

    /* Bitwise AND / XOR / OR and integer-only ops */
    bool int_only = (op == OC_BIN_MOD || op == OC_BIN_WRAP_ADD || op == OC_BIN_WRAP_SUB ||
                     op == OC_BIN_WRAP_MUL || op == OC_BIN_BIT_AND || op == OC_BIN_BIT_XOR ||
                     op == OC_BIN_BIT_OR);

    if (int_only) {
        if (!oc_type_is_int(lt)) {
            oc_sema_error(ctx, expr->as.binary.lhs->span,
                          "operator '%s' requires integer operands, found '%s'",
                          oc_binary_op_str(op), oc_type_to_cstr(&ctx->env->res->arena, lt));
            return oc_sema_make_expr_info(tt->ty_error);
        }
    } else {
        if (!oc_type_is_numeric(lt)) {
            oc_sema_error(ctx, expr->as.binary.lhs->span,
                          "operator '%s' requires numeric operands, found '%s'",
                          oc_binary_op_str(op), oc_type_to_cstr(&ctx->env->res->arena, lt));
            return oc_sema_make_expr_info(tt->ty_error);
        }
    }

    if (!oc_type_eq(lt, rt)) {
        oc_sema_report_type_mismatch(ctx, expr->span, "binary expression", lt, rt);
        return oc_sema_make_expr_info(tt->ty_error);
    }

    /* Static division/modulo by zero check */
    if ((op == OC_BIN_DIV || op == OC_BIN_MOD) &&
        ri.is_const && ri.const_val.kind == OC_CONST_INT && ri.const_val.u64_val == 0u) {
        oc_sema_error(ctx, expr->as.binary.rhs->span, "division by zero");
        return oc_sema_make_expr_info(lt);
    }

    OcExprInfo res = oc_sema_make_expr_info(lt);

    /* Typed operands: the language's exact integer semantics */
    if (oc_type_is_concrete_int(lt)) {
        fold_concrete_int_binary(ctx, expr, lt, op, &li, &ri, &res);
        return res;
    }

    /* Untyped literals: exact non-negative arithmetic (range-checked when the result is
     * coerced to a concrete type) */
    if (li.is_const && ri.is_const &&
        li.const_val.kind == OC_CONST_INT && ri.const_val.kind == OC_CONST_INT &&
        !li.const_val.is_negative && !ri.const_val.is_negative) {
        uint64_t a = li.const_val.u64_val;
        uint64_t b = ri.const_val.u64_val;
        uint64_t out_u = 0;
        bool folded = true;
        bool out_neg = false;
        switch (op) {
            case OC_BIN_ADD:
            case OC_BIN_WRAP_ADD: out_u = a + b; break;
            case OC_BIN_SUB:
            case OC_BIN_WRAP_SUB:
                if (a >= b) {
                    out_u = a - b;
                } else {
                    out_u = b - a;
                    out_neg = true;
                }
                break;
            case OC_BIN_MUL:
            case OC_BIN_WRAP_MUL: out_u = a * b; break;
            case OC_BIN_DIV:      out_u = a / b; break;
            case OC_BIN_MOD:      out_u = a % b; break;
            case OC_BIN_BIT_AND:  out_u = a & b; break;
            case OC_BIN_BIT_XOR:  out_u = a ^ b; break;
            case OC_BIN_BIT_OR:   out_u = a | b; break;
            default: folded = false; break;
        }
        if (folded) {
            res.is_const = true;
            res.const_val = (OcConstVal){
                .kind = OC_CONST_INT,
                .u64_val = out_u,
                .i64_val = out_neg ? -(int64_t)out_u : (int64_t)out_u,
                .is_negative = out_neg
            };
        }
    }

    return res;
}

static OcExprInfo check_cast_expr(OcSemaCtx *ctx, const OcExpr *expr) {
    OcTypeTable *tt = &ctx->env->res->types;
    OcType *dst = oc_sema_resolve_type(ctx, expr->as.cast_expr.target_type);
    OcExprInfo src_info = oc_sema_check_expr_rvalue(ctx, expr->as.cast_expr.expr, NULL);

    /* An untyped integer constant operand must not be silently truncated to the
     * default `i32`: type it as the cast target when it fits there, otherwise as the
     * narrowest of i32 / i64 / u64 that holds it, then convert. */
    if (src_info.type != NULL && src_info.type->kind == OC_TY_UNTYPED_INT && src_info.is_const &&
        src_info.const_val.kind == OC_CONST_INT && !oc_type_is_error(dst)) {
        const OcConstVal *cv = &src_info.const_val;
        OcType *lit_ty = NULL;
        if (oc_type_is_concrete_int(dst) && oc_int_type_fits_u64(dst, cv->u64_val, cv->is_negative)) {
            lit_ty = dst;
        } else if (oc_int_type_fits_u64(tt->ty_i32, cv->u64_val, cv->is_negative)) {
            lit_ty = tt->ty_i32;
        } else if (oc_int_type_fits_u64(tt->ty_i64, cv->u64_val, cv->is_negative)) {
            lit_ty = tt->ty_i64;
        } else {
            lit_ty = tt->ty_u64;
        }
        src_info = oc_sema_check_expr_rvalue(ctx, expr->as.cast_expr.expr, lit_ty);
        oc_sema_check_coerce(ctx, expr->as.cast_expr.expr, &src_info, lit_ty, "cast operand");
    }
    OcType *src = src_info.type;

    if (oc_type_is_error(dst) || oc_type_is_error(src)) {
        return oc_sema_make_expr_info(dst);
    }

    bool valid = false;
    bool requires_unsafe = false;

    if (oc_type_eq(src, dst)) {
        valid = true;
    } else if (oc_type_is_numeric(src) && oc_type_is_numeric(dst)) {
        valid = true;
    } else if (src->kind == OC_TY_BOOL && oc_type_is_int(dst)) {
        valid = true;
    } else if (src->kind == OC_TY_ENUM && !src->as.enum_info->has_payloads && oc_type_is_int(dst)) {
        valid = true;
    } else if (src->kind == OC_TY_ERROR_SET && dst->kind == OC_TY_ANY_ERROR) {
        valid = true;
    } else if (oc_type_is_pointer_like(src) && oc_type_is_pointer_like(dst)) {
        /* Safe pointer casts: *mut T -> *T, [*]mut T -> [*]T, *T -> [*]T, *mut T -> [*]mut T */
        bool same_elem = oc_type_eq(src->as.ptr.elem, dst->as.ptr.elem);
        bool mut_ok = !dst->as.ptr.is_mut || src->as.ptr.is_mut;
        bool kind_ok = (src->kind == dst->kind) ||
                       (src->kind == OC_TY_PTR && dst->kind == OC_TY_MANY_PTR);
        valid = true;
        if (!(same_elem && mut_ok && kind_ok)) {
            requires_unsafe = true;
        }
    } else if ((oc_type_is_pointer_like(src) && (dst->kind == OC_TY_USIZE || dst->kind == OC_TY_ISIZE)) ||
               ((src->kind == OC_TY_USIZE || src->kind == OC_TY_ISIZE) && oc_type_is_pointer_like(dst))) {
        valid = true;
        requires_unsafe = true;
    } else if ((src->kind == OC_TY_SLICE && src->as.ptr.elem->kind == OC_TY_U8 && dst->kind == OC_TY_STR) ||
               (src->kind == OC_TY_STR && dst->kind == OC_TY_SLICE &&
                !dst->as.ptr.is_mut && dst->as.ptr.elem->kind == OC_TY_U8)) {
        valid = true;
        requires_unsafe = (dst->kind == OC_TY_STR);
    } else if (src->kind == OC_TY_OPTIONAL && dst->kind == OC_TY_PTR &&
               src->as.optional.inner->kind == OC_TY_PTR) {
        oc_sema_error(ctx, expr->span,
                      "cannot cast optional pointer '%s' directly to '%s'; "
                      "unwrap with 'if let', 'orelse', or a null check",
                      oc_type_to_cstr(&ctx->env->res->arena, src),
                      oc_type_to_cstr(&ctx->env->res->arena, dst));
        return oc_sema_make_expr_info(dst);
    }

    if (!valid) {
        oc_sema_error(ctx, expr->span, "invalid cast from '%s' to '%s'",
                      oc_type_to_cstr(&ctx->env->res->arena, src),
                      oc_type_to_cstr(&ctx->env->res->arena, dst));
        return oc_sema_make_expr_info(tt->ty_error);
    }

    if (requires_unsafe) {
        oc_sema_record_unsafe_op(ctx, OC_UNSAFE_OP_PTR_CAST, expr->span, "unchecked pointer cast");
    }

    OcExprInfo res = oc_sema_make_expr_info(dst);
    if (src_info.is_const && src_info.const_val.kind == OC_CONST_INT && oc_type_is_concrete_int(dst)) {
        res.is_const = true;
        res.const_val = src_info.const_val;
    }
    return res;
}

OcExprInfo oc_sema_check_expr_impl(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected,
                                  bool check_init) {
    OcTypeTable *tt = &ctx->env->res->types;
    if (expr == NULL) {
        return oc_sema_make_expr_info(tt->ty_error);
    }

    OcExprInfo info = oc_sema_make_expr_info(tt->ty_error);
    OcType *lit_exp = oc_sema_unwrap_expected_for_literal(expected);

    switch (expr->kind) {
        case OC_EXPR_INT_LIT: {
            uint64_t val = 0;
            if (!oc_parse_int_literal(expr->as.lit_text, &val)) {
                oc_sema_error(ctx, expr->span, "integer literal '" OC_STR_FMT "' is out of 64-bit range",
                              OC_STR_ARG(expr->as.lit_text));
                info.type = tt->ty_error;
                break;
            }
            info.is_const = true;
            info.const_val = (OcConstVal){
                .kind = OC_CONST_INT,
                .u64_val = val,
                .i64_val = val <= (uint64_t)INT64_MAX ? (int64_t)val : 0,
                .is_negative = false
            };
            if (lit_exp != NULL && oc_type_is_concrete_int(lit_exp)) {
                oc_sema_check_int_const_range(ctx, expr->span, &info.const_val, lit_exp);
                info.type = lit_exp;
            } else {
                info.type = tt->ty_untyped_int;
            }
            break;
        }

        case OC_EXPR_FLOAT_LIT: {
            if (lit_exp != NULL && (lit_exp->kind == OC_TY_F32 || lit_exp->kind == OC_TY_F64)) {
                info.type = lit_exp;
            } else {
                info.type = tt->ty_untyped_float;
            }
            break;
        }

        case OC_EXPR_CHAR_LIT: {
            uint32_t cp = 0;
            if (!oc_parse_char_literal(expr->as.lit_text, &cp)) {
                oc_sema_error(ctx, expr->span, "invalid character literal " OC_STR_FMT,
                              OC_STR_ARG(expr->as.lit_text));
                info.type = tt->ty_error;
                break;
            }
            info.is_const = true;
            info.const_val = (OcConstVal){
                .kind = OC_CONST_INT,
                .u64_val = cp,
                .i64_val = (int64_t)cp,
                .is_negative = false
            };
            if (lit_exp != NULL && lit_exp->kind == OC_TY_U8) {
                if (cp > 0xFFu) {
                    oc_sema_error(ctx, expr->span,
                                  "non-ASCII character literal " OC_STR_FMT " does not fit in 'u8'",
                                  OC_STR_ARG(expr->as.lit_text));
                }
                info.type = tt->ty_u8;
            } else {
                info.type = tt->ty_u32;
            }
            break;
        }

        case OC_EXPR_STRING_LIT:
            info.type = tt->ty_str;
            info.is_const = true;
            info.const_val = (OcConstVal){
                .kind = OC_CONST_STR,
                .str_val = oc_comptime_decode_str_lit(&ctx->env->res->arena, expr->as.lit_text)
            };
            break;

        case OC_EXPR_BOOL_LIT:
            info.type = tt->ty_bool;
            info.is_const = true;
            info.const_val = (OcConstVal){
                .kind = OC_CONST_BOOL,
                .bool_val = expr->as.bool_val
            };
            break;

        case OC_EXPR_NULL_LIT:
            if (expected != NULL && expected->kind == OC_TY_OPTIONAL) {
                info.type = expected;
            } else if (expected != NULL && expected->kind == OC_TY_ERROR_UNION &&
                       expected->as.error_union.ok_type->kind == OC_TY_OPTIONAL) {
                info.type = expected->as.error_union.ok_type;
            } else {
                info.type = tt->ty_null;
            }
            break;

        case OC_EXPR_SELF: {
            if (ctx->fn.self_sym == NULL) {
                oc_sema_error(ctx, expr->span, "'self' can only be used inside struct methods");
                info.type = tt->ty_error;
                break;
            }
            info.type = ctx->fn.self_sym->type;
            info.sym = ctx->fn.self_sym;
            info.is_lvalue = true;
            info.is_mut_lvalue = ctx->fn.self_sym->is_mut;
            info.lvalue_root = ctx->fn.self_sym;
            info.lvalue_through_deref = (ctx->fn.self_sym->self_kind == OC_SELF_REF ||
                                         ctx->fn.self_sym->self_kind == OC_SELF_MUT_REF);
            break;
        }

        case OC_EXPR_IDENT: {
            OcSymbol *sym = oc_scope_lookup(ctx->scope, expr->as.ident.name);
            if (sym == NULL) {
                OcStr sug = oc_scope_find_closest(ctx->scope, expr->as.ident.name, false);
                if (sug.len > 0) {
                    oc_sema_error(ctx, expr->span,
                                  "use of undeclared identifier '" OC_STR_FMT "'; did you mean '" OC_STR_FMT "'?",
                                  OC_STR_ARG(expr->as.ident.name), OC_STR_ARG(sug));
                } else {
                    oc_sema_error(ctx, expr->span, "use of undeclared identifier '" OC_STR_FMT "'",
                                  OC_STR_ARG(expr->as.ident.name));
                }
                if (oc_str_starts_with(ctx->fn.name, OC_STR_LIT("__oc_fnlit_"))) {
                    oc_sema_note(ctx, expr->span,
                                 "a function literal cannot capture the enclosing function's locals; "
                                 "pass the value as a parameter");
                }
                info.type = tt->ty_error;
                break;
            }

            if (sym->kind == OC_SYM_CONST && !sym->is_resolved) {
                oc_sema_resolve_const_sym(ctx, sym);
            }
            info.sym = sym;
            info.type = sym->is_generic ? tt->ty_void : (sym->type != NULL ? sym->type : tt->ty_error);

            if (sym->kind == OC_SYM_VAR) {
                info.is_lvalue = true;
                info.is_mut_lvalue = sym->is_mut;
                info.lvalue_root = sym;

                if (sym->local_id != UINT32_MAX && sym->local_id < ctx->fn.narrow.count &&
                    ctx->fn.narrow.narrowed[sym->local_id] != NULL) {
                    info.type = ctx->fn.narrow.narrowed[sym->local_id];
                }
            } else if (sym->kind == OC_SYM_CONST) {
                info.is_const = (sym->const_val.kind != OC_CONST_NONE);
                info.const_val = sym->const_val;
                mark_data_const_place(sym, &info);
            }
            break;
        }

        case OC_EXPR_GROUP:
            info = oc_sema_check_expr_impl(ctx, expr->as.group.inner, expected, check_init);
            break;

        case OC_EXPR_UNARY: {
            OcUnaryOp op = expr->as.unary.op;
            const OcExpr *operand = expr->as.unary.operand;

            /* Special case: unary minus on integer literal preserves exact negative bounds (e.g. -128: i8) */
            if (op == OC_UNARY_NEG && operand != NULL && operand->kind == OC_EXPR_INT_LIT) {
                uint64_t mag = 0;
                if (!oc_parse_int_literal(operand->as.lit_text, &mag)) {
                    oc_sema_error(ctx, expr->span, "integer literal out of 64-bit range");
                    info.type = tt->ty_error;
                    break;
                }
                info.is_const = true;
                info.const_val = (OcConstVal){
                    .kind = OC_CONST_INT,
                    .u64_val = mag,
                    .i64_val = (mag == (uint64_t)INT64_MAX + 1u) ? INT64_MIN : -(int64_t)mag,
                    .is_negative = (mag != 0u)
                };
                if (lit_exp != NULL && oc_type_is_concrete_int(lit_exp)) {
                    oc_sema_check_int_const_range(ctx, expr->span, &info.const_val, lit_exp);
                    info.type = lit_exp;
                } else {
                    info.type = tt->ty_untyped_int;
                }
                oc_sema_record_expr_result(ctx, operand, &info);
                break;
            }

            if (op == OC_UNARY_ADDR || op == OC_UNARY_ADDR_MUT) {
                bool is_mut = (op == OC_UNARY_ADDR_MUT);
                OcExprInfo oi = oc_sema_check_expr_impl(ctx, operand, NULL, true);
                if (oc_type_is_error(oi.type)) {
                    info.type = tt->ty_error;
                    break;
                }
                if (!oi.is_lvalue) {
                    oc_sema_error(ctx, expr->span, "cannot take address of a temporary value");
                    info.type = tt->ty_error;
                    break;
                }
                if (is_mut && !oi.is_mut_lvalue) {
                    if (oi.lvalue_root != NULL && !oi.lvalue_through_deref) {
                        oc_sema_error(ctx, expr->span,
                                      "cannot take mutable reference '&mut' to immutable variable '" OC_STR_FMT "'",
                                      OC_STR_ARG(oi.lvalue_root->name));
                        if (!oi.lvalue_root->is_param && !oi.lvalue_root->is_self) {
                            oc_sema_note(ctx, oi.lvalue_root->span,
                                         "help: declare '" OC_STR_FMT "' as mutable with 'var " OC_STR_FMT " ...'",
                                         OC_STR_ARG(oi.lvalue_root->name),
                                         OC_STR_ARG(oi.lvalue_root->name));
                        }
                    } else {
                        oc_sema_error(ctx, expr->span,
                                      "cannot take mutable reference '&mut' to an immutable location");
                    }
                    info.type = tt->ty_error;
                    break;
                }

                info.type = oc_type_ptr(tt, oi.type, is_mut);
                break;
            }

            if (op == OC_UNARY_TRY) {
                OcExprInfo oi = oc_sema_check_expr_rvalue(ctx, operand, NULL);
                if (oc_type_is_error(oi.type)) {
                    info.type = tt->ty_error;
                    break;
                }
                if (oi.type->kind != OC_TY_ERROR_UNION) {
                    oc_sema_error(ctx, expr->span,
                                  "'try' expects an error union, found '%s'",
                                  oc_type_to_cstr(&ctx->env->res->arena, oi.type));
                    info.type = tt->ty_error;
                    break;
                }
                if (!ctx->fn.in_fn || ctx->fn.ret_type == NULL ||
                    ctx->fn.ret_type->kind != OC_TY_ERROR_UNION) {
                    oc_sema_error(ctx, expr->span,
                                  "'try' can only be used inside a function returning an error union");
                } else {
                    OcType *fn_err = ctx->fn.ret_type->as.error_union.err_type;
                    OcType *op_err = oi.type->as.error_union.err_type;
                    if (fn_err != NULL && (op_err == NULL || !oc_type_eq(fn_err, op_err))) {
                        oc_sema_error(ctx, expr->span,
                                      "'try' cannot propagate error type '%s' into function returning '%s'",
                                      op_err != NULL ? oc_type_to_cstr(&ctx->env->res->arena, op_err) : "anyerror",
                                      oc_type_to_cstr(&ctx->env->res->arena, ctx->fn.ret_type));
                    }
                }
                info.type = oi.type->as.error_union.ok_type;
                break;
            }

            OcExprInfo oi = oc_sema_check_expr_rvalue(ctx, operand,
                (op == OC_UNARY_LOG_NOT) ? tt->ty_bool : lit_exp);
            if (oc_type_is_error(oi.type)) {
                info.type = tt->ty_error;
                break;
            }

            if (op == OC_UNARY_LOG_NOT) {
                if (oi.type->kind != OC_TY_BOOL) {
                    oc_sema_report_type_mismatch(ctx, operand->span, "logical 'not'", tt->ty_bool, oi.type);
                }
                info.type = tt->ty_bool;
                if (oi.is_const && oi.const_val.kind == OC_CONST_BOOL) {
                    info.is_const = true;
                    info.const_val.kind = OC_CONST_BOOL;
                    info.const_val.bool_val = !oi.const_val.bool_val;
                }
            } else if (op == OC_UNARY_BIT_NOT) {
                if (!oc_type_is_int(oi.type)) {
                    oc_sema_error(ctx, expr->span, "bitwise '~' requires an integer operand, found '%s'",
                                  oc_type_to_cstr(&ctx->env->res->arena, oi.type));
                    info.type = tt->ty_error;
                } else {
                    info.type = oi.type;
                }
            } else if (op == OC_UNARY_NEG) {
                if (oc_type_is_unsigned_int(oi.type)) {
                    oc_sema_error(ctx, expr->span, "cannot apply unary '-' to unsigned type '%s'",
                                  oc_type_to_cstr(&ctx->env->res->arena, oi.type));
                    info.type = tt->ty_error;
                } else if (!oc_type_is_numeric(oi.type)) {
                    oc_sema_error(ctx, expr->span, "unary '-' requires a numeric operand, found '%s'",
                                  oc_type_to_cstr(&ctx->env->res->arena, oi.type));
                    info.type = tt->ty_error;
                } else {
                    info.type = oi.type;
                    if (oi.is_const && oi.const_val.kind == OC_CONST_INT && oc_type_is_concrete_int(oi.type)) {
                        /* -x == 0 - x with checked semantics (-MIN overflows) */
                        OcExprInfo zero = oi;
                        zero.const_val = (OcConstVal){ .kind = OC_CONST_INT };
                        fold_concrete_int_binary(ctx, expr, oi.type, OC_BIN_SUB, &zero, &oi, &info);
                    } else if (oi.is_const && oi.const_val.kind == OC_CONST_INT) {
                        info.is_const = true;
                        info.const_val = oi.const_val;
                        info.const_val.is_negative = !oi.const_val.is_negative && oi.const_val.u64_val != 0u;
                        info.const_val.i64_val = (int64_t)(0u - (uint64_t)oi.const_val.i64_val);
                    }
                }
            } else if (op == OC_UNARY_POS) {
                if (!oc_type_is_numeric(oi.type)) {
                    oc_sema_error(ctx, expr->span, "unary '+' requires a numeric operand, found '%s'",
                                  oc_type_to_cstr(&ctx->env->res->arena, oi.type));
                    info.type = tt->ty_error;
                } else {
                    info.type = oi.type;
                    info.is_const = oi.is_const;
                    info.const_val = oi.const_val;
                }
            }
            break;
        }

        case OC_EXPR_BINARY:
            info = check_binary_expr(ctx, expr, expected);
            break;

        case OC_EXPR_CAST:
            info = check_cast_expr(ctx, expr);
            break;

        case OC_EXPR_CALL:
            info = oc_sema_check_call_expr(ctx, expr, expected);
            break;

        case OC_EXPR_FIELD:
            info = check_field_expr(ctx, expr);
            break;

        case OC_EXPR_GENERIC_INST: {
            OcExprInfo ti = oc_sema_check_expr_impl(ctx, expr->as.generic_inst.target, NULL, true);
            if (oc_type_is_error(ti.type)) {
                info.type = tt->ty_error;
                break;
            }
            if (ti.sym != NULL && ti.sym->is_generic) {
                if (ti.sym->kind == OC_SYM_TYPE) {
                    OcType *ity = oc_sema_instantiate_type(ctx, (OcSymbol *)ti.sym,
                                                           expr->as.generic_inst.args,
                                                           expr->as.generic_inst.arg_count,
                                                           expr->span);
                    OcSymbol *isym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE, ti.sym->name, expr->span);
                    isym->type = ity;
                    isym->is_resolved = true;
                    info.type = ity;
                    info.sym = isym;
                } else if (ti.sym->kind == OC_SYM_FN) {
                    OcSymbol *isym = oc_sema_instantiate_fn_explicit(ctx, (OcSymbol *)ti.sym,
                                                                     expr->as.generic_inst.args,
                                                                     expr->as.generic_inst.arg_count,
                                                                     expr->span);
                    info.type = (isym != NULL && isym->type != NULL) ? isym->type : tt->ty_error;
                    info.sym = isym;
                } else {
                    oc_sema_error(ctx, expr->span, "cannot apply generic arguments here");
                    info.type = tt->ty_error;
                }
            } else {
                oc_sema_error(ctx, expr->span, "cannot apply generic arguments to non-generic expression");
                info.type = tt->ty_error;
            }
            break;
        }

        case OC_EXPR_INDEX: {
            OcExprInfo ti = oc_sema_check_expr_impl(ctx, expr->as.index.target, NULL, true);

            /* Disambiguate `GenericName[Arg]` (instantiation) vs `arr[idx]` (indexing) */
            if (ti.sym != NULL && ti.sym->is_generic) {
                OcGenericArg single_arg = {
                    .is_type = false,
                    .type_node = NULL,
                    .expr_node = expr->as.index.index,
                    .span = expr->as.index.index != NULL ? expr->as.index.index->span : expr->span
                };
                if (ti.sym->kind == OC_SYM_TYPE) {
                    OcType *ity = oc_sema_instantiate_type(ctx, (OcSymbol *)ti.sym,
                                                           &single_arg, 1u, expr->span);
                    OcSymbol *isym = oc_sema_alloc_symbol(ctx, OC_SYM_TYPE, ti.sym->name, expr->span);
                    isym->type = ity;
                    isym->is_resolved = true;
                    info.type = ity;
                    info.sym = isym;
                } else if (ti.sym->kind == OC_SYM_FN) {
                    OcSymbol *isym = oc_sema_instantiate_fn_explicit(ctx, (OcSymbol *)ti.sym,
                                                                     &single_arg, 1u, expr->span);
                    info.type = (isym != NULL && isym->type != NULL) ? isym->type : tt->ty_error;
                    info.sym = isym;
                } else {
                    oc_sema_error(ctx, expr->span, "cannot apply generic argument here");
                    info.type = tt->ty_error;
                }
                break;
            }

            /* Range slicing: `target[start..end]` */
            if (expr->as.index.index != NULL && expr->as.index.index->kind == OC_EXPR_RANGE) {
                const OcExpr *rng = expr->as.index.index;
                if (rng->as.range.start != NULL && rng->as.range.end != NULL) {
                    OcExprInfo ri = oc_sema_check_expr_rvalue(ctx, rng, NULL);
                    OC_UNUSED(ri);
                } else {
                    /* `a[..]`, `a[i..]`, `a[..j]`: the missing bound is 0 or the length */
                    const OcExpr *bounds[2] = { rng->as.range.start, rng->as.range.end };
                    for (size_t b = 0; b < 2u; b++) {
                        if (bounds[b] == NULL) continue;
                        OcExprInfo bi = oc_sema_check_expr_rvalue(ctx, bounds[b], tt->ty_usize);
                        if (!oc_type_is_error(bi.type) && !oc_type_is_int(bi.type)) {
                            oc_sema_error(ctx, bounds[b]->span, "slice bounds must be integers, found '%s'",
                                          oc_type_to_cstr(&ctx->env->res->arena, bi.type));
                        } else if (bi.type->kind == OC_TY_UNTYPED_INT) {
                            oc_sema_check_coerce(ctx, bounds[b], &bi, tt->ty_usize, "slice bound");
                        }
                    }
                }
                if (rng->as.range.inclusive) {
                    oc_sema_error(ctx, rng->span, "slice syntax requires half-open range 'start..end'");
                }
                if (oc_type_is_error(ti.type)) {
                    info.type = tt->ty_error;
                    break;
                }
                if (ti.type->kind == OC_TY_MANY_PTR && rng->as.range.end == NULL) {
                    oc_sema_error(ctx, rng->span,
                                  "a raw pointer has no length: slicing it needs an end, as in 'p[start..end]'");
                    info.type = tt->ty_error;
                    break;
                }
                if (ti.type->kind == OC_TY_MANY_PTR) {
                    oc_sema_record_unsafe_op(ctx, OC_UNSAFE_OP_RAW_INDEX, expr->span,
                                             "slicing raw multi-item pointer");
                    info.type = oc_type_slice(tt, ti.type->as.ptr.elem, ti.type->as.ptr.is_mut);
                } else if (ti.type->kind == OC_TY_SLICE) {
                    info.type = ti.type;
                } else if (ti.type->kind == OC_TY_ARRAY) {
                    bool is_mut = ti.is_lvalue && ti.is_mut_lvalue;
                    info.type = oc_type_slice(tt, ti.type->as.array.elem, is_mut);
                } else if (ti.type->kind == OC_TY_STR) {
                    info.type = tt->ty_str;
                } else {
                    oc_sema_error(ctx, expr->span, "cannot slice value of type '%s'",
                                  oc_type_to_cstr(&ctx->env->res->arena, ti.type));
                    info.type = tt->ty_error;
                }
                break;
            }

            OcExprInfo ii = oc_sema_check_expr_rvalue(ctx, expr->as.index.index, tt->ty_usize);

            if (!oc_type_is_error(ii.type)) {
                if (!oc_type_is_int(ii.type)) {
                    oc_sema_error(ctx, expr->as.index.index->span,
                                  "index must be an integer, found '%s'",
                                  oc_type_to_cstr(&ctx->env->res->arena, ii.type));
                } else if (ii.is_const && ii.const_val.kind == OC_CONST_INT &&
                           ii.const_val.is_negative) {
                    oc_sema_error(ctx, expr->as.index.index->span, "index cannot be negative");
                }
            }

            if (oc_type_is_error(ti.type)) {
                info.type = tt->ty_error;
                break;
            }

            if (ti.type->kind == OC_TY_ARRAY) {
                if (ii.is_const && ii.const_val.kind == OC_CONST_INT &&
                    !ii.const_val.is_negative && ii.const_val.u64_val >= ti.type->as.array.len) {
                    oc_sema_error(ctx, expr->as.index.index->span,
                                  "index %" PRIu64 " out of bounds for array of length %" PRIu64,
                                  ii.const_val.u64_val, ti.type->as.array.len);
                }
                info.type = ti.type->as.array.elem;
                info.is_lvalue = ti.is_lvalue;
                info.is_mut_lvalue = ti.is_mut_lvalue;
                info.lvalue_root = ti.lvalue_root;
                info.lvalue_through_deref = ti.lvalue_through_deref;
            } else if (ti.type->kind == OC_TY_SLICE) {
                info.type = ti.type->as.ptr.elem;
                info.is_lvalue = true;
                info.is_mut_lvalue = ti.type->as.ptr.is_mut;
                info.lvalue_root = ti.lvalue_root;
                info.lvalue_through_deref = true;
            } else if (ti.type->kind == OC_TY_STR) {
                info.type = tt->ty_u8;
                info.is_lvalue = false;
            } else if (ti.type->kind == OC_TY_MANY_PTR) {
                oc_sema_record_unsafe_op(ctx, OC_UNSAFE_OP_RAW_INDEX, expr->span,
                                         "indexing raw multi-item pointer");
                info.type = ti.type->as.ptr.elem;
                info.is_lvalue = true;
                info.is_mut_lvalue = ti.type->as.ptr.is_mut;
                info.lvalue_through_deref = true;
            } else if (ti.type->kind == OC_TY_OPTIONAL) {
                oc_sema_error(ctx, expr->span,
                              "cannot index optional type '%s'; unwrap with 'if let', 'orelse', or a null check first",
                              oc_type_to_cstr(&ctx->env->res->arena, ti.type));
                info.type = tt->ty_error;
            } else {
                oc_sema_error(ctx, expr->span, "cannot index value of type '%s'",
                              oc_type_to_cstr(&ctx->env->res->arena, ti.type));
                info.type = tt->ty_error;
            }
            break;
        }

        case OC_EXPR_DEREF: {
            OcExprInfo ti = oc_sema_check_expr_rvalue(ctx, expr->as.deref.target, NULL);
            if (oc_type_is_error(ti.type)) {
                info.type = tt->ty_error;
                break;
            }
            if (ti.type->kind == OC_TY_PTR) {
                info.type = ti.type->as.ptr.elem;
                info.is_lvalue = true;
                info.is_mut_lvalue = ti.type->as.ptr.is_mut;
                info.lvalue_root = ti.lvalue_root;
                info.lvalue_through_deref = true;
            } else if (ti.type->kind == OC_TY_MANY_PTR) {
                oc_sema_record_unsafe_op(ctx, OC_UNSAFE_OP_RAW_DEREF, expr->span,
                                         "dereferencing raw multi-item pointer");
                info.type = ti.type->as.ptr.elem;
                info.is_lvalue = true;
                info.is_mut_lvalue = ti.type->as.ptr.is_mut;
                info.lvalue_through_deref = true;
            } else if (ti.type->kind == OC_TY_OPTIONAL) {
                oc_sema_error(ctx, expr->span,
                              "cannot dereference optional type '%s'; unwrap with 'if let', 'orelse', or a null check first",
                              oc_type_to_cstr(&ctx->env->res->arena, ti.type));
                info.type = tt->ty_error;
            } else {
                oc_sema_error(ctx, expr->span, "cannot dereference non-pointer type '%s'",
                              oc_type_to_cstr(&ctx->env->res->arena, ti.type));
                info.type = tt->ty_error;
            }
            break;
        }

        case OC_EXPR_RANGE: {
            if (expr->as.range.start == NULL || expr->as.range.end == NULL) {
                oc_sema_error(ctx, expr->span, "a range needs both ends here; 'a..', '..b' and '..' are only for slicing");
                info.type = tt->ty_error;
                break;
            }
            OcExprInfo si = oc_sema_check_expr_rvalue(ctx, expr->as.range.start, NULL);
            OcType *end_hint = oc_type_is_concrete_int(si.type) ? si.type : NULL;
            OcExprInfo ei = oc_sema_check_expr_rvalue(ctx, expr->as.range.end, end_hint);

            if (oc_type_is_error(si.type) || oc_type_is_error(ei.type)) {
                info.type = tt->ty_error;
                break;
            }
            if (!oc_type_is_int(si.type) || !oc_type_is_int(ei.type)) {
                oc_sema_error(ctx, expr->span,
                              "range bounds must be integers, found '%s' and '%s'",
                              oc_type_to_cstr(&ctx->env->res->arena, si.type),
                              oc_type_to_cstr(&ctx->env->res->arena, ei.type));
                info.type = tt->ty_error;
                break;
            }
            OcType *elem = si.type;
            if (si.type->kind == OC_TY_UNTYPED_INT && oc_type_is_concrete_int(ei.type)) {
                if (si.is_const) oc_sema_check_int_const_range(ctx, expr->as.range.start->span, &si.const_val, ei.type);
                elem = ei.type;
            } else if (ei.type->kind == OC_TY_UNTYPED_INT && oc_type_is_concrete_int(si.type)) {
                if (ei.is_const) oc_sema_check_int_const_range(ctx, expr->as.range.end->span, &ei.const_val, si.type);
                elem = si.type;
            } else if (si.type->kind == OC_TY_UNTYPED_INT && ei.type->kind == OC_TY_UNTYPED_INT) {
                elem = tt->ty_i32;
            } else if (!oc_type_eq(si.type, ei.type)) {
                oc_sema_report_type_mismatch(ctx, expr->span, "range bounds", si.type, ei.type);
                info.type = tt->ty_error;
                break;
            }
            info.type = oc_type_range(tt, elem, expr->as.range.inclusive);
            break;
        }

        case OC_EXPR_TUPLE: {
            size_t count = expr->as.array_lit.elem_count;
            const OcStructInfo *exp_tup = (expected != NULL && expected->kind == OC_TY_STRUCT &&
                                           expected->as.struct_info->is_tuple &&
                                           expected->as.struct_info->field_count == count)
                ? expected->as.struct_info : NULL;
            OcType **elems = (OcType **)malloc((count > 0 ? count : 1u) * sizeof(OcType *));
            OC_ASSERT(elems != NULL);
            bool bad = false;
            for (size_t i = 0; i < count; i++) {
                const OcExpr *e = expr->as.array_lit.elems[i];
                OcType *want = exp_tup != NULL ? exp_tup->fields[i].type : NULL;
                OcExprInfo ei = oc_sema_check_expr_rvalue(ctx, e, want);
                if (want != NULL) {
                    (void)oc_sema_check_coerce(ctx, e, &ei, want, "tuple element");
                    elems[i] = want;
                } else {
                    elems[i] = oc_sema_default_type(ctx, ei.type);
                    if (elems[i]->kind == OC_TY_NULL) {
                        oc_sema_error(ctx, e->span, "cannot infer the type of 'null' in a tuple; annotate the tuple type");
                        bad = true;
                    } else if (ei.type->kind == OC_TY_UNTYPED_INT || ei.type->kind == OC_TY_UNTYPED_FLOAT) {
                        (void)oc_sema_check_coerce(ctx, e, &ei, elems[i], "tuple element");
                    }
                }
                if (oc_type_is_error(elems[i])) bad = true;
                else if (elems[i]->kind == OC_TY_VOID || elems[i]->kind == OC_TY_NORETURN) {
                    oc_sema_error(ctx, e->span, "a tuple element cannot have type '%s'",
                                  oc_type_to_cstr(&ctx->env->res->arena, elems[i]));
                    bad = true;
                }
            }
            info.type = bad ? tt->ty_error : oc_sema_tuple_type(ctx, elems, count);
            free(elems);
            break;
        }

        case OC_EXPR_ARRAY_LIT: {
            size_t count = expr->as.array_lit.elem_count;
            OcType *elem_exp = NULL;
            OcType *eff_exp = expected;
            if (eff_exp != NULL && eff_exp->kind == OC_TY_OPTIONAL) {
                eff_exp = eff_exp->as.optional.inner;
            } else if (eff_exp != NULL && eff_exp->kind == OC_TY_ERROR_UNION) {
                eff_exp = eff_exp->as.error_union.ok_type;
            }
            if (eff_exp != NULL) {
                if (eff_exp->kind == OC_TY_ARRAY) elem_exp = eff_exp->as.array.elem;
                else if (eff_exp->kind == OC_TY_SLICE) elem_exp = eff_exp->as.ptr.elem;
            }
            if (count == 0) {
                if (elem_exp == NULL) {
                    oc_sema_error(ctx, expr->span, "cannot infer element type of empty array literal");
                    info.type = tt->ty_error;
                } else if (eff_exp->kind == OC_TY_SLICE) {
                    info.type = eff_exp; /* `[]` as a slice: empty, pointing at no storage */
                } else {
                    info.type = oc_type_array(tt, elem_exp, 0u);
                }
                break;
            }

            OcType *inferred = elem_exp;
            for (size_t i = 0; i < count; i++) {
                OcExpr *el = expr->as.array_lit.elems[i];
                OcExprInfo ei = oc_sema_check_expr_rvalue(ctx, el, inferred);
                if (oc_type_is_error(ei.type)) {
                    inferred = tt->ty_error;
                    continue;
                }
                if (inferred == NULL || inferred->kind == OC_TY_UNTYPED_INT ||
                    inferred->kind == OC_TY_UNTYPED_FLOAT) {
                    if (inferred == NULL) {
                        inferred = ei.type;
                    } else if (inferred->kind == OC_TY_UNTYPED_INT && oc_type_is_concrete_int(ei.type)) {
                        inferred = ei.type;
                    } else if (inferred->kind == OC_TY_UNTYPED_FLOAT && oc_type_is_float(ei.type)) {
                        inferred = ei.type;
                    }
                } else {
                    oc_sema_check_coerce(ctx, el, &ei, inferred, "array literal element");
                }
            }
            if (oc_type_is_error(inferred)) {
                info.type = tt->ty_error;
            } else {
                inferred = oc_sema_default_type(ctx, inferred);
                info.type = oc_type_array(tt, inferred, (uint64_t)count);
            }
            break;
        }

        case OC_EXPR_STRUCT_LIT: {
            OcType *sty = oc_sema_resolve_type(ctx, expr->as.struct_lit.type_path);
            if (oc_type_is_error(sty)) {
                info.type = tt->ty_error;
                break;
            }
            if (sty->kind != OC_TY_STRUCT) {
                oc_sema_error(ctx, expr->as.struct_lit.type_path->span,
                              "'%s' is not a struct type",
                              oc_type_to_cstr(&ctx->env->res->arena, sty));
                info.type = tt->ty_error;
                break;
            }
            const OcStructInfo *si = sty->as.struct_info;
            for (size_t f = 0; f < si->field_count; f++) {
                if (!oc_sema_struct_member_visible(ctx, si, si->fields[f].is_pub)) {
                    oc_sema_error(ctx, expr->as.struct_lit.type_path->span,
                                  "cannot construct '" OC_STR_FMT "' outside its module: field '" OC_STR_FMT "' is private",
                                  OC_STR_ARG(si->name), OC_STR_ARG(si->fields[f].name));
                    break;
                }
            }
            bool *seen = NULL;
            if (si->field_count > 0) {
                seen = (bool *)calloc(si->field_count, sizeof(bool));
                OC_ASSERT(seen != NULL);
            }

            for (size_t i = 0; i < expr->as.struct_lit.field_count; i++) {
                const OcFieldInit *fi = &expr->as.struct_lit.fields[i];
                size_t found_idx = SIZE_MAX;
                for (size_t f = 0; f < si->field_count; f++) {
                    if (oc_str_eq(si->fields[f].name, fi->name.name)) {
                        found_idx = f;
                        break;
                    }
                }
                if (found_idx == SIZE_MAX) {
                    oc_sema_report_unknown_struct_field(ctx, fi->name.span, si, fi->name.name);
                    oc_sema_check_expr_rvalue(ctx, fi->value, NULL);
                    continue;
                }
                if (seen[found_idx]) {
                    oc_sema_error(ctx, fi->name.span,
                                  "duplicate field '" OC_STR_FMT "' in struct literal",
                                  OC_STR_ARG(fi->name.name));
                }
                seen[found_idx] = true;
                OcType *ftype = si->fields[found_idx].type;
                OcExprInfo vi = oc_sema_check_expr_rvalue(ctx, fi->value, ftype);
                oc_sema_check_coerce(ctx, fi->value, &vi, ftype, "struct field initializer");
            }

            if (si->is_union && expr->as.struct_lit.field_count != 1) {
                oc_sema_error(ctx, expr->span,
                              "a literal of union '" OC_STR_FMT "' sets exactly one field, not %zu",
                              OC_STR_ARG(si->name), expr->as.struct_lit.field_count);
            }
            for (size_t f = 0; f < si->field_count && !si->is_union; f++) {
                if (!seen[f] && si->fields[f].default_value == NULL) {
                    oc_sema_error(ctx, expr->span,
                                  "missing field '" OC_STR_FMT "' in initializer for struct '" OC_STR_FMT "'",
                                  OC_STR_ARG(si->fields[f].name), OC_STR_ARG(si->name));
                }
            }
            free(seen);

            info.type = sty;
            break;
        }

        case OC_EXPR_ORELSE: {
            OcExprInfo li = oc_sema_check_expr_rvalue(ctx, expr->as.orelse_expr.lhs, NULL);
            if (oc_type_is_error(li.type)) {
                info.type = tt->ty_error;
                break;
            }
            if (li.type->kind != OC_TY_OPTIONAL) {
                oc_sema_error(ctx, expr->as.orelse_expr.lhs->span,
                              "'orelse' expects an optional left operand, found '%s'",
                              oc_type_to_cstr(&ctx->env->res->arena, li.type));
                info.type = tt->ty_error;
                break;
            }
            OcType *inner = li.type->as.optional.inner;
            OcNarrowState ok_narrow, merged;
            oc_narrow_state_init(&ok_narrow);
            oc_narrow_state_init(&merged);
            oc_narrow_state_copy(&ok_narrow, &ctx->fn.narrow);

            OcExprInfo ri = oc_sema_check_expr_rvalue(ctx, expr->as.orelse_expr.fallback, inner);
            oc_sema_check_coerce(ctx, expr->as.orelse_expr.fallback, &ri, inner, "'orelse' fallback");

            oc_narrow_state_merge(&merged, &ok_narrow, &ctx->fn.narrow);
            oc_narrow_state_copy(&ctx->fn.narrow, &merged);
            oc_narrow_state_free(&ok_narrow);
            oc_narrow_state_free(&merged);

            info.type = inner;
            break;
        }

        case OC_EXPR_CATCH: {
            OcExprInfo li = oc_sema_check_expr_rvalue(ctx, expr->as.catch_expr.lhs, NULL);
            if (oc_type_is_error(li.type)) {
                info.type = tt->ty_error;
                break;
            }
            if (li.type->kind != OC_TY_ERROR_UNION) {
                oc_sema_error(ctx, expr->as.catch_expr.lhs->span,
                              "'catch' expects an error union, found '%s'",
                              oc_type_to_cstr(&ctx->env->res->arena, li.type));
                info.type = tt->ty_error;
                break;
            }
            OcType *ok_ty = li.type->as.error_union.ok_type;
            OcType *err_ty = li.type->as.error_union.err_type != NULL
                ? li.type->as.error_union.err_type
                : tt->ty_any_error;

            OcScope *prev_scope = ctx->scope;
            ctx->scope = oc_scope_new(&ctx->env->res->arena, prev_scope, OC_SCOPE_BLOCK);
            OcExprRes *cer = oc_sema_expr_res_mut(ctx->env->res, expr);
            cer->catch_scope_depth = ctx->scope->depth;
            if (expr->as.catch_expr.has_binding &&
                !oc_str_eq_cstr(expr->as.catch_expr.err_binding.name, "_")) {
                OcSymbol *eb = oc_sema_alloc_symbol(ctx, OC_SYM_VAR,
                                                    expr->as.catch_expr.err_binding.name,
                                                    expr->as.catch_expr.err_binding.span);
                eb->type = err_ty;
                eb->is_mut = false;
                oc_scope_insert(ctx->scope, eb);
                oc_sema_register_local(ctx, eb, OC_INIT_INIT);
                cer->catch_err_sym = eb;
            }

            if (expr->as.catch_expr.handler_block != NULL) {
                OcNarrowState ok_narrow, merged;
                oc_narrow_state_init(&ok_narrow);
                oc_narrow_state_init(&merged);
                oc_narrow_state_copy(&ok_narrow, &ctx->fn.narrow);

                if (ok_ty->kind == OC_TY_VOID) {
                    oc_sema_check_block_stmts(ctx, expr->as.catch_expr.handler_block, NULL);
                } else {
                    OcYield y;
                    oc_yield_init(&y, ctx, ok_ty, "'catch' block");
                    y.force_expected = true;
                    y.scope_depth = prev_scope->depth;
                    oc_sema_check_block_stmts(ctx, expr->as.catch_expr.handler_block, &y);
                    (void)oc_yield_finalize(ctx, &y);
                    oc_yield_free(&y);
                }

                oc_narrow_state_merge(&merged, &ok_narrow, &ctx->fn.narrow);
                oc_narrow_state_copy(&ctx->fn.narrow, &merged);
                oc_narrow_state_free(&ok_narrow);
                oc_narrow_state_free(&merged);
            } else if (expr->as.catch_expr.handler_expr != NULL) {
                OcNarrowState ok_narrow, merged;
                oc_narrow_state_init(&ok_narrow);
                oc_narrow_state_init(&merged);
                oc_narrow_state_copy(&ok_narrow, &ctx->fn.narrow);

                OcExprInfo hi = oc_sema_check_expr_rvalue(ctx, expr->as.catch_expr.handler_expr, ok_ty);
                oc_sema_check_coerce(ctx, expr->as.catch_expr.handler_expr, &hi, ok_ty, "'catch' fallback");

                oc_narrow_state_merge(&merged, &ok_narrow, &ctx->fn.narrow);
                oc_narrow_state_copy(&ctx->fn.narrow, &merged);
                oc_narrow_state_free(&ok_narrow);
                oc_narrow_state_free(&merged);
            }

            ctx->scope = prev_scope;
            info.type = ok_ty;
            break;
        }

        case OC_EXPR_COMPTIME: {
            OcExprInfo inner = oc_sema_check_expr_rvalue(ctx, expr->as.comptime_expr.expr, expected);
            info.type = inner.type;
            if (!oc_type_is_error(inner.type)) {
                OcConstVal cv;
                memset(&cv, 0, sizeof(cv));
                if (oc_comptime_eval_expr(ctx, expr->as.comptime_expr.expr, &cv)) {
                    OcExprRes *er = oc_sema_expr_res_mut(ctx->env->res, expr);
                    if (cv.kind == OC_CONST_STR) {
                        er->const_str = cv.str_val;
                        er->has_const_str = true;
                    } else {
                        uint64_t bits = (cv.kind == OC_CONST_BOOL)
                            ? (cv.bool_val ? 1u : 0u)
                            : (cv.is_negative ? (uint64_t)cv.i64_val : cv.u64_val);
                        er->const_u64 = bits;
                        er->has_const_u64 = true;
                    }
                    info.is_const = true;
                    info.const_val = cv;
                }
            }
            break;
        }

        case OC_EXPR_BUILTIN: {
            if (oc_sema_check_runtime_builtin(ctx, expr, expected, &info)) break;
            if (oc_str_eq_cstr(expr->as.builtin.name.name, "panic")) {
                if (expr->as.builtin.type_arg != NULL || expr->as.builtin.arg_count != 1u) {
                    oc_sema_error(ctx, expr->span, "'@panic' takes one argument: the message");
                } else {
                    /* A constant message is part of the program image; any other `str` is
                     * written out at run time (`@panic(@error_name(e))`) */
                    const OcExpr *msg = expr->as.builtin.args[0];
                    OcExprInfo mi = oc_sema_check_expr_rvalue(ctx, msg, tt->ty_str);
                    if (!oc_type_is_error(mi.type)) {
                        oc_sema_check_coerce(ctx, msg, &mi, tt->ty_str, "panic message");
                        if (mi.is_const && mi.const_val.kind == OC_CONST_STR) {
                            OcExprRes *mr = oc_sema_expr_res_mut(ctx->env->res, msg);
                            mr->const_str = mi.const_val.str_val;
                            mr->has_const_str = true;
                        }
                    }
                }
                info.type = tt->ty_noreturn;
                ctx->fn.narrow.terminated = true;
                break;
            }
            OcType *bty = tt->ty_error;
            OcConstVal cv;
            memset(&cv, 0, sizeof(cv));
            if (oc_comptime_eval_builtin(ctx, expr, &bty, &cv)) {
                info.type = bty;
                info.is_const = true;
                info.const_val = cv;
                OcExprRes *er = oc_sema_expr_res_mut(ctx->env->res, expr);
                if (cv.kind == OC_CONST_STR) {
                    er->const_str = cv.str_val;
                    er->has_const_str = true;
                } else {
                    uint64_t bits = (cv.kind == OC_CONST_BOOL)
                        ? (cv.bool_val ? 1u : 0u)
                        : (cv.is_negative ? (uint64_t)cv.i64_val : cv.u64_val);
                    er->const_u64 = bits;
                    er->has_const_u64 = true;
                }
            } else {
                info.type = bty;
            }
            break;
        }

        case OC_EXPR_SIZEOF:
        case OC_EXPR_ALIGNOF: {
            OcType *ty = oc_sema_resolve_type(ctx, expr->as.type_query.type_arg);
            uint64_t sz = 0, al = 1;
            OcType *pending = oc_type_is_error(ty) ? NULL : oc_type_pending_member_layout(ty);
            if (pending != NULL) {
                oc_sema_error(ctx, expr->span,
                              "%s of '%s' is needed before the members of '%s' are known",
                              expr->kind == OC_EXPR_SIZEOF ? "sizeof" : "alignof",
                              oc_type_to_cstr(&ctx->env->res->arena, ty),
                              oc_type_to_cstr(&ctx->env->res->arena, pending));
                oc_sema_note(ctx, expr->span,
                             "a constant used in a type (such as an array length) is evaluated while types "
                             "are being declared; declare '%s' before the declaration that needs it",
                             oc_type_to_cstr(&ctx->env->res->arena, pending));
                info.type = tt->ty_error;
                break;
            }
            if (!oc_type_is_error(ty) && !oc_type_layout(ty, &sz, &al)) {
                oc_sema_error(ctx, expr->span, "cannot compute %s of unsized or cyclic type '%s'",
                              expr->kind == OC_EXPR_SIZEOF ? "sizeof" : "alignof",
                              oc_type_to_cstr(&ctx->env->res->arena, ty));
                info.type = tt->ty_error;
                break;
            }
            uint64_t val = (expr->kind == OC_EXPR_SIZEOF) ? sz : al;
            OcExprRes *er = oc_sema_expr_res_mut(ctx->env->res, expr);
            er->const_u64 = val;
            er->has_const_u64 = true;
            info.type = tt->ty_usize;
            info.is_const = true;
            info.const_val = (OcConstVal){
                .kind = OC_CONST_INT,
                .u64_val = val,
                .i64_val = (int64_t)val,
                .is_negative = false
            };
            break;
        }

        case OC_EXPR_STMT:
            info = oc_sema_check_value_stmt(ctx, expr->as.stmt_expr.stmt, expected);
            break;

        case OC_EXPR_UNREACHABLE:
            info.type = tt->ty_noreturn;
            ctx->fn.narrow.terminated = true;
            break;

        case OC_EXPR_ARRAY_REPEAT: {
            OcType *elem_exp = NULL;
            if (expected != NULL) {
                if (expected->kind == OC_TY_ARRAY) elem_exp = expected->as.array.elem;
                else if (expected->kind == OC_TY_SLICE) elem_exp = expected->as.ptr.elem;
            }
            OcExprInfo vi = oc_sema_check_expr_rvalue(ctx, expr->as.array_repeat.value, elem_exp);
            OcExprInfo ci = oc_sema_check_expr_rvalue(ctx, expr->as.array_repeat.count, tt->ty_usize);
            bool count_ok = false;
            uint64_t count = 0;
            if (!oc_type_is_error(ci.type)) {
                if (!oc_type_is_int(ci.type) || !ci.is_const || ci.const_val.kind != OC_CONST_INT) {
                    oc_sema_error(ctx, expr->as.array_repeat.count->span,
                                  "the length in '[value; length]' must be a constant integer");
                } else if (ci.const_val.is_negative) {
                    oc_sema_error(ctx, expr->as.array_repeat.count->span,
                                  "the length in '[value; length]' must not be negative");
                } else {
                    count = ci.const_val.u64_val;
                    count_ok = true;
                }
            }
            if (!count_ok || oc_type_is_error(vi.type)) {
                info.type = tt->ty_error;
                break;
            }
            OcType *et = elem_exp;
            if (et == NULL || !oc_sema_is_assignable(et, vi.type)) {
                et = oc_sema_default_type(ctx, vi.type);
            }
            if (et->kind == OC_TY_VOID || et->kind == OC_TY_NORETURN || et->kind == OC_TY_NULL) {
                oc_sema_error(ctx, expr->as.array_repeat.value->span, "cannot make an array of '%s'",
                              oc_type_to_cstr(&ctx->env->res->arena, et));
                info.type = tt->ty_error;
                break;
            }
            if (!oc_type_is_error(et) && oc_type_is_owning(et)) {
                oc_sema_error(ctx, expr->as.array_repeat.value->span,
                              "cannot repeat owning type '%s' in array literal '[value; N]'",
                              oc_type_to_cstr(&ctx->env->res->arena, et));
                info.type = tt->ty_error;
                break;
            }
            oc_sema_check_coerce(ctx, expr->as.array_repeat.value, &vi, et, "array literal element");
            info.type = oc_type_array(tt, et, count);
            break;
        }
    }

    oc_sema_record_expr_result(ctx, expr, &info);
    return info;
}

bool oc_sema_check_panic_message(OcSemaCtx *ctx, const OcExpr *msg) {
    OcTypeTable *tt = &ctx->env->res->types;
    OcExprInfo mi = oc_sema_check_expr_rvalue(ctx, msg, tt->ty_str);
    if (oc_type_is_error(mi.type)) return false;
    if (mi.type->kind != OC_TY_STR || !mi.is_const || mi.const_val.kind != OC_CONST_STR) {
        oc_sema_error(ctx, msg->span, "a panic message must be a constant string");
        return false;
    }
    OcExprRes *mr = oc_sema_expr_res_mut(ctx->env->res, msg);
    mr->const_str = mi.const_val.str_val;
    mr->has_const_str = true;
    return true;
}

OcExprInfo oc_sema_check_expr(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected) {
    return oc_sema_check_expr_impl(ctx, expr, expected, false);
}

OcExprInfo oc_sema_check_expr_place(OcSemaCtx *ctx, const OcExpr *expr) {
    return oc_sema_check_expr_impl(ctx, expr, NULL, true);
}

OcExprInfo oc_sema_check_expr_rvalue(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected) {
    OcExprInfo info = oc_sema_check_expr_impl(ctx, expr, expected, true);
    if (info.sym != NULL && info.sym->is_generic) {
        oc_sema_error(ctx, expr->span,
                      "generic %s '" OC_STR_FMT "' requires explicit type arguments",
                      info.sym->kind == OC_SYM_FN ? "function" : "type",
                      OC_STR_ARG(info.sym->name));
        info.type = ctx->env->res->types.ty_error;
    }
    return info;
}

