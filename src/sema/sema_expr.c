#include "sema/sema_internal.h"
#include "sema/comptime.h"

#include <inttypes.h>
#include <limits.h>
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
    if (t == NULL) return ctx->res->types.ty_error;
    if (t->kind == OC_TY_UNTYPED_INT) return ctx->res->types.ty_i32;
    if (t->kind == OC_TY_UNTYPED_FLOAT) return ctx->res->types.ty_f64;
    return t;
}

/* Unwraps ?T or T ! E to obtain an inner numeric expected type for literal adaptation. */
static OcType *unwrap_expected_for_literal(OcType *expected) {
    if (expected == NULL) return NULL;
    if (expected->kind == OC_TY_OPTIONAL) {
        return unwrap_expected_for_literal(expected->as.optional.inner);
    }
    if (expected->kind == OC_TY_ERROR_UNION) {
        return unwrap_expected_for_literal(expected->as.error_union.ok_type);
    }
    return expected;
}

static OcExprInfo make_expr_info(OcType *type) {
    OcExprInfo info;
    memset(&info, 0, sizeof(info));
    info.type = type;
    return info;
}

static void record_expr_result(OcSemaCtx *ctx, const OcExpr *expr, const OcExprInfo *info) {
    if (expr == NULL) return;
    oc_ptrmap_put(&ctx->res->expr_types, &ctx->res->arena, expr, info->type);
    if (info->sym != NULL) {
        oc_ptrmap_put(&ctx->res->expr_symbols, &ctx->res->arena, expr, info->sym);
    }
    if (info->is_const && info->const_val.kind != OC_CONST_NONE) {
        oc_ptrmap_put(&ctx->res->expr_folded, &ctx->res->arena, expr, info->type);
    }
}

/* `a == b` / `a < b` on two values of a type the operator is not defined for */
static void report_operator_not_defined(OcSemaCtx *ctx, OcSpan span, const char *op, const OcType *ty) {
    const char *ty_s = oc_type_to_cstr(&ctx->res->arena, ty);
    switch (ty->kind) {
        case OC_TY_STRUCT:
            oc_sema_error(ctx, span, "operator '%s' is not defined for struct '%s'", op, ty_s);
            oc_sema_note(ctx, span, "implement '%s' for '%s' (for example with '@derive(%s)'), "
                         "or compare the fields you care about individually",
                         op[0] == '=' || op[0] == '!' ? "Eq" : "Ord", ty_s,
                         op[0] == '=' || op[0] == '!' ? "Eq" : "Eq, Ord");
            break;
        case OC_TY_ENUM:
            oc_sema_error(ctx, span, "operator '%s' is not defined for enum '%s'%s", op, ty_s,
                          ty->as.enum_info->has_payloads ? ", which has variants with payloads" : "");
            if (ty->as.enum_info->has_payloads) {
                oc_sema_note(ctx, span, "use 'match' to compare variants and their payloads, "
                             "or implement '%s' for '%s'",
                             op[0] == '=' || op[0] == '!' ? "Eq" : "Ord", ty_s);
            }
            break;
        case OC_TY_ARRAY:
        case OC_TY_SLICE:
            oc_sema_error(ctx, span, "operator '%s' is not defined for '%s'", op, ty_s);
            oc_sema_note(ctx, span, "compare the elements in a loop (for byte slices, 'mem.eq_bytes')");
            break;
        default:
            oc_sema_error(ctx, span, "operator '%s' is not defined for type '%s'", op, ty_s);
            break;
    }
}

/* Checks that an untyped integer constant fits `target_type` and reports overflow if not. */
static bool check_int_const_range(OcSemaCtx *ctx, OcSpan span, const OcConstVal *cv,
                                  const OcType *target) {
    if (cv == NULL || cv->kind != OC_CONST_INT || !oc_type_is_concrete_int(target)) {
        return true;
    }
    if (oc_int_type_fits_u64(target, cv->u64_val, cv->is_negative)) {
        return true;
    }
    const char *ts = oc_type_to_cstr(&ctx->res->arena, target);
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
    OcType *lit_target = unwrap_expected_for_literal(expected);
    if (info->type->kind == OC_TY_UNTYPED_INT && info->is_const &&
        lit_target != NULL && oc_type_is_concrete_int(lit_target)) {
        if (!check_int_const_range(ctx, span, &info->const_val, lit_target)) {
            return false;
        }
        info->type = lit_target;
        record_expr_result(ctx, expr, info);
    } else if (info->type->kind == OC_TY_UNTYPED_FLOAT &&
               lit_target != NULL && oc_type_is_float(lit_target)) {
        info->type = lit_target;
        record_expr_result(ctx, expr, info);
    } else if (info->type->kind == OC_TY_NULL && expected->kind == OC_TY_OPTIONAL) {
        info->type = expected;
        record_expr_result(ctx, expr, info);
    }

    /* Array [N]T -> slice []T / []mut T mutability, borrowing & escape origin */
    if (expected->kind == OC_TY_SLICE && info->type->kind == OC_TY_ARRAY) {
        if (expected->as.ptr.is_mut) {
            if (!info->is_lvalue || !info->is_mut_lvalue) {
                oc_sema_error(ctx, span,
                              "cannot pass immutable array as mutable slice '%s'",
                              oc_type_to_cstr(&ctx->res->arena, expected));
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
        if (info->lvalue_root != NULL && !info->lvalue_through_deref &&
            info->lvalue_root->local_id != UINT32_MAX) {
            oc_sema_check_borrow(ctx, info->lvalue_root, info->has_lvalue_field,
                                 info->lvalue_field, expected->as.ptr.is_mut, span);
            info->origin = (OcRefOrigin){
                .is_local = true,
                .scope_depth = info->lvalue_root->scope_depth,
                .local = info->lvalue_root,
                .field_name = info->lvalue_field,
                .has_field = info->has_lvalue_field
            };
        } else if (!info->is_lvalue) {
            /* An array rvalue or constant is copied into a function-lifetime temporary */
            info->origin.is_temp = true;
            info->origin.temp_span = span;
        }
    }

    return true;
}

/* --- Typo Suggestion Helpers --- */

static void report_unknown_struct_field(OcSemaCtx *ctx, OcSpan span,
                                        const OcStructInfo *si, OcStr field_name) {
    OcStr *names = NULL;
    if (si->field_count > 0) {
        names = OC_ARENA_NEW_ARRAY(&ctx->res->arena, OcStr, si->field_count);
        for (size_t i = 0; i < si->field_count; i++) {
            names[i] = si->fields[i].name;
        }
    }
    OcStr sug = oc_find_closest_name(field_name, names, si->field_count);
    if (sug.len > 0) {
        oc_sema_error(ctx, span,
                      "struct '" OC_STR_FMT "' has no field '" OC_STR_FMT "'; did you mean '" OC_STR_FMT "'?",
                      OC_STR_ARG(si->name), OC_STR_ARG(field_name), OC_STR_ARG(sug));
    } else {
        oc_sema_error(ctx, span,
                      "struct '" OC_STR_FMT "' has no field '" OC_STR_FMT "'",
                      OC_STR_ARG(si->name), OC_STR_ARG(field_name));
    }
}

static void report_unknown_struct_method(OcSemaCtx *ctx, OcSpan span,
                                         const OcStructInfo *si, OcStr method_name) {
    OcStr *names = NULL;
    if (si->method_count > 0) {
        names = OC_ARENA_NEW_ARRAY(&ctx->res->arena, OcStr, si->method_count);
        for (size_t i = 0; i < si->method_count; i++) {
            names[i] = si->methods[i].name;
        }
    }
    OcStr sug = oc_find_closest_name(method_name, names, si->method_count);
    if (sug.len > 0) {
        oc_sema_error(ctx, span,
                      "type '" OC_STR_FMT "' has no method '" OC_STR_FMT "'; did you mean '" OC_STR_FMT "'?",
                      OC_STR_ARG(si->name), OC_STR_ARG(method_name), OC_STR_ARG(sug));
    } else {
        oc_sema_error(ctx, span,
                      "type '" OC_STR_FMT "' has no method '" OC_STR_FMT "'",
                      OC_STR_ARG(si->name), OC_STR_ARG(method_name));
    }
}

static void report_unknown_enum_variant(OcSemaCtx *ctx, OcSpan span,
                                        const OcEnumInfo *ei, OcStr vname) {
    OcStr *names = NULL;
    if (ei->variant_count > 0) {
        names = OC_ARENA_NEW_ARRAY(&ctx->res->arena, OcStr, ei->variant_count);
        for (size_t i = 0; i < ei->variant_count; i++) {
            names[i] = ei->variants[i].name;
        }
    }
    OcStr sug = oc_find_closest_name(vname, names, ei->variant_count);
    if (sug.len > 0) {
        oc_sema_error(ctx, span,
                      "enum '" OC_STR_FMT "' has no variant '" OC_STR_FMT "'; did you mean '" OC_STR_FMT "'?",
                      OC_STR_ARG(ei->name), OC_STR_ARG(vname), OC_STR_ARG(sug));
    } else {
        oc_sema_error(ctx, span,
                      "enum '" OC_STR_FMT "' has no variant '" OC_STR_FMT "'",
                      OC_STR_ARG(ei->name), OC_STR_ARG(vname));
    }
}

static void report_unknown_error_variant(OcSemaCtx *ctx, OcSpan span,
                                         const OcErrorSetInfo *ei, OcStr vname) {
    OcStr *names = NULL;
    if (ei->variant_count > 0) {
        names = OC_ARENA_NEW_ARRAY(&ctx->res->arena, OcStr, ei->variant_count);
        for (size_t i = 0; i < ei->variant_count; i++) {
            names[i] = ei->variants[i].name;
        }
    }
    OcStr sug = oc_find_closest_name(vname, names, ei->variant_count);
    if (sug.len > 0) {
        oc_sema_error(ctx, span,
                      "error set '" OC_STR_FMT "' has no variant '" OC_STR_FMT "'; did you mean '" OC_STR_FMT "'?",
                      OC_STR_ARG(ei->name), OC_STR_ARG(vname), OC_STR_ARG(sug));
    } else {
        oc_sema_error(ctx, span,
                      "error set '" OC_STR_FMT "' has no variant '" OC_STR_FMT "'",
                      OC_STR_ARG(ei->name), OC_STR_ARG(vname));
    }
}

/* --- Call-Site Argument Aliasing Tracker --- */

typedef struct {
    uint32_t root_id;
    bool has_field;
    OcStr field;
    bool is_mut;
    OcSpan span;
    OcStr root_name;
} OcCallArgBorrow;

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

static void check_call_arg_aliasing(OcSemaCtx *ctx, const OcCallArgBorrow *borrows, size_t count) {
    if (ctx->unsafe_depth > 0u || count < 2u) return;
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

typedef struct {
    OcCallArgBorrow *items;
    size_t count;
    size_t cap;
} OcCallBorrowList;

static void call_borrow_push(OcSemaCtx *ctx, OcCallBorrowList *list, OcCallArgBorrow b) {
    if (list->count >= list->cap) {
        size_t nc = list->cap == 0 ? 8u : list->cap * 2u;
        OcCallArgBorrow *next = OC_ARENA_NEW_ARRAY(&ctx->res->arena, OcCallArgBorrow, nc);
        OC_ASSERT(next != NULL);
        if (list->count > 0) memcpy(next, list->items, list->count * sizeof(OcCallArgBorrow));
        list->items = next;
        list->cap = nc;
    }
    list->items[list->count++] = b;
}

/* Records what an argument borrows: for the same-call aliasing check (`buf.push_str(buf.as_str())`)
 * and, through `*result_loans`, for the call's result, which may hold any of those references. */
static void record_arg_borrow_if_any(OcSemaCtx *ctx, const OcExprInfo *arg_info, const OcType *param_ty,
                                     OcSpan arg_span, OcCallBorrowList *borrows,
                                     const OcLoan **result_loans) {
    if (param_ty == NULL) return;
    const OcLoan *loans = oc_value_loans(ctx, arg_info->origin, param_ty, arg_span);
    *result_loans = oc_loans_merge(ctx, *result_loans, loans);
    for (const OcLoan *l = arg_info->origin.loans; l != NULL; l = l->next) {
        if (oc_type_can_hold_ref(param_ty) && l->root_id < ctx->local_count && ctx->locals[l->root_id] != NULL) {
            call_borrow_push(ctx, borrows, (OcCallArgBorrow){
                .root_id = l->root_id,
                .has_field = l->has_field,
                .field = l->field,
                .is_mut = l->is_mut,
                .span = arg_span,
                .root_name = ctx->locals[l->root_id]->name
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
        call_borrow_push(ctx, borrows, (OcCallArgBorrow){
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
        call_borrow_push(ctx, borrows, (OcCallArgBorrow){
            .root_id = arg_info->sym->local_id,
            .has_field = false,
            .field = OC_STR_LIT(""),
            .is_mut = param_is_mut_ref,
            .span = arg_span,
            .root_name = arg_info->sym->name
        });
    }
}

/* Struct members without `pub` are visible only inside the struct's own module: the
 * module controls its invariants (e.g. a vector's length can't be set from outside). */
static bool struct_member_visible(const OcSemaCtx *ctx, const OcStructInfo *si, bool is_pub) {
    return is_pub || oc_str_eq(si->module_prefix, ctx->cur_module_prefix);
}

static OcExprInfo call_result_info(OcType *ret, const OcLoan *arg_loans) {
    OcExprInfo res = make_expr_info(ret);
    if (oc_type_can_hold_ref(ret)) res.origin.loans = arg_loans;
    return res;
}

/* --- Core Expression Checking --- */

static OcExprInfo check_expr_impl(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected,
                                  bool check_init);

static const OcExpr *unwrap_group(const OcExpr *e) {
    while (e != NULL && e->kind == OC_EXPR_GROUP) {
        e = e->as.group.inner;
    }
    return e;
}

static bool is_untyped_literal_type(const OcType *t) {
    return t != NULL && (t->kind == OC_TY_UNTYPED_INT ||
                         t->kind == OC_TY_UNTYPED_FLOAT ||
                         t->kind == OC_TY_NULL);
}

static void check_inferred_call_args(OcSemaCtx *ctx, const OcExpr *expr, const OcType *fty,
                                     const char *arg_ctx, OcExprInfo *arg_infos,
                                     const bool *arg_checked,
                                     OcCallBorrowList *call_borrows, const OcLoan **arg_loans) {
    size_t argc = expr->as.call.arg_count;
    size_t pc = fty->as.fn_type.param_count;
    for (size_t i = 0; i < argc; i++) {
        OcType *pt = i < pc ? fty->as.fn_type.params[i] : NULL;
        OcExprInfo ai;
        if (arg_checked != NULL && arg_checked[i] &&
            !(pt != NULL && is_untyped_literal_type(arg_infos[i].type))) {
            ai = arg_infos[i];
        } else {
            ai = oc_sema_check_expr_rvalue(ctx, expr->as.call.args[i], pt);
        }
        if (pt != NULL) {
            oc_sema_check_coerce(ctx, expr->as.call.args[i], &ai, pt, arg_ctx);
            record_arg_borrow_if_any(ctx, &ai, pt, expr->as.call.args[i]->span, call_borrows, arg_loans);
        }
    }
}

/* Shared helper for both `target.method(...)` and `target.method[T](...)` calls. */
static bool try_check_struct_method_call(OcSemaCtx *ctx, const OcExpr *expr,
                                         const OcExpr *callee,
                                         const OcExpr *target, OcIdent member,
                                         const OcGenericArg *explicit_gargs, size_t explicit_garg_count,
                                         OcCallBorrowList *call_borrows, const OcLoan **arg_loans,
                                         OcExprInfo *out_res) {
    OcTypeTable *tt = &ctx->res->types;
    size_t argc = expr->as.call.arg_count;
    bool has_explicit_gargs = (explicit_gargs != NULL && explicit_garg_count > 0);

    OcExprInfo tinfo = check_expr_impl(ctx, target, NULL, true);
    if (oc_type_is_error(tinfo.type)) {
        if (!has_explicit_gargs) {
            *out_res = make_expr_info(tt->ty_error);
            return true;
        }
        return false;
    }

    /* Static method on a struct type: `S.make[T](...)` or `S.new(...)` */
    if (tinfo.sym != NULL && tinfo.sym->kind == OC_SYM_TYPE && tinfo.type->kind == OC_TY_STRUCT) {
        const OcStructInfo *si = tinfo.type->as.struct_info;
        const OcMethodInfo *m = oc_struct_find_method(si, member.name);
        if (m == NULL) {
            if (has_explicit_gargs) return false;
            report_unknown_struct_method(ctx, member.span, si, member.name);
            *out_res = make_expr_info(tt->ty_error);
            return true;
        }
        if (!struct_member_visible(ctx, si, m->is_pub)) {
            oc_sema_error(ctx, member.span,
                          "method '" OC_STR_FMT "' of struct '" OC_STR_FMT "' is private to its module",
                          OC_STR_ARG(member.name), OC_STR_ARG(si->name));
        }
        if (m->self_kind != OC_SELF_NONE) {
            oc_sema_error(ctx, expr->span,
                          "method '" OC_STR_FMT "." OC_STR_FMT "' requires a receiver instance",
                          OC_STR_ARG(si->name), OC_STR_ARG(m->name));
            *out_res = make_expr_info(tt->ty_error);
            return true;
        }

        const OcType *fty = NULL;
        OcExprInfo *arg_infos = NULL;
        bool *arg_checked = NULL;
        if (m->is_generic) {
            OcSymbol *inst_sym = NULL;
            if (has_explicit_gargs) {
                inst_sym = oc_sema_instantiate_method_explicit(ctx, si, m,
                                                               explicit_gargs, explicit_garg_count,
                                                               callee->span);
            } else {
                if (argc > 0) {
                    arg_infos = (OcExprInfo *)calloc(argc, sizeof(OcExprInfo));
                    arg_checked = (bool *)calloc(argc, sizeof(bool));
                    OC_ASSERT(arg_infos != NULL && arg_checked != NULL);
                }
                inst_sym = oc_sema_instantiate_method_inferred(ctx, si, m, expr, arg_infos, arg_checked);
            }
            if (inst_sym == NULL || inst_sym->type == NULL || inst_sym->type->kind != OC_TY_FN) {
                free(arg_infos);
                free(arg_checked);
                *out_res = make_expr_info(tt->ty_error);
                return true;
            }
            oc_ptrmap_put(&ctx->res->expr_symbols, &ctx->res->arena, callee, inst_sym);
            oc_ptrmap_put(&ctx->res->expr_types, &ctx->res->arena, callee, inst_sym->type);
            fty = inst_sym->type;
        } else {
            if (has_explicit_gargs) {
                oc_sema_error(ctx, callee->span,
                              "method '" OC_STR_FMT "." OC_STR_FMT "' is not generic and does not accept type arguments",
                              OC_STR_ARG(si->name), OC_STR_ARG(m->name));
                *out_res = make_expr_info(tt->ty_error);
                return true;
            }
            oc_sema_ensure_inst_method_checked(ctx, si, m, expr->span);
            fty = m->fn_type;
        }

        size_t pc = fty->as.fn_type.param_count;
        if (argc != pc) {
            oc_sema_error(ctx, expr->span,
                          "function '" OC_STR_FMT "." OC_STR_FMT "' expects %zu argument%s, got %zu",
                          OC_STR_ARG(si->name), OC_STR_ARG(m->name),
                          pc, pc == 1u ? "" : "s", argc);
        }
        check_inferred_call_args(ctx, expr, fty, "function argument", arg_infos, arg_checked,
                                 call_borrows, arg_loans);
        free(arg_infos);
        free(arg_checked);

        check_call_arg_aliasing(ctx, call_borrows->items, call_borrows->count);
        OcType *ret = fty->as.fn_type.ret_type;
        if (ret->kind == OC_TY_NORETURN) ctx->flow.terminated = true;
        *out_res = call_result_info(ret, *arg_loans);
        return true;
    }

    /* Instance method call on Struct, *Struct, or *mut Struct */
    OcType *recv_ty = tinfo.type;
    bool recv_mut = tinfo.is_lvalue && tinfo.is_mut_lvalue;
    bool auto_deref = false;
    bool is_dyn = false;
    if (recv_ty->kind == OC_TY_PTR || recv_ty->kind == OC_TY_DYN_PTR) {
        is_dyn = (recv_ty->kind == OC_TY_DYN_PTR);
        auto_deref = true;
        recv_mut = recv_ty->as.ptr.is_mut;
        recv_ty = recv_ty->as.ptr.elem;
    }

    /* Inherent methods first, then methods of the type's interface impls (or, through `*dyn`,
     * of the interface itself) */
    const OcStructInfo *si = recv_ty->kind == OC_TY_STRUCT ? recv_ty->as.struct_info : NULL;
    const OcMethodInfo *m = si != NULL ? oc_struct_find_method(si, member.name) : NULL;
    OcImplInfo *impl = NULL;
    uint32_t vt_index = 0;
    if (m == NULL) {
        if (is_dyn) {
            const OcInterfaceInfo *iface = recv_ty->as.iface_info;
            for (size_t i = 0; i < iface->dyn_method_count; i++) {
                if (oc_str_eq(iface->dyn_methods[i].name, member.name)) {
                    m = &iface->dyn_methods[i];
                    vt_index = (uint32_t)i;
                }
            }
            if (m == NULL) {
                oc_sema_error(ctx, member.span,
                              "interface '" OC_STR_FMT "' has no method '" OC_STR_FMT "'",
                              OC_STR_ARG(iface->name), OC_STR_ARG(member.name));
                *out_res = make_expr_info(tt->ty_error);
                return true;
            }
        } else if (has_explicit_gargs ||
                   !oc_sema_find_impl_method(ctx, recv_ty, member.name, member.span, &impl, &m)) {
            /* Might be a field (e.g. `s.arr[0](x)` or fn-ptr field `s.cb(x)`): let caller fall through */
            return false;
        }
    }
    bool via_iface = is_dyn || impl != NULL;
    OcStr owner_name = si != NULL ? si->name : oc_str_from_cstr(oc_type_to_cstr(&ctx->res->arena, recv_ty));
    if (has_explicit_gargs && !m->is_generic) {
        oc_sema_error(ctx, callee->span,
                      "method '" OC_STR_FMT "." OC_STR_FMT "' is not generic and does not accept type arguments",
                      OC_STR_ARG(owner_name), OC_STR_ARG(m->name));
        *out_res = make_expr_info(tt->ty_error);
        return true;
    }

    if (!via_iface && !struct_member_visible(ctx, si, m->is_pub)) {
        oc_sema_error(ctx, member.span,
                      "method '" OC_STR_FMT "' of struct '" OC_STR_FMT "' is private to its module",
                      OC_STR_ARG(member.name), OC_STR_ARG(si->name));
    }
    const OcExpr *target_u = unwrap_group(target);
    if (m->self_kind == OC_SELF_NONE) {
        oc_sema_error(ctx, expr->span,
                      "'" OC_STR_FMT "." OC_STR_FMT "' is a static function; call it as '" OC_STR_FMT "." OC_STR_FMT "(...)'",
                      OC_STR_ARG(owner_name), OC_STR_ARG(m->name),
                      OC_STR_ARG(owner_name), OC_STR_ARG(m->name));
    } else if (m->self_kind == OC_SELF_TAKE) {
        if (auto_deref) {
            oc_sema_error(ctx, expr->span,
                          "cannot call consuming method '" OC_STR_FMT "' through pointer '%s'",
                          OC_STR_ARG(m->name),
                          oc_type_to_cstr(&ctx->res->arena, tinfo.type));
        } else {
            if (target_u != NULL && target_u->kind == OC_EXPR_SELF) {
                (void)oc_sema_check_self_no_moved_fields(ctx, target->span);
            }
            oc_sema_consume_value(ctx, target, &tinfo);
        }
    } else if (m->self_kind == OC_SELF_MUT_REF && !recv_mut) {
        if (auto_deref) {
            const char *pfx = is_dyn ? "dyn " : "";
            oc_sema_error(ctx, expr->span,
                          "cannot call mutable method '" OC_STR_FMT "' through immutable pointer '*%s%s'; "
                          "use '*mut %s%s'",
                          OC_STR_ARG(m->name), pfx,
                          oc_type_to_cstr(&ctx->res->arena, recv_ty), pfx,
                          oc_type_to_cstr(&ctx->res->arena, recv_ty));
        } else if (tinfo.lvalue_root != NULL && tinfo.lvalue_root->is_self) {
            oc_sema_error(ctx, expr->span,
                          "cannot call mutable method '" OC_STR_FMT "' on immutable 'self'; "
                          "use 'mut self' in method signature",
                          OC_STR_ARG(m->name));
        } else if (tinfo.lvalue_root != NULL) {
            oc_sema_error(ctx, expr->span,
                          "cannot call mutable method '" OC_STR_FMT "' on immutable variable '" OC_STR_FMT "'",
                          OC_STR_ARG(m->name), OC_STR_ARG(tinfo.lvalue_root->name));
            if (!tinfo.lvalue_root->is_param) {
                oc_sema_note(ctx, tinfo.lvalue_root->span,
                             "help: declare '" OC_STR_FMT "' as mutable with 'var " OC_STR_FMT " ...'",
                             OC_STR_ARG(tinfo.lvalue_root->name),
                             OC_STR_ARG(tinfo.lvalue_root->name));
            }
        } else {
            oc_sema_error(ctx, expr->span,
                          "cannot call mutable method '" OC_STR_FMT "' on an immutable value",
                          OC_STR_ARG(m->name));
        }
    } else if (m->self_kind == OC_SELF_MUT_REF) {
        if (target_u != NULL && target_u->kind == OC_EXPR_SELF) {
            (void)oc_sema_check_self_no_moved_fields(ctx, target->span);
        }
        if (!auto_deref && tinfo.lvalue_root != NULL && tinfo.lvalue_root->local_id != UINT32_MAX) {
            oc_sema_check_borrow(ctx, tinfo.lvalue_root, tinfo.has_lvalue_field,
                                 tinfo.lvalue_field, true, target->span);
            call_borrow_push(ctx, call_borrows, (OcCallArgBorrow){
                .root_id = tinfo.lvalue_root->local_id,
                .has_field = tinfo.has_lvalue_field,
                .field = tinfo.lvalue_field,
                .is_mut = true,
                .span = target->span,
                .root_name = tinfo.lvalue_root->name
            });
        }
    } else if (m->self_kind == OC_SELF_REF) {
        if (!auto_deref && !tinfo.is_lvalue && oc_type_is_owning(recv_ty)) {
            oc_sema_error(ctx, target->span,
                          "cannot borrow temporary owning value of type '%s' without binding it; the temporary would be leaked",
                          oc_type_to_cstr(&ctx->res->arena, recv_ty));
        }
        if (target_u != NULL && target_u->kind == OC_EXPR_SELF) {
            (void)oc_sema_check_self_no_moved_fields(ctx, target->span);
        }
        if (!auto_deref && tinfo.lvalue_root != NULL && tinfo.lvalue_root->local_id != UINT32_MAX) {
            oc_sema_check_borrow(ctx, tinfo.lvalue_root, tinfo.has_lvalue_field,
                                 tinfo.lvalue_field, false, target->span);
            call_borrow_push(ctx, call_borrows, (OcCallArgBorrow){
                .root_id = tinfo.lvalue_root->local_id,
                .has_field = tinfo.has_lvalue_field,
                .field = tinfo.lvalue_field,
                .is_mut = false,
                .span = target->span,
                .root_name = tinfo.lvalue_root->name
            });
        }
    }

    const OcType *fty = NULL;
    OcExprInfo *arg_infos = NULL;
    bool *arg_checked = NULL;
    if (m->is_generic) {
        OcSymbol *inst_sym = NULL;
        if (has_explicit_gargs) {
            inst_sym = oc_sema_instantiate_method_explicit(ctx, si, m,
                                                           explicit_gargs, explicit_garg_count,
                                                           callee->span);
        } else {
            if (argc > 0) {
                arg_infos = (OcExprInfo *)calloc(argc, sizeof(OcExprInfo));
                arg_checked = (bool *)calloc(argc, sizeof(bool));
                OC_ASSERT(arg_infos != NULL && arg_checked != NULL);
            }
            inst_sym = oc_sema_instantiate_method_inferred(ctx, si, m, expr, arg_infos, arg_checked);
        }
        if (inst_sym == NULL || inst_sym->type == NULL || inst_sym->type->kind != OC_TY_FN) {
            free(arg_infos);
            free(arg_checked);
            *out_res = make_expr_info(tt->ty_error);
            return true;
        }
        oc_ptrmap_put(&ctx->res->expr_symbols, &ctx->res->arena, callee, inst_sym);
        oc_ptrmap_put(&ctx->res->expr_types, &ctx->res->arena, callee, inst_sym->type);
        fty = inst_sym->type;
    } else if (via_iface) {
        fty = m->fn_type;
        OcMethodCall *mc = OC_ARENA_NEW(&ctx->res->arena, OcMethodCall);
        OC_ASSERT(mc != NULL);
        if (impl != NULL) {
            oc_sema_use_impl_method(ctx, impl, m, expr->span);
            oc_sema_fill_method_call(ctx, mc, impl, m);
        } else {
            memset(mc, 0, sizeof(*mc));
            mc->kind = OC_MCALL_DYN;
            mc->self_kind = m->self_kind;
            mc->fn_type = m->fn_type;
            mc->self_type = recv_ty;
            mc->vtable_index = vt_index;
        }
        oc_ptrmap_put(&ctx->res->method_calls, &ctx->res->arena, expr, mc);
        if (fty == NULL || fty->kind != OC_TY_FN) {
            *out_res = make_expr_info(tt->ty_error);
            return true;
        }
    } else {
        oc_sema_ensure_inst_method_checked(ctx, si, m, expr->span);
        fty = m->fn_type;
    }

    size_t pc = fty->as.fn_type.param_count;
    if (argc != pc) {
        oc_sema_error(ctx, expr->span,
                      "method '" OC_STR_FMT "' expects %zu argument%s, got %zu",
                      OC_STR_ARG(m->name), pc, pc == 1u ? "" : "s", argc);
    }
    check_inferred_call_args(ctx, expr, fty, "method argument", arg_infos, arg_checked,
                             call_borrows, arg_loans);
    free(arg_infos);
    free(arg_checked);

    check_call_arg_aliasing(ctx, call_borrows->items, call_borrows->count);
    OcType *ret = fty->as.fn_type.ret_type;
    if (ret->kind == OC_TY_NORETURN) ctx->flow.terminated = true;
    OcExprInfo mres = call_result_info(ret, *arg_loans);
    if (oc_type_can_hold_ref(ret)) {
        const OcLoan *rl = oc_value_loans(ctx, tinfo.origin, tinfo.type, target->span);
        if (m->self_kind != OC_SELF_TAKE &&
            tinfo.lvalue_root != NULL && tinfo.lvalue_root->local_id != UINT32_MAX) {
            bool mut_loan = (m->self_kind == OC_SELF_MUT_REF);
            rl = oc_loans_add(ctx, rl, tinfo.lvalue_root, mut_loan, true,
                              tinfo.has_lvalue_field, tinfo.lvalue_field, target->span);
        }
        mres.origin.loans = oc_loans_merge(ctx, mres.origin.loans, rl);
    }
    if (tinfo.lvalue_root != NULL && tinfo.lvalue_root->is_scoped_resource &&
        oc_type_can_hold_ref(ret)) {
        mres.origin = (OcRefOrigin){
            .is_local = true,
            .scope_depth = tinfo.lvalue_root->scope_depth,
            .local = tinfo.lvalue_root,
            .field_name = OC_STR_LIT(""),
            .has_field = false,
            .loans = mres.origin.loans
        };
    }
    *out_res = mres;
    return true;
}

/* `Type.f(...)` where `f` is a function of one of the type's interface impls (no receiver) */
static bool try_check_impl_static_call(OcSemaCtx *ctx, const OcExpr *expr, OcType *ty, OcIdent member,
                                       OcCallBorrowList *call_borrows, const OcLoan **arg_loans,
                                       OcExprInfo *out_res) {
    OcTypeTable *tt = &ctx->res->types;
    OcImplInfo *impl = NULL;
    const OcMethodInfo *m = NULL;
    if (!oc_sema_find_impl_method(ctx, ty, member.name, member.span, &impl, &m)) return false;
    const char *ty_s = oc_type_to_cstr(&ctx->res->arena, ty);
    if (m->self_kind != OC_SELF_NONE) {
        oc_sema_error(ctx, expr->span,
                      "method '%s." OC_STR_FMT "' requires a receiver instance", ty_s, OC_STR_ARG(m->name));
        *out_res = make_expr_info(tt->ty_error);
        return true;
    }
    if (m->fn_type == NULL || m->fn_type->kind != OC_TY_FN) {
        *out_res = make_expr_info(tt->ty_error);
        return true;
    }
    oc_sema_use_impl_method(ctx, impl, m, expr->span);
    OcMethodCall *mc = OC_ARENA_NEW(&ctx->res->arena, OcMethodCall);
    OC_ASSERT(mc != NULL);
    oc_sema_fill_method_call(ctx, mc, impl, m);
    oc_ptrmap_put(&ctx->res->method_calls, &ctx->res->arena, expr, mc);

    const OcType *fty = m->fn_type;
    size_t argc = expr->as.call.arg_count;
    size_t pc = fty->as.fn_type.param_count;
    if (argc != pc) {
        oc_sema_error(ctx, expr->span, "function '%s." OC_STR_FMT "' expects %zu argument%s, got %zu",
                      ty_s, OC_STR_ARG(m->name), pc, pc == 1u ? "" : "s", argc);
    }
    check_inferred_call_args(ctx, expr, fty, "function argument", NULL, NULL, call_borrows, arg_loans);
    check_call_arg_aliasing(ctx, call_borrows->items, call_borrows->count);
    OcType *ret = fty->as.fn_type.ret_type;
    if (ret->kind == OC_TY_NORETURN) ctx->flow.terminated = true;
    *out_res = call_result_info(ret, *arg_loans);
    return true;
}

static OcExprInfo check_call_expr_impl(OcSemaCtx *ctx, const OcExpr *expr);

/* The expected type is kept in the context while the call is checked, so that generic
   arguments the call's arguments leave open can be inferred from the result type
   (`let p: Point = make()`). Nested calls set and restore their own. */
static OcExprInfo check_call_expr(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected) {
    OcType *saved = ctx->call_expected;
    ctx->call_expected = expected;
    OcExprInfo info = check_call_expr_impl(ctx, expr);
    ctx->call_expected = saved;
    return info;
}

static OcExprInfo check_call_expr_impl(OcSemaCtx *ctx, const OcExpr *expr) {
    OcTypeTable *tt = &ctx->res->types;
    const OcExpr *callee = expr->as.call.callee;
    size_t argc = expr->as.call.arg_count;

    OcCallBorrowList call_borrows = { 0 };
    const OcLoan *arg_loans = NULL; /* what the call's result may borrow from */

    /* Explicit generic method call: `recv.method[T](args...)` or `S.make[T](args...)` */
    if (callee != NULL &&
        (callee->kind == OC_EXPR_INDEX || callee->kind == OC_EXPR_GENERIC_INST)) {
        const OcExpr *inst_target = callee->kind == OC_EXPR_INDEX
            ? callee->as.index.target
            : callee->as.generic_inst.target;
        if (inst_target != NULL && inst_target->kind == OC_EXPR_FIELD) {
            OcGenericArg single_arg;
            const OcGenericArg *gargs = NULL;
            size_t garg_count = 0;
            if (callee->kind == OC_EXPR_INDEX) {
                single_arg = (OcGenericArg){
                    .is_type = false,
                    .type_node = NULL,
                    .expr_node = callee->as.index.index,
                    .span = callee->as.index.index != NULL ? callee->as.index.index->span : callee->span
                };
                gargs = &single_arg;
                garg_count = 1u;
            } else {
                gargs = callee->as.generic_inst.args;
                garg_count = callee->as.generic_inst.arg_count;
            }
            OcExprInfo mres;
            if (try_check_struct_method_call(ctx, expr, callee,
                                             inst_target->as.field.target,
                                             inst_target->as.field.field,
                                             gargs, garg_count,
                                             &call_borrows, &arg_loans, &mres)) {
                return mres;
            }
        }
    }

    /* Special handling for `target.member(args...)` (methods, static methods, enum constructors) */
    if (callee != NULL && callee->kind == OC_EXPR_FIELD) {
        const OcExpr *target = callee->as.field.target;
        OcIdent member = callee->as.field.field;
        OcExprInfo tinfo = check_expr_impl(ctx, target, NULL, true);
        if (oc_type_is_error(tinfo.type)) {
            return make_expr_info(tt->ty_error);
        }

        /* Imported module function call: `mod.fn(args...)` */
        if (tinfo.sym != NULL && tinfo.sym->kind == OC_SYM_IMPORT && tinfo.sym->module_scope != NULL) {
            OcSymbol *msym = oc_scope_lookup_local(tinfo.sym->module_scope, member.name);
            if (msym == NULL) {
                OcStr sug = oc_scope_find_closest(tinfo.sym->module_scope, member.name, false);
                if (sug.len > 0) {
                    oc_sema_error(ctx, member.span,
                                  "module '" OC_STR_FMT "' has no member '" OC_STR_FMT "'; did you mean '" OC_STR_FMT "'?",
                                  OC_STR_ARG(tinfo.sym->name), OC_STR_ARG(member.name), OC_STR_ARG(sug));
                } else {
                    oc_sema_error(ctx, member.span,
                                  "module '" OC_STR_FMT "' has no member '" OC_STR_FMT "'",
                                  OC_STR_ARG(tinfo.sym->name), OC_STR_ARG(member.name));
                }
                return make_expr_info(tt->ty_error);
            }
            if (!msym->is_pub) {
                oc_sema_error(ctx, member.span,
                              "symbol '" OC_STR_FMT "' in module '" OC_STR_FMT "' is private; mark it 'pub' to export",
                              OC_STR_ARG(member.name), OC_STR_ARG(tinfo.sym->name));
            }
            OcExprInfo *arg_infos = NULL;
            bool *arg_checked = NULL;
            if (msym->kind == OC_SYM_FN && msym->is_generic) {
                if (argc > 0) {
                    arg_infos = (OcExprInfo *)calloc(argc, sizeof(OcExprInfo));
                    arg_checked = (bool *)calloc(argc, sizeof(bool));
                    OC_ASSERT(arg_infos != NULL && arg_checked != NULL);
                }
                msym = oc_sema_instantiate_fn_inferred(ctx, msym, expr, arg_infos, arg_checked);
                if (msym == NULL) {
                    free(arg_infos);
                    free(arg_checked);
                    return make_expr_info(tt->ty_error);
                }
            }
            /* Record resolved symbol on the field callee so IR lowering gets exact module_prefix */
            oc_ptrmap_put(&ctx->res->expr_symbols, &ctx->res->arena, callee, msym);
            oc_ptrmap_put(&ctx->res->expr_types, &ctx->res->arena, callee, msym->type);

            if (msym->is_extern) {
                OcStrBuf desc;
                oc_strbuf_init(&desc);
                oc_strbuf_push_fmt(&desc, "calling extern function '" OC_STR_FMT "'", OC_STR_ARG(msym->name));
                oc_sema_record_unsafe_op(ctx, OC_UNSAFE_OP_EXTERN_CALL, expr->span, oc_strbuf_cstr(&desc));
                oc_strbuf_free(&desc);
            }
            if (msym->type == NULL || msym->type->kind != OC_TY_FN) {
                free(arg_infos);
                free(arg_checked);
                oc_sema_error(ctx, callee->span, "cannot call non-function '" OC_STR_FMT "." OC_STR_FMT "'",
                              OC_STR_ARG(tinfo.sym->name), OC_STR_ARG(member.name));
                return make_expr_info(tt->ty_error);
            }
            size_t pc = msym->type->as.fn_type.param_count;
            if (argc != pc) {
                oc_sema_error(ctx, expr->span,
                              "function '" OC_STR_FMT "." OC_STR_FMT "' expects %zu argument%s, got %zu",
                              OC_STR_ARG(tinfo.sym->name), OC_STR_ARG(member.name),
                              pc, pc == 1u ? "" : "s", argc);
            }
            check_inferred_call_args(ctx, expr, msym->type, "function argument", arg_infos, arg_checked,
                                     &call_borrows, &arg_loans);
            free(arg_infos);
            free(arg_checked);
            check_call_arg_aliasing(ctx, call_borrows.items, call_borrows.count);
            OcType *ret = msym->type->as.fn_type.ret_type;
            if (ret->kind == OC_TY_NORETURN) ctx->flow.terminated = true;
            return call_result_info(ret, arg_loans);
        }

        /* Type-qualified call: Enum.Variant(payload...) or Struct.static_method(...) */
        if (tinfo.sym != NULL && tinfo.sym->kind == OC_SYM_TYPE) {
            if (tinfo.sym->is_generic) {
                oc_sema_error(ctx, target->span,
                              "generic type '" OC_STR_FMT "' requires explicit type arguments before '." OC_STR_FMT "'",
                              OC_STR_ARG(tinfo.sym->name), OC_STR_ARG(member.name));
                return make_expr_info(tt->ty_error);
            }
            bool is_variant = tinfo.type->kind == OC_TY_ENUM &&
                              oc_enum_find_variant(tinfo.type->as.enum_info, member.name) != NULL;
            bool is_inherent = tinfo.type->kind == OC_TY_STRUCT &&
                               oc_struct_find_method(tinfo.type->as.struct_info, member.name) != NULL;
            if (!is_variant && !is_inherent) {
                OcExprInfo sres;
                if (try_check_impl_static_call(ctx, expr, tinfo.type, member, &call_borrows, &arg_loans, &sres)) {
                    return sres;
                }
            }
            if (tinfo.type->kind == OC_TY_ENUM) {
                const OcEnumInfo *ei = tinfo.type->as.enum_info;
                const OcEnumVariantInfo *v = oc_enum_find_variant(ei, member.name);
                if (v == NULL) {
                    report_unknown_enum_variant(ctx, member.span, ei, member.name);
                    return make_expr_info(tt->ty_error);
                }
                if (argc != v->payload_count) {
                    oc_sema_error(ctx, expr->span,
                                  "enum variant '" OC_STR_FMT "." OC_STR_FMT "' expects %zu payload argument%s, got %zu",
                                  OC_STR_ARG(ei->name), OC_STR_ARG(v->name),
                                  v->payload_count, v->payload_count == 1u ? "" : "s", argc);
                }
                OcRefOrigin merged_origin = oc_origin_none();
                size_t n = oc_min_size(argc, v->payload_count);
                for (size_t i = 0; i < argc; i++) {
                    OcType *pt = i < n ? v->payload_types[i] : NULL;
                    OcExprInfo ai = oc_sema_check_expr_rvalue(ctx, expr->as.call.args[i], pt);
                    if (pt != NULL) {
                        oc_sema_check_coerce(ctx, expr->as.call.args[i], &ai, pt, "enum variant payload");
                    }
                    merged_origin = oc_origin_merge(ctx, merged_origin, ai.origin);
                }
                OcExprInfo res = make_expr_info(tinfo.type);
                res.origin = merged_origin;
                return res;
            }

            if (tinfo.type->kind == OC_TY_STRUCT) {
                OcExprInfo mres;
                if (try_check_struct_method_call(ctx, expr, callee, target, member, NULL, 0,
                                                 &call_borrows, &arg_loans, &mres)) {
                    return mres;
                }
            }

            oc_sema_error(ctx, callee->span, "cannot call member '" OC_STR_FMT "' on type",
                          OC_STR_ARG(member.name));
            return make_expr_info(tt->ty_error);
        }

        /* Instance method call on Struct, *Struct, or *mut Struct */
        if (tinfo.type->kind == OC_TY_OPTIONAL) {
            oc_sema_error(ctx, callee->span,
                          "cannot call method '" OC_STR_FMT "' on optional type '%s'; "
                          "unwrap with 'if let', 'orelse', or a null check first",
                          OC_STR_ARG(member.name), oc_type_to_cstr(&ctx->res->arena, tinfo.type));
            return make_expr_info(tt->ty_error);
        }
        {
            OcExprInfo mres;
            if (try_check_struct_method_call(ctx, expr, callee, target, member, NULL, 0,
                                             &call_borrows, &arg_loans, &mres)) {
                return mres;
            }
        }
        OcType *recv_ty = tinfo.type->kind == OC_TY_PTR ? tinfo.type->as.ptr.elem : tinfo.type;
        if (recv_ty->kind == OC_TY_STRUCT &&
            oc_struct_find_field(recv_ty->as.struct_info, member.name) == NULL) {
            report_unknown_struct_method(ctx, member.span, recv_ty->as.struct_info, member.name);
            return make_expr_info(tt->ty_error);
        }
    }

    /* Regular function, generic function (inferred), or function-pointer call */
    OcExprInfo cinfo = check_expr_impl(ctx, callee, NULL, true);
    if (oc_type_is_error(cinfo.type)) {
        for (size_t i = 0; i < argc; i++) {
            oc_sema_check_expr_rvalue(ctx, expr->as.call.args[i], NULL);
        }
        return make_expr_info(tt->ty_error);
    }

    OcExprInfo *arg_infos = NULL;
    bool *arg_checked = NULL;
    if (cinfo.sym != NULL && cinfo.sym->kind == OC_SYM_FN && cinfo.sym->is_generic) {
        if (argc > 0) {
            arg_infos = (OcExprInfo *)calloc(argc, sizeof(OcExprInfo));
            arg_checked = (bool *)calloc(argc, sizeof(bool));
            OC_ASSERT(arg_infos != NULL && arg_checked != NULL);
        }
        OcSymbol *inst_sym = oc_sema_instantiate_fn_inferred(ctx, (OcSymbol *)cinfo.sym,
                                                             expr, arg_infos, arg_checked);
        if (inst_sym == NULL || inst_sym->type == NULL) {
            free(arg_infos);
            free(arg_checked);
            return make_expr_info(tt->ty_error);
        }
        cinfo.sym = inst_sym;
        cinfo.type = inst_sym->type;
        oc_ptrmap_put(&ctx->res->expr_symbols, &ctx->res->arena, callee, inst_sym);
        oc_ptrmap_put(&ctx->res->expr_types, &ctx->res->arena, callee, inst_sym->type);
    }

    if (cinfo.sym != NULL && cinfo.sym->is_extern) {
        OcStrBuf desc;
        oc_strbuf_init(&desc);
        oc_strbuf_push_fmt(&desc, "calling extern function '" OC_STR_FMT "'",
                           OC_STR_ARG(cinfo.sym->name));
        oc_sema_record_unsafe_op(ctx, OC_UNSAFE_OP_EXTERN_CALL, expr->span, oc_strbuf_cstr(&desc));
        oc_strbuf_free(&desc);
    }

    if (cinfo.type->kind != OC_TY_FN) {
        free(arg_infos);
        free(arg_checked);
        oc_sema_error(ctx, callee->span, "cannot call non-function type '%s'",
                      oc_type_to_cstr(&ctx->res->arena, cinfo.type));
        return make_expr_info(tt->ty_error);
    }

    size_t pc = cinfo.type->as.fn_type.param_count;
    if (argc != pc) {
        if (cinfo.sym != NULL) {
            oc_sema_error(ctx, expr->span,
                          "function '" OC_STR_FMT "' expects %zu argument%s, got %zu",
                          OC_STR_ARG(cinfo.sym->name), pc, pc == 1u ? "" : "s", argc);
        } else {
            oc_sema_error(ctx, expr->span,
                          "expected %zu argument%s, got %zu",
                          pc, pc == 1u ? "" : "s", argc);
        }
    }

    check_inferred_call_args(ctx, expr, cinfo.type, "function argument", arg_infos, arg_checked,
                             &call_borrows, &arg_loans);
    free(arg_infos);
    free(arg_checked);

    check_call_arg_aliasing(ctx, call_borrows.items, call_borrows.count);

    OcType *ret = cinfo.type->as.fn_type.ret_type;
    if (ret->kind == OC_TY_NORETURN) {
        ctx->flow.terminated = true;
    }
    return call_result_info(ret, arg_loans);
}

static OcExprInfo check_field_expr(OcSemaCtx *ctx, const OcExpr *expr) {
    OcTypeTable *tt = &ctx->res->types;
    OcExprInfo tinfo = check_expr_impl(ctx, expr->as.field.target, NULL, true);
    OcIdent field = expr->as.field.field;
    if (oc_type_is_error(tinfo.type)) {
        return make_expr_info(tt->ty_error);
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
            return make_expr_info(tt->ty_error);
        }
        if (!msym->is_pub) {
            oc_sema_error(ctx, field.span,
                          "symbol '" OC_STR_FMT "' in module '" OC_STR_FMT "' is private; mark it 'pub' to export",
                          OC_STR_ARG(field.name), OC_STR_ARG(tinfo.sym->name));
        }
        OcExprInfo res = make_expr_info(msym->is_generic ? tt->ty_void
                                        : (msym->type != NULL ? msym->type : tt->ty_error));
        res.sym = msym;
        if (msym->kind == OC_SYM_CONST && msym->const_val.kind != OC_CONST_NONE) {
            res.is_const = true;
            res.const_val = msym->const_val;
        }
        return res;
    }

    /* Type-level member access: Enum.Variant or ErrorSet.Variant */
    if (tinfo.sym != NULL && tinfo.sym->kind == OC_SYM_TYPE) {
        if (tinfo.sym->is_generic) {
            oc_sema_error(ctx, expr->as.field.target->span,
                          "generic type '" OC_STR_FMT "' requires explicit type arguments before '." OC_STR_FMT "'",
                          OC_STR_ARG(tinfo.sym->name), OC_STR_ARG(field.name));
            return make_expr_info(tt->ty_error);
        }
        if (tinfo.type->kind == OC_TY_ENUM) {
            const OcEnumInfo *ei = tinfo.type->as.enum_info;
            const OcEnumVariantInfo *v = oc_enum_find_variant(ei, field.name);
            if (v == NULL) {
                report_unknown_enum_variant(ctx, field.span, ei, field.name);
                return make_expr_info(tt->ty_error);
            }
            if (v->payload_count > 0) {
                oc_sema_error(ctx, expr->span,
                              "enum variant '" OC_STR_FMT "." OC_STR_FMT "' requires %zu payload argument%s",
                              OC_STR_ARG(ei->name), OC_STR_ARG(v->name),
                              v->payload_count, v->payload_count == 1u ? "" : "s");
                return make_expr_info(tt->ty_error);
            }
            return make_expr_info(tinfo.type);
        }

        if (tinfo.type->kind == OC_TY_ERROR_SET) {
            const OcErrorSetInfo *ei = tinfo.type->as.error_set_info;
            if (!oc_error_set_has_variant(ei, field.name)) {
                report_unknown_error_variant(ctx, field.span, ei, field.name);
                return make_expr_info(tt->ty_error);
            }
            return make_expr_info(tinfo.type);
        }

        oc_sema_error(ctx, field.span, "type '%s' has no member '" OC_STR_FMT "'",
                      oc_type_to_cstr(&ctx->res->arena, tinfo.type), OC_STR_ARG(field.name));
        return make_expr_info(tt->ty_error);
    }

    /* Optional value guard: give helpful unwrap hint */
    if (tinfo.type->kind == OC_TY_OPTIONAL) {
        oc_sema_error(ctx, expr->span,
                      "cannot access field '" OC_STR_FMT "' on optional type '%s'; "
                      "unwrap with 'if let', 'orelse', or a null check first",
                      OC_STR_ARG(field.name), oc_type_to_cstr(&ctx->res->arena, tinfo.type));
        return make_expr_info(tt->ty_error);
    }

    /* Built-in properties on slices, str, and fixed arrays */
    if (tinfo.type->kind == OC_TY_SLICE) {
        if (oc_str_eq_cstr(field.name, "len")) {
            return make_expr_info(tt->ty_usize);
        }
        if (oc_str_eq_cstr(field.name, "ptr")) {
            OcExprInfo res = make_expr_info(
                oc_type_many_ptr(tt, tinfo.type->as.ptr.elem, tinfo.type->as.ptr.is_mut));
            res.origin = tinfo.origin;
            return res;
        }
        oc_sema_error(ctx, field.span, "slice type '%s' has no field '" OC_STR_FMT "' (available: 'len', 'ptr')",
                      oc_type_to_cstr(&ctx->res->arena, tinfo.type), OC_STR_ARG(field.name));
        return make_expr_info(tt->ty_error);
    }

    if (tinfo.type->kind == OC_TY_STR) {
        if (oc_str_eq_cstr(field.name, "len")) {
            return make_expr_info(tt->ty_usize);
        }
        if (oc_str_eq_cstr(field.name, "ptr")) {
            return make_expr_info(oc_type_many_ptr(tt, tt->ty_u8, false));
        }
        oc_sema_error(ctx, field.span, "'str' has no field '" OC_STR_FMT "' (available: 'len', 'ptr')",
                      OC_STR_ARG(field.name));
        return make_expr_info(tt->ty_error);
    }

    if (tinfo.type->kind == OC_TY_ARRAY) {
        if (oc_str_eq_cstr(field.name, "len")) {
            OcExprInfo res = make_expr_info(tt->ty_usize);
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
                      oc_type_to_cstr(&ctx->res->arena, tinfo.type), OC_STR_ARG(field.name));
        return make_expr_info(tt->ty_error);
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
                      OC_STR_ARG(field.name), oc_type_to_cstr(&ctx->res->arena, tinfo.type));
        return make_expr_info(tt->ty_error);
    }

    const OcStructInfo *si = base_ty->as.struct_info;
    const OcStructFieldInfo *finfo = oc_struct_find_field(si, field.name);
    if (finfo == NULL) {
        report_unknown_struct_field(ctx, field.span, si, field.name);
        return make_expr_info(tt->ty_error);
    }
    if (!struct_member_visible(ctx, si, finfo->is_pub)) {
        oc_sema_error(ctx, field.span,
                      "field '" OC_STR_FMT "' of struct '" OC_STR_FMT "' is private to its module",
                      OC_STR_ARG(field.name), OC_STR_ARG(si->name));
        oc_sema_note(ctx, finfo->span, "declared here without 'pub'");
    }
    if (!tinfo.is_lvalue && tinfo.type->kind != OC_TY_PTR && oc_type_is_owning(base_ty)) {
        oc_sema_error(ctx, expr->span,
                      "accessing field '" OC_STR_FMT "' of temporary owning value of type '%s' would leak it; bind it to a variable first",
                      OC_STR_ARG(field.name), oc_type_to_cstr(&ctx->res->arena, base_ty));
    }
    /* In a `take self` method, catch reads/borrows of an already-moved owning field */
    const OcExpr *ft_u = unwrap_group(expr->as.field.target);
    if (ft_u != NULL && ft_u->kind == OC_EXPR_SELF && ctx->current_self_sym != NULL &&
        ctx->current_self_sym->self_kind == OC_SELF_TAKE && ctx->current_struct == si) {
        size_t fidx = (size_t)(finfo - si->fields);
        if (fidx < ctx->flow.self_field_count) {
            const OcSelfFieldFlow *sf = &ctx->flow.self_fields[fidx];
            if (sf->moved == OC_MOVE_MOVED) {
                oc_sema_error(ctx, expr->span,
                              "use of moved field 'self." OC_STR_FMT "'",
                              OC_STR_ARG(field.name));
                oc_sema_note(ctx, sf->move_span, "field moved here");
            } else if (sf->moved == OC_MOVE_MAYBE) {
                oc_sema_error(ctx, expr->span,
                              "use of possibly moved field 'self." OC_STR_FMT "'",
                              OC_STR_ARG(field.name));
                oc_sema_note(ctx, sf->move_span, "field may have been moved here");
            }
        }
    }

    OcExprInfo res = make_expr_info(finfo->type);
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
    res.origin = oc_type_can_hold_ref(finfo->type) ? tinfo.origin : oc_origin_none();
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
                          oc_type_to_cstr(&ctx->res->arena, t));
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
    if (ty->kind != OC_TY_STRUCT && ty->kind != OC_TY_ENUM) return false;
    OcInterfaceInfo *iface = is_cmp ? ctx->res->iface_ord : ctx->res->iface_eq;
    OcImplInfo *impl = oc_sema_find_impl(ctx, ty, iface);
    if (impl == NULL || impl->bad || !impl->members_ready || impl->method_count == 0) return false;
    const OcMethodInfo *m = &impl->methods[0];
    const OcExpr *operands[2] = { expr->as.binary.lhs, expr->as.binary.rhs };
    const OcExprInfo *infos[2] = { li, ri };
    for (size_t i = 0; i < 2u; i++) {
        const OcExprInfo *oi = infos[i];
        if (!oi->is_lvalue && oc_type_is_owning(ty)) {
            oc_sema_error(ctx, operands[i]->span,
                          "cannot compare a temporary owning value of type '%s'; bind it to a variable first",
                          oc_type_to_cstr(&ctx->res->arena, ty));
        }
        if (oi->is_lvalue && oi->lvalue_root != NULL && oi->lvalue_root->local_id != UINT32_MAX &&
            !oi->lvalue_through_deref) {
            oc_sema_check_borrow(ctx, oi->lvalue_root, oi->has_lvalue_field, oi->lvalue_field,
                                 false, operands[i]->span);
        }
    }
    oc_sema_use_impl_method(ctx, impl, m, expr->span);
    OcOpCall *oc = OC_ARENA_NEW(&ctx->res->arena, OcOpCall);
    OC_ASSERT(oc != NULL);
    memset(oc, 0, sizeof(*oc));
    oc_sema_fill_method_call(ctx, &oc->call, impl, m);
    oc->is_cmp = is_cmp;
    oc->ordering = ctx->res->ty_ordering;
    oc_ptrmap_put(&ctx->res->op_calls, &ctx->res->arena, expr, oc);
    return true;
}

/* An operand of `==` / `<` etc.: checked like an rvalue, but an owning value is not consumed
 * yet, since an `Eq` / `Ord` impl borrows it (see `consume_cmp_operands`) */
static OcExprInfo check_cmp_operand(OcSemaCtx *ctx, const OcExpr *e, OcType *hint) {
    OcExprInfo info = check_expr_impl(ctx, e, hint, true);
    if (info.sym != NULL && info.sym->is_generic) {
        oc_sema_error(ctx, e->span, "generic %s '" OC_STR_FMT "' requires explicit type arguments",
                      info.sym->kind == OC_SYM_FN ? "function" : "type", OC_STR_ARG(info.sym->name));
        info.type = ctx->res->types.ty_error;
    }
    return info;
}

/* After both operands of a comparison are checked: owning operands are consumed, unless the
 * comparison is a call of the type's `eq` / `cmp`, which borrows them */
static void consume_cmp_operands(OcSemaCtx *ctx, const OcExpr *expr, OcExprInfo *li, OcExprInfo *ri) {
    OcBinaryOp op = expr->as.binary.op;
    OcType *lt = li->type;
    if (!oc_type_is_error(lt) && !oc_type_is_error(ri->type) && oc_type_eq(lt, ri->type) &&
        (lt->kind == OC_TY_STRUCT || lt->kind == OC_TY_ENUM)) {
        OcInterfaceInfo *iface = (op == OC_BIN_EQ || op == OC_BIN_NEQ) ? ctx->res->iface_eq : ctx->res->iface_ord;
        OcImplInfo *impl = iface != NULL ? oc_sema_find_impl(ctx, lt, iface) : NULL;
        if (impl != NULL && !impl->bad) return;
    }
    if (!oc_type_is_error(lt) && oc_type_is_owning(lt)) {
        oc_sema_consume_value(ctx, expr->as.binary.lhs, li);
    }
    if (!oc_type_is_error(ri->type) && oc_type_is_owning(ri->type)) {
        oc_sema_consume_value(ctx, expr->as.binary.rhs, ri);
    }
}

static OcExprInfo check_binary_expr(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected) {
    OcTypeTable *tt = &ctx->res->types;
    OcBinaryOp op = expr->as.binary.op;

    /* Logical AND / OR with short-circuit flow-sensitive narrowing */
    if (op == OC_BIN_LOG_AND || op == OC_BIN_LOG_OR) {
        OcNarrowList lhs_t = { 0 }, lhs_f = { 0 };
        OcExprInfo li = oc_sema_check_cond_with_narrowing(ctx, expr->as.binary.lhs, &lhs_t, &lhs_f);
        if (!oc_type_is_error(li.type) && li.type->kind != OC_TY_BOOL) {
            oc_sema_report_type_mismatch(ctx, expr->as.binary.lhs->span, "logical operator",
                                         tt->ty_bool, li.type);
        }

        OcFlowState saved;
        oc_flow_init(&saved);
        oc_flow_copy(&saved, &ctx->flow);
        oc_sema_apply_narrowing(ctx, op == OC_BIN_LOG_AND ? &lhs_t : &lhs_f);

        OcExprInfo ri = oc_sema_check_expr_rvalue(ctx, expr->as.binary.rhs, tt->ty_bool);
        if (!oc_type_is_error(ri.type) && ri.type->kind != OC_TY_BOOL) {
            oc_sema_report_type_mismatch(ctx, expr->as.binary.rhs->span, "logical operator",
                                         tt->ty_bool, ri.type);
        }

        OcFlowState after_rhs;
        oc_flow_init(&after_rhs);
        oc_flow_copy(&after_rhs, &ctx->flow);
        oc_flow_merge_moves_into(&ctx->flow, &saved, &after_rhs);
        oc_flow_free(&after_rhs);
        oc_flow_free(&saved);
        oc_narrow_list_free(&lhs_t);
        oc_narrow_list_free(&lhs_f);

        OcExprInfo res = make_expr_info(tt->ty_bool);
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
        : unwrap_expected_for_literal(expected);

    /* Comparing an optional against `null` only inspects its tag; do not move an owning `?T` */
    const OcExpr *lhs_u = unwrap_group(expr->as.binary.lhs);
    const OcExpr *rhs_u = unwrap_group(expr->as.binary.rhs);
    bool is_null_cmp = (op == OC_BIN_EQ || op == OC_BIN_NEQ) && lhs_u != NULL && rhs_u != NULL &&
                       ((lhs_u->kind == OC_EXPR_NULL_LIT) != (rhs_u->kind == OC_EXPR_NULL_LIT));
    bool is_cmp_op = !is_null_cmp && op >= OC_BIN_EQ && op <= OC_BIN_GE;

    OcExprInfo li;
    if (is_null_cmp && lhs_u->kind != OC_EXPR_NULL_LIT) {
        li = oc_sema_check_expr_place(ctx, expr->as.binary.lhs);
        if (!li.is_lvalue && !oc_type_is_error(li.type) && oc_type_is_owning(li.type)) {
            oc_sema_error(ctx, expr->as.binary.lhs->span,
                          "comparing temporary owning optional of type '%s' against 'null' would leak it; bind it or use 'if let'",
                          oc_type_to_cstr(&ctx->res->arena, li.type));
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
                          oc_type_to_cstr(&ctx->res->arena, ri.type));
        }
    } else if (is_cmp_op) {
        ri = check_cmp_operand(ctx, expr->as.binary.rhs, rhs_hint);
        consume_cmp_operands(ctx, expr, &li, &ri);
    } else {
        ri = oc_sema_check_expr_rvalue(ctx, expr->as.binary.rhs, rhs_hint);
    }

    if (oc_type_is_error(li.type) || oc_type_is_error(ri.type)) {
        bool is_cmp = (op >= OC_BIN_EQ && op <= OC_BIN_GE);
        return make_expr_info(is_cmp ? tt->ty_bool : tt->ty_error);
    }

    /* Pointer arithmetic: [*]T + int / [*]T - int (requires unsafe) */
    if ((op == OC_BIN_ADD || op == OC_BIN_SUB) && li.type->kind == OC_TY_MANY_PTR) {
        oc_sema_record_unsafe_op(ctx, OC_UNSAFE_OP_PTR_ARITH, expr->span, "pointer arithmetic");
        if (!oc_type_is_int(ri.type)) {
            oc_sema_error(ctx, expr->as.binary.rhs->span,
                          "pointer arithmetic offset must be an integer, found '%s'",
                          oc_type_to_cstr(&ctx->res->arena, ri.type));
            return make_expr_info(tt->ty_error);
        }
        OcExprInfo res = make_expr_info(li.type);
        res.origin = li.origin;
        return res;
    }

    /* Disallow pointer arithmetic on single-item pointer *T */
    if ((op == OC_BIN_ADD || op == OC_BIN_SUB) && li.type->kind == OC_TY_PTR) {
        oc_sema_error(ctx, expr->span,
                      "pointer arithmetic is not allowed on single-item pointer '%s'; use '[*]%s' inside 'unsafe'",
                      oc_type_to_cstr(&ctx->res->arena, li.type),
                      oc_type_to_cstr(&ctx->res->arena, li.type->as.ptr.elem));
        return make_expr_info(tt->ty_error);
    }

    /* Unify untyped numeric literals with concrete numeric peers */
    OcType *lt = li.type;
    OcType *rt = ri.type;
    bool retype_ok = true;
    if (lt->kind == OC_TY_UNTYPED_INT && oc_type_is_concrete_int(rt)) {
        if (li.is_const) retype_ok = check_int_const_range(ctx, expr->as.binary.lhs->span, &li.const_val, rt);
        lt = rt;
    } else if (rt->kind == OC_TY_UNTYPED_INT && oc_type_is_concrete_int(lt)) {
        if (ri.is_const) retype_ok = check_int_const_range(ctx, expr->as.binary.rhs->span, &ri.const_val, lt);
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
        record_expr_result(ctx, expr->as.binary.lhs, &li);
    }
    if (retype_ok && rt != ri.type && ri.is_const) {
        ri = oc_sema_check_expr_rvalue(ctx, expr->as.binary.rhs, rt);
        ri.type = rt;
        record_expr_result(ctx, expr->as.binary.rhs, &ri);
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
            return make_expr_info(tt->ty_bool);
        }
        if (!ok && oc_type_eq(lt, rt)) {
            report_operator_not_defined(ctx, expr->span, op == OC_BIN_EQ ? "==" : "!=", lt);
        } else if (!ok) {
            oc_sema_report_type_mismatch(ctx, expr->span, "comparison", lt, rt);
        }
        OcExprInfo res = make_expr_info(tt->ty_bool);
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
            report_operator_not_defined(ctx, expr->span, ord_ops[op - OC_BIN_LT], lt);
        }
        return make_expr_info(tt->ty_bool);
    }

    /* Shifts */
    if (op == OC_BIN_SHL || op == OC_BIN_SHR) {
        if (!oc_type_is_int(lt)) {
            oc_sema_error(ctx, expr->as.binary.lhs->span,
                          "shift operator requires integer left operand, found '%s'",
                          oc_type_to_cstr(&ctx->res->arena, lt));
            return make_expr_info(tt->ty_error);
        }
        if (!oc_type_is_int(rt)) {
            oc_sema_error(ctx, expr->as.binary.rhs->span,
                          "shift amount must be an integer, found '%s'",
                          oc_type_to_cstr(&ctx->res->arena, rt));
            return make_expr_info(tt->ty_error);
        }
        if (ri.is_const && ri.const_val.kind == OC_CONST_INT && ri.const_val.is_negative) {
            oc_sema_error(ctx, expr->as.binary.rhs->span, "shift amount cannot be negative");
            return make_expr_info(lt);
        }
        if (oc_type_is_concrete_int(lt) && ri.is_const && ri.const_val.kind == OC_CONST_INT) {
            uint64_t ignored = 0;
            if (oc_int_eval(lt, OC_INTOP_SHL, 0u, ri.const_val.u64_val, &ignored) == OC_INTEVAL_SHIFT_RANGE) {
                oc_sema_error(ctx, expr->as.binary.rhs->span,
                              "shift amount %" PRIu64 " is out of range for '%s'",
                              ri.const_val.u64_val, oc_type_to_cstr(&ctx->res->arena, lt));
                return make_expr_info(lt);
            }
        }
        OcExprInfo res = make_expr_info(lt);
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
                          oc_binary_op_str(op), oc_type_to_cstr(&ctx->res->arena, lt));
            return make_expr_info(tt->ty_error);
        }
    } else {
        if (!oc_type_is_numeric(lt)) {
            oc_sema_error(ctx, expr->as.binary.lhs->span,
                          "operator '%s' requires numeric operands, found '%s'",
                          oc_binary_op_str(op), oc_type_to_cstr(&ctx->res->arena, lt));
            return make_expr_info(tt->ty_error);
        }
    }

    if (!oc_type_eq(lt, rt)) {
        oc_sema_report_type_mismatch(ctx, expr->span, "binary expression", lt, rt);
        return make_expr_info(tt->ty_error);
    }

    /* Static division/modulo by zero check */
    if ((op == OC_BIN_DIV || op == OC_BIN_MOD) &&
        ri.is_const && ri.const_val.kind == OC_CONST_INT && ri.const_val.u64_val == 0u) {
        oc_sema_error(ctx, expr->as.binary.rhs->span, "division by zero");
        return make_expr_info(lt);
    }

    OcExprInfo res = make_expr_info(lt);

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
    OcTypeTable *tt = &ctx->res->types;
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
        return make_expr_info(dst);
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
                      oc_type_to_cstr(&ctx->res->arena, src),
                      oc_type_to_cstr(&ctx->res->arena, dst));
        return make_expr_info(dst);
    }

    if (!valid) {
        oc_sema_error(ctx, expr->span, "invalid cast from '%s' to '%s'",
                      oc_type_to_cstr(&ctx->res->arena, src),
                      oc_type_to_cstr(&ctx->res->arena, dst));
        return make_expr_info(tt->ty_error);
    }

    if (requires_unsafe) {
        oc_sema_record_unsafe_op(ctx, OC_UNSAFE_OP_PTR_CAST, expr->span, "unchecked pointer cast");
    }

    OcExprInfo res = make_expr_info(dst);
    if (oc_type_can_hold_ref(dst)) {
        res.origin = src_info.origin;
    }
    if (src_info.is_const && src_info.const_val.kind == OC_CONST_INT && oc_type_is_concrete_int(dst)) {
        res.is_const = true;
        res.const_val = src_info.const_val;
    }
    return res;
}

static OcExprInfo check_expr_impl(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected,
                                  bool check_init) {
    OcTypeTable *tt = &ctx->res->types;
    if (expr == NULL) {
        return make_expr_info(tt->ty_error);
    }

    OcExprInfo info = make_expr_info(tt->ty_error);
    OcType *lit_exp = unwrap_expected_for_literal(expected);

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
                check_int_const_range(ctx, expr->span, &info.const_val, lit_exp);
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
                .str_val = oc_comptime_decode_str_lit(&ctx->res->arena, expr->as.lit_text)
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
            if (ctx->current_self_sym == NULL) {
                oc_sema_error(ctx, expr->span, "'self' can only be used inside struct methods");
                info.type = tt->ty_error;
                break;
            }
            if (check_init && ctx->current_self_sym->local_id != UINT32_MAX &&
                ctx->current_self_sym->local_id < ctx->flow.count) {
                const OcLocalFlow *lf = &ctx->flow.vars[ctx->current_self_sym->local_id];
                if (lf->moved == OC_MOVE_MOVED) {
                    oc_sema_error(ctx, expr->span, "use of moved value 'self'");
                    oc_sema_note(ctx, lf->move_span, "value moved here");
                } else if (lf->moved == OC_MOVE_MAYBE) {
                    oc_sema_error(ctx, expr->span, "use of possibly moved value 'self'");
                    oc_sema_note(ctx, lf->move_span, "value may have been moved here");
                }
            }
            info.type = ctx->current_self_sym->type;
            info.sym = ctx->current_self_sym;
            info.is_lvalue = true;
            info.is_mut_lvalue = ctx->current_self_sym->is_mut;
            info.lvalue_root = ctx->current_self_sym;
            info.lvalue_through_deref = (ctx->current_self_sym->self_kind == OC_SELF_REF ||
                                         ctx->current_self_sym->self_kind == OC_SELF_MUT_REF);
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

                if (sym->local_id != UINT32_MAX && sym->local_id < ctx->flow.count) {
                    const OcLocalFlow *lf = &ctx->flow.vars[sym->local_id];
                    if (check_init) {
                        if (lf->moved == OC_MOVE_MOVED) {
                            oc_sema_error(ctx, expr->span,
                                          "use of moved value '" OC_STR_FMT "'",
                                          OC_STR_ARG(sym->name));
                            oc_sema_note(ctx, lf->move_span, "value moved here");
                        } else if (lf->moved == OC_MOVE_MAYBE) {
                            oc_sema_error(ctx, expr->span,
                                          "use of possibly moved value '" OC_STR_FMT "'",
                                          OC_STR_ARG(sym->name));
                            oc_sema_note(ctx, lf->move_span, "value may have been moved here");
                        } else if (lf->init == OC_INIT_UNINIT) {
                            oc_sema_error(ctx, expr->span,
                                          "use of uninitialized variable '" OC_STR_FMT "'",
                                          OC_STR_ARG(sym->name));
                            oc_sema_note(ctx, sym->span, "'" OC_STR_FMT "' was declared without an initializer here",
                                         OC_STR_ARG(sym->name));
                        } else if (lf->init == OC_INIT_MAYBE) {
                            oc_sema_error(ctx, expr->span,
                                          "use of possibly uninitialized variable '" OC_STR_FMT "'",
                                          OC_STR_ARG(sym->name));
                            oc_sema_note(ctx, sym->span, "'" OC_STR_FMT "' is not initialized on all control-flow paths",
                                         OC_STR_ARG(sym->name));
                        }
                    }
                    if (lf->narrowed_type != NULL) {
                        info.type = lf->narrowed_type;
                    }
                    info.origin = lf->origin;
                }
            } else if (sym->kind == OC_SYM_CONST) {
                info.is_const = (sym->const_val.kind != OC_CONST_NONE);
                info.const_val = sym->const_val;
            }
            break;
        }

        case OC_EXPR_GROUP:
            info = check_expr_impl(ctx, expr->as.group.inner, expected, check_init);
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
                    check_int_const_range(ctx, expr->span, &info.const_val, lit_exp);
                    info.type = lit_exp;
                } else {
                    info.type = tt->ty_untyped_int;
                }
                record_expr_result(ctx, operand, &info);
                break;
            }

            if (op == OC_UNARY_ADDR || op == OC_UNARY_ADDR_MUT) {
                bool is_mut = (op == OC_UNARY_ADDR_MUT);
                OcExprInfo oi = check_expr_impl(ctx, operand, NULL, true);
                if (oc_type_is_error(oi.type)) {
                    info.type = tt->ty_error;
                    break;
                }
                if (!oi.is_lvalue) {
                    oc_sema_error(ctx, expr->span, "cannot take address of a temporary value");
                    info.type = tt->ty_error;
                    break;
                }
                const OcExpr *op_u = unwrap_group(operand);
                if (op_u != NULL && op_u->kind == OC_EXPR_SELF) {
                    (void)oc_sema_check_self_no_moved_fields(ctx, operand->span);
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
                                  oc_type_to_cstr(&ctx->res->arena, oi.type));
                    info.type = tt->ty_error;
                    break;
                }
                if (!ctx->in_fn || ctx->current_ret_type == NULL ||
                    ctx->current_ret_type->kind != OC_TY_ERROR_UNION) {
                    oc_sema_error(ctx, expr->span,
                                  "'try' can only be used inside a function returning an error union");
                } else {
                    OcType *fn_err = ctx->current_ret_type->as.error_union.err_type;
                    OcType *op_err = oi.type->as.error_union.err_type;
                    if (fn_err != NULL && (op_err == NULL || !oc_type_eq(fn_err, op_err))) {
                        oc_sema_error(ctx, expr->span,
                                      "'try' cannot propagate error type '%s' into function returning '%s'",
                                      op_err != NULL ? oc_type_to_cstr(&ctx->res->arena, op_err) : "anyerror",
                                      oc_type_to_cstr(&ctx->res->arena, ctx->current_ret_type));
                    }
                }
                oc_sema_check_try_exit_ownership(ctx, expr->span);
                info.type = oi.type->as.error_union.ok_type;
                info.origin = oi.origin;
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
                                  oc_type_to_cstr(&ctx->res->arena, oi.type));
                    info.type = tt->ty_error;
                } else {
                    info.type = oi.type;
                }
            } else if (op == OC_UNARY_NEG) {
                if (oc_type_is_unsigned_int(oi.type)) {
                    oc_sema_error(ctx, expr->span, "cannot apply unary '-' to unsigned type '%s'",
                                  oc_type_to_cstr(&ctx->res->arena, oi.type));
                    info.type = tt->ty_error;
                } else if (!oc_type_is_numeric(oi.type)) {
                    oc_sema_error(ctx, expr->span, "unary '-' requires a numeric operand, found '%s'",
                                  oc_type_to_cstr(&ctx->res->arena, oi.type));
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
                                  oc_type_to_cstr(&ctx->res->arena, oi.type));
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
            info = check_call_expr(ctx, expr, expected);
            break;

        case OC_EXPR_FIELD:
            info = check_field_expr(ctx, expr);
            break;

        case OC_EXPR_GENERIC_INST: {
            OcExprInfo ti = check_expr_impl(ctx, expr->as.generic_inst.target, NULL, true);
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
            OcExprInfo ti = check_expr_impl(ctx, expr->as.index.target, NULL, true);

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
                                          oc_type_to_cstr(&ctx->res->arena, bi.type));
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
                    info.origin = ti.origin;
                } else if (ti.type->kind == OC_TY_SLICE) {
                    info.type = ti.type;
                    info.origin = ti.origin;
                } else if (ti.type->kind == OC_TY_ARRAY) {
                    if (!ti.is_lvalue && oc_type_is_owning(ti.type)) {
                        oc_sema_error(ctx, expr->as.index.target->span,
                                      "slicing a temporary owning array of type '%s' would leak its elements; bind it to a variable first",
                                      oc_type_to_cstr(&ctx->res->arena, ti.type));
                    }
                    bool is_mut = ti.is_lvalue && ti.is_mut_lvalue;
                    info.type = oc_type_slice(tt, ti.type->as.array.elem, is_mut);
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
                } else if (ti.type->kind == OC_TY_STR) {
                    info.type = tt->ty_str;
                    info.origin = ti.origin;
                } else {
                    oc_sema_error(ctx, expr->span, "cannot slice value of type '%s'",
                                  oc_type_to_cstr(&ctx->res->arena, ti.type));
                    info.type = tt->ty_error;
                }
                break;
            }

            OcExprInfo ii = oc_sema_check_expr_rvalue(ctx, expr->as.index.index, tt->ty_usize);

            if (!oc_type_is_error(ii.type)) {
                if (!oc_type_is_int(ii.type)) {
                    oc_sema_error(ctx, expr->as.index.index->span,
                                  "index must be an integer, found '%s'",
                                  oc_type_to_cstr(&ctx->res->arena, ii.type));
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
                if (!ti.is_lvalue && oc_type_is_owning(ti.type)) {
                    oc_sema_error(ctx, expr->as.index.target->span,
                                  "indexing a temporary owning array of type '%s' would leak its elements; bind it to a variable first",
                                  oc_type_to_cstr(&ctx->res->arena, ti.type));
                }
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
                info.origin = oc_type_can_hold_ref(info.type) ? ti.origin : oc_origin_none();
            } else if (ti.type->kind == OC_TY_SLICE) {
                info.type = ti.type->as.ptr.elem;
                info.is_lvalue = true;
                info.is_mut_lvalue = ti.type->as.ptr.is_mut;
                info.lvalue_root = ti.lvalue_root;
                info.lvalue_through_deref = true;
                info.origin = oc_type_can_hold_ref(info.type) ? ti.origin : oc_origin_none();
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
                info.origin = oc_type_can_hold_ref(info.type) ? ti.origin : oc_origin_none();
            } else if (ti.type->kind == OC_TY_OPTIONAL) {
                oc_sema_error(ctx, expr->span,
                              "cannot index optional type '%s'; unwrap with 'if let', 'orelse', or a null check first",
                              oc_type_to_cstr(&ctx->res->arena, ti.type));
                info.type = tt->ty_error;
            } else {
                oc_sema_error(ctx, expr->span, "cannot index value of type '%s'",
                              oc_type_to_cstr(&ctx->res->arena, ti.type));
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
                info.origin = oc_type_can_hold_ref(info.type) ? ti.origin : oc_origin_none();
            } else if (ti.type->kind == OC_TY_MANY_PTR) {
                oc_sema_record_unsafe_op(ctx, OC_UNSAFE_OP_RAW_DEREF, expr->span,
                                         "dereferencing raw multi-item pointer");
                info.type = ti.type->as.ptr.elem;
                info.is_lvalue = true;
                info.is_mut_lvalue = ti.type->as.ptr.is_mut;
                info.lvalue_through_deref = true;
                info.origin = oc_type_can_hold_ref(info.type) ? ti.origin : oc_origin_none();
            } else if (ti.type->kind == OC_TY_OPTIONAL) {
                oc_sema_error(ctx, expr->span,
                              "cannot dereference optional type '%s'; unwrap with 'if let', 'orelse', or a null check first",
                              oc_type_to_cstr(&ctx->res->arena, ti.type));
                info.type = tt->ty_error;
            } else {
                oc_sema_error(ctx, expr->span, "cannot dereference non-pointer type '%s'",
                              oc_type_to_cstr(&ctx->res->arena, ti.type));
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
                              oc_type_to_cstr(&ctx->res->arena, si.type),
                              oc_type_to_cstr(&ctx->res->arena, ei.type));
                info.type = tt->ty_error;
                break;
            }
            OcType *elem = si.type;
            if (si.type->kind == OC_TY_UNTYPED_INT && oc_type_is_concrete_int(ei.type)) {
                if (si.is_const) check_int_const_range(ctx, expr->as.range.start->span, &si.const_val, ei.type);
                elem = ei.type;
            } else if (ei.type->kind == OC_TY_UNTYPED_INT && oc_type_is_concrete_int(si.type)) {
                if (ei.is_const) check_int_const_range(ctx, expr->as.range.end->span, &ei.const_val, si.type);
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

        case OC_EXPR_ARRAY_LIT: {
            size_t count = expr->as.array_lit.elem_count;
            OcType *elem_exp = NULL;
            if (expected != NULL) {
                if (expected->kind == OC_TY_ARRAY) elem_exp = expected->as.array.elem;
                else if (expected->kind == OC_TY_SLICE) elem_exp = expected->as.ptr.elem;
            }
            if (count == 0) {
                if (elem_exp == NULL) {
                    oc_sema_error(ctx, expr->span, "cannot infer element type of empty array literal");
                    info.type = tt->ty_error;
                } else if (expected->kind == OC_TY_SLICE) {
                    info.type = expected; /* `[]` as a slice: empty, pointing at no storage */
                } else {
                    info.type = oc_type_array(tt, elem_exp, 0u);
                }
                break;
            }

            OcType *inferred = elem_exp;
            OcRefOrigin merged = oc_origin_none();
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
                merged = oc_origin_merge(ctx, merged, ei.origin);
            }
            if (oc_type_is_error(inferred)) {
                info.type = tt->ty_error;
            } else {
                inferred = oc_sema_default_type(ctx, inferred);
                info.type = oc_type_array(tt, inferred, (uint64_t)count);
                info.origin = merged;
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
                              oc_type_to_cstr(&ctx->res->arena, sty));
                info.type = tt->ty_error;
                break;
            }
            const OcStructInfo *si = sty->as.struct_info;
            for (size_t f = 0; f < si->field_count; f++) {
                if (!struct_member_visible(ctx, si, si->fields[f].is_pub)) {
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

            OcRefOrigin merged = oc_origin_none();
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
                    report_unknown_struct_field(ctx, fi->name.span, si, fi->name.name);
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
                merged = oc_origin_merge(ctx, merged, vi.origin);
            }

            for (size_t f = 0; f < si->field_count; f++) {
                if (!seen[f] && si->fields[f].default_value == NULL) {
                    oc_sema_error(ctx, expr->span,
                                  "missing field '" OC_STR_FMT "' in initializer for struct '" OC_STR_FMT "'",
                                  OC_STR_ARG(si->fields[f].name), OC_STR_ARG(si->name));
                }
            }
            free(seen);

            info.type = sty;
            info.origin = merged;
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
                              oc_type_to_cstr(&ctx->res->arena, li.type));
                info.type = tt->ty_error;
                break;
            }
            OcType *inner = li.type->as.optional.inner;
            OcFlowState ok_flow, merged;
            oc_flow_init(&ok_flow);
            oc_flow_init(&merged);
            oc_flow_copy(&ok_flow, &ctx->flow);

            OcExprInfo ri = oc_sema_check_expr_rvalue(ctx, expr->as.orelse_expr.fallback, inner);
            oc_sema_check_coerce(ctx, expr->as.orelse_expr.fallback, &ri, inner, "'orelse' fallback");

            oc_flow_merge(ctx, &merged, &ok_flow, &ctx->flow);
            oc_flow_copy(&ctx->flow, &merged);
            oc_flow_free(&ok_flow);
            oc_flow_free(&merged);

            info.type = inner;
            info.origin = oc_origin_merge(ctx, li.origin, ri.origin);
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
                              oc_type_to_cstr(&ctx->res->arena, li.type));
                info.type = tt->ty_error;
                break;
            }
            OcType *ok_ty = li.type->as.error_union.ok_type;
            OcType *err_ty = li.type->as.error_union.err_type != NULL
                ? li.type->as.error_union.err_type
                : tt->ty_any_error;

            OcScope *prev_scope = ctx->scope;
            ctx->scope = oc_scope_new(&ctx->res->arena, prev_scope, OC_SCOPE_BLOCK);
            if (expr->as.catch_expr.has_binding &&
                !oc_str_eq_cstr(expr->as.catch_expr.err_binding.name, "_")) {
                OcSymbol *eb = oc_sema_alloc_symbol(ctx, OC_SYM_VAR,
                                                    expr->as.catch_expr.err_binding.name,
                                                    expr->as.catch_expr.err_binding.span);
                eb->type = err_ty;
                eb->is_mut = false;
                oc_scope_insert(ctx->scope, eb);
                oc_sema_register_local(ctx, eb, OC_INIT_INIT);
            }

            OcRefOrigin origin = li.origin;
            if (expr->as.catch_expr.handler_block != NULL) {
                /* The block runs only on error: its flow merges with the success path. With a
                 * non-void value it yields the fallback value, like an `if` branch. */
                OcFlowState ok_flow, merged;
                oc_flow_init(&ok_flow);
                oc_flow_init(&merged);
                oc_flow_copy(&ok_flow, &ctx->flow);

                if (ok_ty->kind == OC_TY_VOID) {
                    oc_sema_check_block_stmts(ctx, expr->as.catch_expr.handler_block, NULL);
                } else {
                    OcYield y;
                    oc_yield_init(&y, ctx, ok_ty, "'catch' block");
                    y.force_expected = true;
                    y.scope_depth = prev_scope->depth;
                    oc_sema_check_block_stmts(ctx, expr->as.catch_expr.handler_block, &y);
                    OcExprInfo hi = oc_yield_finalize(ctx, &y);
                    oc_yield_free(&y);
                    origin = oc_origin_merge(ctx, origin, hi.origin);
                }
                oc_sema_check_scope_exit(ctx, ctx->scope->depth, expr->as.catch_expr.handler_block->span);
                oc_flow_release_scope_borrows(ctx, ctx->scope->depth);

                oc_flow_merge(ctx, &merged, &ok_flow, &ctx->flow);
                oc_flow_copy(&ctx->flow, &merged);
                oc_flow_free(&ok_flow);
                oc_flow_free(&merged);
            } else if (expr->as.catch_expr.handler_expr != NULL) {
                OcFlowState ok_flow, merged;
                oc_flow_init(&ok_flow);
                oc_flow_init(&merged);
                oc_flow_copy(&ok_flow, &ctx->flow);

                OcExprInfo hi = oc_sema_check_expr_rvalue(ctx, expr->as.catch_expr.handler_expr, ok_ty);
                oc_sema_check_coerce(ctx, expr->as.catch_expr.handler_expr, &hi, ok_ty, "'catch' fallback");
                origin = oc_origin_merge(ctx, origin, hi.origin);

                oc_sema_check_scope_exit(ctx, ctx->scope->depth, expr->as.catch_expr.handler_expr->span);
                oc_flow_release_scope_borrows(ctx, ctx->scope->depth);
                oc_flow_merge(ctx, &merged, &ok_flow, &ctx->flow);
                oc_flow_copy(&ctx->flow, &merged);
                oc_flow_free(&ok_flow);
                oc_flow_free(&merged);
            }

            ctx->scope = prev_scope;
            info.type = ok_ty;
            info.origin = origin;
            break;
        }

        case OC_EXPR_COMPTIME: {
            OcExprInfo inner = oc_sema_check_expr_rvalue(ctx, expr->as.comptime_expr.expr, expected);
            info.type = inner.type;
            if (!oc_type_is_error(inner.type)) {
                OcConstVal cv;
                memset(&cv, 0, sizeof(cv));
                if (oc_comptime_eval_expr(ctx, expr->as.comptime_expr.expr, &cv)) {
                    if (cv.kind == OC_CONST_STR) {
                        OcStr *stored = OC_ARENA_NEW(&ctx->res->arena, OcStr);
                        OC_ASSERT(stored != NULL);
                        *stored = cv.str_val;
                        oc_ptrmap_put(&ctx->res->expr_const_strs, &ctx->res->arena, expr, stored);
                    } else {
                        uint64_t bits = (cv.kind == OC_CONST_BOOL)
                            ? (cv.bool_val ? 1u : 0u)
                            : (cv.is_negative ? (uint64_t)cv.i64_val : cv.u64_val);
                        uint64_t *stored = OC_ARENA_NEW(&ctx->res->arena, uint64_t);
                        OC_ASSERT(stored != NULL);
                        *stored = bits;
                        oc_ptrmap_put(&ctx->res->expr_consts, &ctx->res->arena, expr, stored);
                    }
                    info.is_const = true;
                    info.const_val = cv;
                }
            }
            break;
        }

        case OC_EXPR_BUILTIN: {
            if (oc_str_eq_cstr(expr->as.builtin.name.name, "panic")) {
                if (expr->as.builtin.type_arg != NULL || expr->as.builtin.arg_count != 1u) {
                    oc_sema_error(ctx, expr->span, "'@panic' takes one argument: the message");
                } else {
                    (void)oc_sema_check_panic_message(ctx, expr->as.builtin.args[0]);
                }
                info.type = tt->ty_noreturn;
                ctx->flow.terminated = true;
                break;
            }
            OcType *bty = tt->ty_error;
            OcConstVal cv;
            memset(&cv, 0, sizeof(cv));
            if (oc_comptime_eval_builtin(ctx, expr, &bty, &cv)) {
                info.type = bty;
                info.is_const = true;
                info.const_val = cv;
                if (cv.kind == OC_CONST_STR) {
                    OcStr *stored = OC_ARENA_NEW(&ctx->res->arena, OcStr);
                    OC_ASSERT(stored != NULL);
                    *stored = cv.str_val;
                    oc_ptrmap_put(&ctx->res->expr_const_strs, &ctx->res->arena, expr, stored);
                } else {
                    uint64_t bits = (cv.kind == OC_CONST_BOOL)
                        ? (cv.bool_val ? 1u : 0u)
                        : (cv.is_negative ? (uint64_t)cv.i64_val : cv.u64_val);
                    uint64_t *stored = OC_ARENA_NEW(&ctx->res->arena, uint64_t);
                    OC_ASSERT(stored != NULL);
                    *stored = bits;
                    oc_ptrmap_put(&ctx->res->expr_consts, &ctx->res->arena, expr, stored);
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
                              oc_type_to_cstr(&ctx->res->arena, ty),
                              oc_type_to_cstr(&ctx->res->arena, pending));
                oc_sema_note(ctx, expr->span,
                             "a constant used in a type (such as an array length) is evaluated while types "
                             "are being declared; declare '%s' before the declaration that needs it",
                             oc_type_to_cstr(&ctx->res->arena, pending));
                info.type = tt->ty_error;
                break;
            }
            if (!oc_type_is_error(ty) && !oc_type_layout(ty, &sz, &al)) {
                oc_sema_error(ctx, expr->span, "cannot compute %s of unsized or cyclic type '%s'",
                              expr->kind == OC_EXPR_SIZEOF ? "sizeof" : "alignof",
                              oc_type_to_cstr(&ctx->res->arena, ty));
                info.type = tt->ty_error;
                break;
            }
            uint64_t val = (expr->kind == OC_EXPR_SIZEOF) ? sz : al;
            uint64_t *stored = OC_ARENA_NEW(&ctx->res->arena, uint64_t);
            OC_ASSERT(stored != NULL);
            *stored = val;
            oc_ptrmap_put(&ctx->res->expr_consts, &ctx->res->arena, expr, stored);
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
            ctx->flow.terminated = true;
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
                              oc_type_to_cstr(&ctx->res->arena, et));
                info.type = tt->ty_error;
                break;
            }
            if (!oc_type_is_error(et) && oc_type_is_owning(et)) {
                oc_sema_error(ctx, expr->as.array_repeat.value->span,
                              "cannot repeat owning type '%s' in array literal '[value; N]'",
                              oc_type_to_cstr(&ctx->res->arena, et));
                info.type = tt->ty_error;
                break;
            }
            oc_sema_check_coerce(ctx, expr->as.array_repeat.value, &vi, et, "array literal element");
            info.type = oc_type_array(tt, et, count);
            info.origin = vi.origin;
            break;
        }
    }

    record_expr_result(ctx, expr, &info);
    return info;
}

bool oc_sema_check_panic_message(OcSemaCtx *ctx, const OcExpr *msg) {
    OcTypeTable *tt = &ctx->res->types;
    OcExprInfo mi = oc_sema_check_expr_rvalue(ctx, msg, tt->ty_str);
    if (oc_type_is_error(mi.type)) return false;
    if (mi.type->kind != OC_TY_STR || !mi.is_const || mi.const_val.kind != OC_CONST_STR) {
        oc_sema_error(ctx, msg->span, "a panic message must be a constant string");
        return false;
    }
    OcStr *stored = OC_ARENA_NEW(&ctx->res->arena, OcStr);
    OC_ASSERT(stored != NULL);
    *stored = mi.const_val.str_val;
    oc_ptrmap_put(&ctx->res->expr_const_strs, &ctx->res->arena, msg, stored);
    return true;
}

OcExprInfo oc_sema_check_expr(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected) {
    return check_expr_impl(ctx, expr, expected, false);
}

OcExprInfo oc_sema_check_expr_place(OcSemaCtx *ctx, const OcExpr *expr) {
    return check_expr_impl(ctx, expr, NULL, true);
}

OcExprInfo oc_sema_check_expr_rvalue(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected) {
    OcExprInfo info = check_expr_impl(ctx, expr, expected, true);
    if (info.sym != NULL && info.sym->is_generic) {
        oc_sema_error(ctx, expr->span,
                      "generic %s '" OC_STR_FMT "' requires explicit type arguments",
                      info.sym->kind == OC_SYM_FN ? "function" : "type",
                      OC_STR_ARG(info.sym->name));
        info.type = ctx->res->types.ty_error;
    } else if (!oc_type_is_error(info.type) && oc_type_is_owning(info.type)) {
        oc_sema_consume_value(ctx, expr, &info);
    }
    return info;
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
    const OcSymbol *ts = oc_sema_expr_symbol(ctx->res, expr->as.field.target);
    return ts != NULL && ts->kind == OC_SYM_TYPE;
}

/* Finds the first subexpression of a checked initializer that is not a compile-time constant.
 * Folded scalars are constant. Beyond those, constants may combine constants with operations
 * that can never panic, so that every use of the constant yields the same value. */
static const OcExpr *find_non_constant(const OcSemaCtx *ctx, const OcExpr *expr) {
    if (expr == NULL) return NULL;
    if (oc_ptrmap_get(&ctx->res->expr_folded, expr) != NULL) return NULL;
    const OcType *ty = oc_sema_expr_type(ctx->res, expr);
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
            const OcSymbol *sym = oc_sema_expr_symbol(ctx->res, expr);
            if (sym != NULL && (sym->kind == OC_SYM_CONST || sym->kind == OC_SYM_FN)) return NULL;
            return expr;
        }

        case OC_EXPR_FIELD: {
            const OcSymbol *sym = oc_sema_expr_symbol(ctx->res, expr);
            if (sym != NULL && (sym->kind == OC_SYM_CONST || sym->kind == OC_SYM_FN)) return NULL;
            if (expr_is_type_member(ctx, expr)) return NULL; /* Enum.Variant / ErrorSet.Variant */
            /* Field of a constant aggregate */
            const OcType *tty = oc_sema_expr_type(ctx->res, expr->as.field.target);
            if (tty != NULL && (tty->kind == OC_TY_STRUCT || tty->kind == OC_TY_SLICE ||
                                tty->kind == OC_TY_ARRAY || tty->kind == OC_TY_STR)) {
                return find_non_constant(ctx, expr->as.field.target);
            }
            return expr;
        }

        case OC_EXPR_INDEX: {
            /* Element of a constant array at a constant index (checked against the length when
             * the index was folded, so the read can't panic) */
            const OcType *tty = oc_sema_expr_type(ctx->res, expr->as.index.target);
            if (tty != NULL && tty->kind == OC_TY_ARRAY &&
                oc_ptrmap_get(&ctx->res->expr_folded, expr->as.index.index) != NULL) {
                return find_non_constant(ctx, expr->as.index.target);
            }
            return expr;
        }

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
            const OcType *lt = oc_sema_expr_type(ctx->res, expr->as.binary.lhs);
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

bool oc_sema_check_const_initializer(OcSemaCtx *ctx, const OcExpr *init, OcStr name) {
    const OcExpr *bad = find_non_constant(ctx, init);
    if (bad == NULL) return true;
    oc_sema_error(ctx, bad->span,
                  "initializer of constant '" OC_STR_FMT "' is not a compile-time constant",
                  OC_STR_ARG(name));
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
