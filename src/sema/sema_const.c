#include "sema/sema_internal.h"

#include <inttypes.h>
#include <string.h>

/* --- Literal Parsing Helpers --- */

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool oc_parse_int_literal(OcStr lex, uint64_t *out_val) {
    if (lex.len == 0) return false;
    uint64_t base = 10u;
    size_t i = 0;

    if (lex.len >= 2u && lex.data[0] == '0') {
        char p = lex.data[1];
        if (p == 'x' || p == 'X') {
            base = 16u;
            i = 2u;
        } else if (p == 'b' || p == 'B') {
            base = 2u;
            i = 2u;
        } else if (p == 'o' || p == 'O') {
            base = 8u;
            i = 2u;
        }
    }

    uint64_t acc = 0;
    bool saw_digit = false;
    for (; i < lex.len; i++) {
        char c = lex.data[i];
        if (c == '_') continue;
        int d = hex_digit(c);
        if (d < 0 || (uint64_t)d >= base) {
            return false;
        }
        saw_digit = true;
        if (acc > (UINT64_MAX - (uint64_t)d) / base) {
            return false;
        }
        acc = acc * base + (uint64_t)d;
    }

    if (!saw_digit) return false;
    if (out_val != NULL) *out_val = acc;
    return true;
}

bool oc_parse_char_literal(OcStr lex, uint32_t *out_codepoint) {
    /* Strip surrounding single quotes */
    if (lex.len < 3u || lex.data[0] != '\'' || lex.data[lex.len - 1u] != '\'') {
        return false;
    }
    const char *s = lex.data + 1u;
    size_t n = lex.len - 2u;
    uint32_t cp = 0;

    if (s[0] == '\\') {
        if (n < 2u) return false;
        switch (s[1]) {
            case 'n':  cp = '\n'; break;
            case 'r':  cp = '\r'; break;
            case 't':  cp = '\t'; break;
            case '\\': cp = '\\'; break;
            case '\'': cp = '\''; break;
            case '"':  cp = '"'; break;
            case '0':  cp = 0; break;
            case 'x': {
                if (n < 4u) return false;
                int h1 = hex_digit(s[2]);
                int h2 = hex_digit(s[3]);
                if (h1 < 0 || h2 < 0) return false;
                cp = (uint32_t)((h1 << 4) | h2);
                break;
            }
            case 'u': {
                if (n < 4u || s[2] != '{' || s[n - 1u] != '}') return false;
                uint32_t acc = 0;
                for (size_t i = 3u; i < n - 1u; i++) {
                    int h = hex_digit(s[i]);
                    if (h < 0) return false;
                    acc = (acc << 4u) | (uint32_t)h;
                }
                cp = acc;
                break;
            }
            default:
                return false;
        }
    } else {
        unsigned char b0 = (unsigned char)s[0];
        if (b0 < 0x80u) {
            cp = b0;
        } else if ((b0 & 0xE0u) == 0xC0u && n >= 2u) {
            cp = ((uint32_t)(b0 & 0x1Fu) << 6u) | (uint32_t)((unsigned char)s[1] & 0x3Fu);
        } else if ((b0 & 0xF0u) == 0xE0u && n >= 3u) {
            cp = ((uint32_t)(b0 & 0x0Fu) << 12u) |
                 ((uint32_t)((unsigned char)s[1] & 0x3Fu) << 6u) |
                 (uint32_t)((unsigned char)s[2] & 0x3Fu);
        } else if ((b0 & 0xF8u) == 0xF0u && n >= 4u) {
            cp = ((uint32_t)(b0 & 0x07u) << 18u) |
                 ((uint32_t)((unsigned char)s[1] & 0x3Fu) << 12u) |
                 ((uint32_t)((unsigned char)s[2] & 0x3Fu) << 6u) |
                 (uint32_t)((unsigned char)s[3] & 0x3Fu);
        } else {
            return false;
        }
    }

    if (out_codepoint != NULL) *out_codepoint = cp;
    return true;
}

OcType *oc_sema_default_type(OcSemaCtx *ctx, OcType *t) {
    if (t == NULL) return ctx->env->res->types.ty_error;
    if (t->kind == OC_TY_UNTYPED_INT) return ctx->env->res->types.ty_i32;
    if (t->kind == OC_TY_UNTYPED_FLOAT) return ctx->env->res->types.ty_f64;
    return t;
}

/* Unwraps ?T or T ! E to obtain an inner numeric expected type for literal adaptation. */
OcType *oc_sema_unwrap_expected_for_literal(OcType *expected) {
    if (expected == NULL) return NULL;
    if (expected->kind == OC_TY_OPTIONAL) {
        return oc_sema_unwrap_expected_for_literal(expected->as.optional.inner);
    }
    if (expected->kind == OC_TY_ERROR_UNION) {
        return oc_sema_unwrap_expected_for_literal(expected->as.error_union.ok_type);
    }
    return expected;
}

/* Checks that an untyped integer constant fits `target_type` and reports overflow if not. */
bool oc_sema_check_int_const_range(OcSemaCtx *ctx, OcSpan span, const OcConstVal *cv,
                                  const OcType *target) {
    if (cv == NULL || cv->kind != OC_CONST_INT || !oc_type_is_concrete_int(target)) {
        return true;
    }
    if (oc_int_type_fits_u64(target, cv->u64_val, cv->is_negative)) {
        return true;
    }
    const char *ts = oc_type_to_cstr(&ctx->env->res->arena, target);
    if (cv->is_negative) {
        oc_sema_error(ctx, span, "integer literal '-%" PRIu64 "' out of range for type '%s'",
                      cv->u64_val, ts);
    } else {
        oc_sema_error(ctx, span, "integer literal '%" PRIu64 "' overflows type '%s'",
                      cv->u64_val, ts);
    }
    return false;
}

/* --- Coercion Checking (assignability + mutability + literal range + array-slice origin) --- */

bool oc_sema_check_coerce(OcSemaCtx *ctx, const OcExpr *expr, OcExprInfo *info,
                          OcType *expected, const char *context) {
    if (expected == NULL || oc_type_is_error(expected) || oc_type_is_error(info->type)) {
        return true;
    }
    OcSpan span = expr != NULL ? expr->span : oc_span_make(0, 0);

    /* `*T` / `*mut T` -> `*dyn I` (or `?*dyn I`): `T` must implement `I` */
    OcType *dyn_dst = expected->kind == OC_TY_OPTIONAL ? expected->as.optional.inner : expected;
    if (dyn_dst->kind == OC_TY_DYN_PTR && info->type->kind == OC_TY_PTR) {
        return oc_sema_check_dyn_coerce(ctx, expr, info, expected, context);
    }

    if (!oc_sema_is_assignable(expected, info->type)) {
        oc_sema_report_type_mismatch(ctx, span, context, expected, info->type);
        return false;
    }

    /* Check untyped int range against target integer type */
    OcType *lit_target = oc_sema_unwrap_expected_for_literal(expected);
    if (info->type->kind == OC_TY_UNTYPED_INT && info->is_const &&
        lit_target != NULL && oc_type_is_concrete_int(lit_target)) {
        if (!oc_sema_check_int_const_range(ctx, span, &info->const_val, lit_target)) {
            return false;
        }
        info->type = lit_target;
        oc_sema_record_expr_result(ctx, expr, info);
    } else if (info->type->kind == OC_TY_UNTYPED_FLOAT &&
               lit_target != NULL && oc_type_is_float(lit_target)) {
        info->type = lit_target;
        oc_sema_record_expr_result(ctx, expr, info);
    } else if (info->type->kind == OC_TY_NULL && expected->kind == OC_TY_OPTIONAL) {
        info->type = expected;
        oc_sema_record_expr_result(ctx, expr, info);
    }

    /* Array [N]T -> slice []T / []mut T mutability & safety metadata */
    if (expected->kind == OC_TY_SLICE && info->type->kind == OC_TY_ARRAY) {
        if (expected->as.ptr.is_mut) {
            if (!info->is_lvalue || !info->is_mut_lvalue) {
                oc_sema_error(ctx, span,
                              "cannot pass immutable array as mutable slice '%s'",
                              oc_type_to_cstr(&ctx->env->res->arena, expected));
                if (info->lvalue_root != NULL && !info->lvalue_root->is_mut &&
                    !info->lvalue_root->is_param) {
                    oc_sema_note(ctx, info->lvalue_root->span,
                                 "help: declare '" OC_STR_FMT "' as mutable with 'var " OC_STR_FMT " ...'",
                                 OC_STR_ARG(info->lvalue_root->name),
                                 OC_STR_ARG(info->lvalue_root->name));
                }
                return false;
            }
        }
        if (expr != NULL) {
            OcExprRes *er = oc_sema_expr_res_mut(ctx->env->res, expr);
            er->coerce_array_slice = true;
            er->coerce_mut_slice = expected->as.ptr.is_mut;
        }
    }

    return true;
}

bool oc_sema_eval_const_expr(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected,
                             OcConstVal *out_val, OcType **out_type) {
    if (expr == NULL) return false;
    OcExprInfo info = oc_sema_check_expr_rvalue(ctx, expr, expected);
    if (out_type != NULL) *out_type = info.type;
    if (!info.is_const || info.const_val.kind == OC_CONST_NONE) {
        return false;
    }
    if (out_val != NULL) *out_val = info.const_val;
    return true;
}

/* --- Constant Initializers --- */

static bool expr_is_type_member(const OcSemaCtx *ctx, const OcExpr *expr) {
    if (expr == NULL || expr->kind != OC_EXPR_FIELD) return false;
    const OcSymbol *ts = oc_sema_expr_symbol(ctx->env->res, expr->as.field.target);
    return ts != NULL && ts->kind == OC_SYM_TYPE;
}

/* Finds the first subexpression of a checked initializer that is not a compile-time constant.
 * Folded scalars are constant. Beyond those, constants may combine constants with operations
 * that can never panic, so that every use of the constant yields the same value. */
static const OcExpr *find_non_constant(const OcSemaCtx *ctx, const OcExpr *expr) {
    if (expr == NULL) return NULL;
    const OcExprRes *er = oc_sema_expr_res(ctx->env->res, expr);
    if (er != NULL && er->is_folded) return NULL;
    const OcType *ty = oc_sema_expr_type(ctx->env->res, expr);
    if (ty == NULL || oc_type_is_error(ty)) return NULL; /* already reported */

    switch (expr->kind) {
        case OC_EXPR_INT_LIT:
        case OC_EXPR_FLOAT_LIT:
        case OC_EXPR_CHAR_LIT:
        case OC_EXPR_STRING_LIT:
        case OC_EXPR_BOOL_LIT:
        case OC_EXPR_NULL_LIT:
        case OC_EXPR_SIZEOF:
        case OC_EXPR_ALIGNOF:
        case OC_EXPR_COMPTIME:
            return NULL; /* constant, or its evaluation error is already reported */

        case OC_EXPR_BUILTIN:
            return oc_str_eq_cstr(expr->as.builtin.name.name, "panic") ? expr : NULL;

        case OC_EXPR_ARRAY_REPEAT:
            return find_non_constant(ctx, expr->as.array_repeat.value);

        case OC_EXPR_GROUP:
            return find_non_constant(ctx, expr->as.group.inner);

        case OC_EXPR_IDENT: {
            const OcSymbol *sym = oc_sema_expr_symbol(ctx->env->res, expr);
            if (sym != NULL && (sym->kind == OC_SYM_CONST || sym->kind == OC_SYM_FN)) return NULL;
            return expr;
        }

        case OC_EXPR_FIELD: {
            const OcSymbol *sym = oc_sema_expr_symbol(ctx->env->res, expr);
            if (sym != NULL && (sym->kind == OC_SYM_CONST || sym->kind == OC_SYM_FN)) return NULL;
            if (expr_is_type_member(ctx, expr)) return NULL; /* Enum.Variant / ErrorSet.Variant */
            /* Field of a constant aggregate */
            const OcType *tty = oc_sema_expr_type(ctx->env->res, expr->as.field.target);
            if (tty != NULL && (tty->kind == OC_TY_STRUCT || tty->kind == OC_TY_SLICE ||
                                tty->kind == OC_TY_ARRAY || tty->kind == OC_TY_STR)) {
                return find_non_constant(ctx, expr->as.field.target);
            }
            return expr;
        }

        case OC_EXPR_INDEX: {
            /* Element of a constant array at a constant index (checked against the length when
             * the index was folded, so the read can't panic) */
            const OcType *tty = oc_sema_expr_type(ctx->env->res, expr->as.index.target);
            const OcExprRes *idx_r = oc_sema_expr_res(ctx->env->res, expr->as.index.index);
            if (tty != NULL && tty->kind == OC_TY_ARRAY && idx_r != NULL && idx_r->is_folded) {
                return find_non_constant(ctx, expr->as.index.target);
            }
            return expr;
        }

        case OC_EXPR_TUPLE:
        case OC_EXPR_ARRAY_LIT:
            for (size_t i = 0; i < expr->as.array_lit.elem_count; i++) {
                const OcExpr *bad = find_non_constant(ctx, expr->as.array_lit.elems[i]);
                if (bad != NULL) return bad;
            }
            return NULL;

        case OC_EXPR_STRUCT_LIT:
            for (size_t i = 0; i < expr->as.struct_lit.field_count; i++) {
                const OcExpr *bad = find_non_constant(ctx, expr->as.struct_lit.fields[i].value);
                if (bad != NULL) return bad;
            }
            return NULL;

        case OC_EXPR_CALL:
            /* Only enum variant construction: Enum.Variant(payload...) */
            if (!expr_is_type_member(ctx, expr->as.call.callee)) return expr;
            for (size_t i = 0; i < expr->as.call.arg_count; i++) {
                const OcExpr *bad = find_non_constant(ctx, expr->as.call.args[i]);
                if (bad != NULL) return bad;
            }
            return NULL;

        case OC_EXPR_CAST:
            return find_non_constant(ctx, expr->as.cast_expr.expr);

        case OC_EXPR_ORELSE: {
            const OcExpr *bad = find_non_constant(ctx, expr->as.orelse_expr.lhs);
            return bad != NULL ? bad : find_non_constant(ctx, expr->as.orelse_expr.fallback);
        }

        case OC_EXPR_UNARY: {
            OcUnaryOp op = expr->as.unary.op;
            bool never_panics = op == OC_UNARY_POS || op == OC_UNARY_BIT_NOT || op == OC_UNARY_LOG_NOT ||
                                (op == OC_UNARY_NEG && oc_type_is_float(ty));
            return never_panics ? find_non_constant(ctx, expr->as.unary.operand) : expr;
        }

        case OC_EXPR_BINARY: {
            OcBinaryOp op = expr->as.binary.op;
            const OcType *lt = oc_sema_expr_type(ctx->env->res, expr->as.binary.lhs);
            /* `==` / `<` through an `Eq` / `Ord` impl, or on strings, would run code */
            if (oc_sema_op_call(ctx->env->res, expr) != NULL) return expr;
            if (op >= OC_BIN_EQ && op <= OC_BIN_GE && lt != NULL && !oc_type_is_int(lt) &&
                !oc_type_is_float(lt) && lt->kind != OC_TY_BOOL && lt->kind != OC_TY_UNTYPED_INT &&
                lt->kind != OC_TY_UNTYPED_FLOAT && lt->kind != OC_TY_ERROR_SET &&
                !(lt->kind == OC_TY_ENUM && !lt->as.enum_info->has_payloads)) {
                return expr;
            }
            bool float_arith = lt != NULL && oc_type_is_float(lt) &&
                               (op == OC_BIN_ADD || op == OC_BIN_SUB || op == OC_BIN_MUL || op == OC_BIN_DIV);
            bool never_panics = float_arith ||
                                op == OC_BIN_WRAP_ADD || op == OC_BIN_WRAP_SUB || op == OC_BIN_WRAP_MUL ||
                                op == OC_BIN_BIT_AND || op == OC_BIN_BIT_XOR || op == OC_BIN_BIT_OR ||
                                op == OC_BIN_EQ || op == OC_BIN_NEQ || op == OC_BIN_LT || op == OC_BIN_LE ||
                                op == OC_BIN_GT || op == OC_BIN_GE ||
                                op == OC_BIN_LOG_AND || op == OC_BIN_LOG_OR;
            if (!never_panics) return expr;
            const OcExpr *bad = find_non_constant(ctx, expr->as.binary.lhs);
            return bad != NULL ? bad : find_non_constant(ctx, expr->as.binary.rhs);
        }

        default:
            return expr;
    }
}

bool oc_sema_check_field_default_const(OcSemaCtx *ctx, const OcExpr *init, OcStr name) {
    const OcExpr *bad = find_non_constant(ctx, init);
    if (bad == NULL) return true;
    oc_sema_error(ctx, bad->span,
                  "the default of field '" OC_STR_FMT "' is not a compile-time constant",
                  OC_STR_ARG(name));
    oc_sema_note(ctx, bad->span, "field defaults are constants: literals, constants, and "
                                 "array / struct literals built from them");
    return false;
}

bool oc_sema_const_val_fits(const OcType *ty, OcConstVal val) {
    if (ty == NULL) return false;
    switch (val.kind) {
        case OC_CONST_INT: return oc_type_is_int(ty) || ty->kind == OC_TY_UNTYPED_INT;
        case OC_CONST_BOOL: return ty->kind == OC_TY_BOOL;
        case OC_CONST_STR: return ty->kind == OC_TY_STR;
        case OC_CONST_NONE: break;
    }
    return false;
}

bool oc_sema_check_const_initializer(OcSemaCtx *ctx, const OcExpr *init, OcStr name) {
    return oc_sema_check_static_initializer(ctx, init, name, false);
}

bool oc_sema_check_static_initializer(OcSemaCtx *ctx, const OcExpr *init, OcStr name, bool is_global_var) {
    const OcExpr *bad = find_non_constant(ctx, init);
    if (bad == NULL) return true;
    oc_sema_error(ctx, bad->span,
                  "initializer of %s '" OC_STR_FMT "' is not a compile-time constant",
                  is_global_var ? "global variable" : "constant", OC_STR_ARG(name));
    if (is_global_var) {
        oc_sema_note(ctx, bad->span,
                     "globals are laid out before the program starts; initialize it with a constant "
                     "and assign the computed value at run time (for example at the start of 'main')");
        return false;
    }
    if (bad->kind == OC_EXPR_CALL) {
        oc_sema_note(ctx, bad->span,
                     "function calls run at run time; write 'comptime' before the call to evaluate it "
                     "at compile time, or use 'let' for a value computed at run time");
    } else if (bad->kind == OC_EXPR_BINARY || bad->kind == OC_EXPR_UNARY) {
        oc_sema_note(ctx, bad->span,
                     "checked integer arithmetic in a constant must have constant operands, so that "
                     "it can be evaluated (and overflow reported) at compile time");
    } else {
        oc_sema_note(ctx, bad->span, "use 'let' for a value computed at run time");
    }
    return false;
}
