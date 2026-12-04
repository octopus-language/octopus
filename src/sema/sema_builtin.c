#include "sema/sema_internal.h"
#include "sema/comptime.h"

#include <string.h>

/*
 * Builtins that run at run time (as opposed to the `comptime` reflection builtins in
 * comptime.c): `@error_name`, the memory and bit intrinsics, checked arithmetic, `@trap`,
 * `@likely` / `@unlikely` and `@bit_cast`. Each one is type-checked here; lowering reads the
 * argument types from the expression side table.
 */

static bool is_named(const OcExpr *expr, const char *name) {
    return oc_str_eq_cstr(expr->as.builtin.name.name, name);
}

bool oc_sema_is_runtime_builtin(OcStr name) {
    static const char *const names[] = {
        "error_name", "memcpy", "memset", "popcount", "clz", "ctz", "bswap",
        "add_overflow", "sub_overflow", "mul_overflow", "trap", "likely", "unlikely", "bit_cast",
        "format"
    };
    for (size_t i = 0; i < OC_ARRAY_LEN(names); i++) {
        if (oc_str_eq_cstr(name, names[i])) return true;
    }
    return false;
}

static bool expect_args(OcSemaCtx *ctx, const OcExpr *expr, size_t want, const char *usage) {
    if (expr->as.builtin.arg_count != want ||
        (expr->as.builtin.type_arg != NULL && !is_named(expr, "bit_cast"))) {
        oc_sema_error(ctx, expr->span, "'@" OC_STR_FMT "' expects %s",
                      OC_STR_ARG(expr->as.builtin.name.name), usage);
        for (size_t i = 0; i < expr->as.builtin.arg_count; i++) {
            (void)oc_sema_check_expr_rvalue(ctx, expr->as.builtin.args[i], NULL);
        }
        return false;
    }
    return true;
}

/* An integer operand; untyped literals default to their natural type */
static OcType *check_int_operand(OcSemaCtx *ctx, const OcExpr *arg, OcType *expected, const char *what) {
    OcTypeTable *tt = &ctx->env->res->types;
    OcExprInfo info = oc_sema_check_expr_rvalue(ctx, arg, expected != NULL && oc_type_is_concrete_int(expected)
                                                              ? expected : NULL);
    if (oc_type_is_error(info.type)) return tt->ty_error;
    OcType *t = oc_sema_default_type(ctx, info.type);
    if (!oc_type_is_concrete_int(t)) {
        oc_sema_error(ctx, arg->span, "%s expects an integer, found '%s'", what,
                      oc_type_to_cstr(&ctx->env->res->arena, info.type));
        return tt->ty_error;
    }
    if (expected == NULL && info.type->kind == OC_TY_UNTYPED_INT) {
        (void)oc_sema_check_coerce(ctx, arg, &info, t, what);
    }
    return t;
}

static OcExpr *synth_expr(OcSemaCtx *ctx, OcExprKind kind, OcSpan span) {
    OcExpr *e = (OcExpr *)oc_arena_alloc_zero(&ctx->env->res->arena, sizeof(OcExpr));
    OC_ASSERT(e != NULL);
    e->kind = kind;
    e->span = span;
    return e;
}

/* `@format(w, f, args)` (std.fmt only): writes `f` to the writer `w` with each `{}` replaced
 * by the next element of the tuple `args` (or by `args` itself when it is not a tuple). Each
 * element must implement `Format`; the check builds one `args.i.format(w)` call per element,
 * which lowering runs between the literal pieces of `f`. */
static void check_format_builtin(OcSemaCtx *ctx, const OcExpr *expr, OcExprInfo *out) {
    OcTypeTable *tt = &ctx->env->res->types;
    OcArena *ar = &ctx->env->res->arena;
    out->type = tt->ty_bool;
    if (!oc_str_eq_cstr(ctx->mod.prefix, "std__fmt__")) {
        oc_sema_error(ctx, expr->span, "'@format' is internal to std.fmt; call 'fmt.print' or 'fmt.write'");
        return;
    }
    if (!expect_args(ctx, expr, 3u, "a writer, a format string and the arguments")) return;
    const OcExpr *w = expr->as.builtin.args[0];
    const OcExpr *f = expr->as.builtin.args[1];
    const OcExpr *args = expr->as.builtin.args[2];
    if (w->kind != OC_EXPR_IDENT || args->kind != OC_EXPR_IDENT) {
        oc_sema_error(ctx, expr->span, "'@format' takes the writer and the arguments as variables");
        return;
    }
    OcExprInfo wi = oc_sema_check_expr_rvalue(ctx, w, NULL);
    OcExprInfo fi = oc_sema_check_expr_rvalue(ctx, f, tt->ty_str);
    (void)oc_sema_check_coerce(ctx, f, &fi, tt->ty_str, "format string");
    OcExprInfo ai = oc_sema_check_expr_rvalue(ctx, args, NULL);
    if (oc_type_is_error(wi.type) || oc_type_is_error(ai.type)) return;

    OcType *at = ai.type;
    bool is_tuple = at->kind == OC_TY_STRUCT && at->as.struct_info->is_tuple;
    size_t n = is_tuple ? at->as.struct_info->field_count : 1u;
    const OcExpr **parts = n > 0 ? (const OcExpr **)oc_arena_alloc_zero(ar, n * sizeof(OcExpr *)) : NULL;
    for (size_t i = 0; i < n; i++) {
        OcType *et = is_tuple ? at->as.struct_info->fields[i].type : at;
        OcImplInfo *impl = NULL;
        const OcMethodInfo *m = NULL;
        if (!oc_sema_find_impl_method(ctx, et, OC_STR_LIT("format"), expr->span, &impl, &m) ||
            !oc_str_eq_cstr(impl->iface->name, "Format")) {
            oc_sema_error(ctx, args->span, "cannot format a value of type '%s': it does not implement 'fmt.Format'",
                          oc_type_to_cstr(ar, et));
            return;
        }
        OcExpr *recv = synth_expr(ctx, OC_EXPR_IDENT, args->span);
        recv->as.ident = args->as.ident;
        if (is_tuple) {
            OcExpr *field = synth_expr(ctx, OC_EXPR_FIELD, args->span);
            field->as.field.target = recv;
            field->as.field.field = (OcIdent){ at->as.struct_info->fields[i].name, args->span };
            recv = field;
        }
        OcExpr *member = synth_expr(ctx, OC_EXPR_FIELD, args->span);
        member->as.field.target = recv;
        member->as.field.field = (OcIdent){ OC_STR_LIT("format"), args->span };
        OcExpr *warg = synth_expr(ctx, OC_EXPR_IDENT, w->span);
        warg->as.ident = w->as.ident;
        OcExpr **cargs = (OcExpr **)oc_arena_alloc_zero(ar, sizeof(OcExpr *));
        OC_ASSERT(cargs != NULL);
        cargs[0] = warg;
        OcExpr *call = synth_expr(ctx, OC_EXPR_CALL, args->span);
        call->as.call.callee = member;
        call->as.call.args = cargs;
        call->as.call.arg_count = 1u;
        OcExprInfo ci = oc_sema_check_expr_rvalue(ctx, call, tt->ty_bool);
        if (oc_type_is_error(ci.type)) return;
        parts[i] = call;
    }
    OcExprRes *er = oc_sema_expr_res_mut(ctx->env->res, expr);
    er->format_parts = parts;
    er->format_part_count = n;
}

/* Checks the constant format string `f` of a call to an `@format` function against the
 * number of values in `args` (a tuple, or one value) */
void oc_sema_check_format_call(OcSemaCtx *ctx, const OcExpr *call) {
    const OcSymbol *sym = oc_sema_expr_symbol(ctx->env->res, call->as.call.callee);
    if (sym == NULL || sym->kind != OC_SYM_FN || sym->item_decl == NULL) return;
    const OcItem *item = sym->item_decl;
    bool is_format = false;
    for (size_t a = 0; a < item->attr_count; a++) {
        if (oc_str_eq_cstr(item->attrs[a].name.name, "format")) is_format = true;
    }
    size_t argc = call->as.call.arg_count;
    if (!is_format || argc < 2u) return;
    const OcExpr *f = call->as.call.args[argc - 2u];
    const OcExpr *args = call->as.call.args[argc - 1u];
    while (f->kind == OC_EXPR_GROUP) f = f->as.group.inner;
    OcStr text = OC_STR_LIT("");
    bool have_text = false;
    if (f->kind == OC_EXPR_STRING_LIT) {
        text = oc_comptime_decode_str_lit(&ctx->env->res->arena, f->as.lit_text);
        have_text = true;
    } else {
        const OcExprRes *fr = oc_sema_expr_res(ctx->env->res, f);
        const OcSymbol *fsym = oc_sema_expr_symbol(ctx->env->res, f);
        if (fr != NULL && fr->is_folded && fr->const_val.kind == OC_CONST_STR) {
            text = fr->const_val.str_val;
            have_text = true;
        } else if (fr != NULL && fr->has_const_str) {
            text = fr->const_str;
            have_text = true;
        } else if (fsym != NULL && fsym->kind == OC_SYM_CONST &&
                   fsym->const_val.kind == OC_CONST_STR) {
            text = fsym->const_val.str_val;
            have_text = true;
        }
    }
    if (!have_text) return; /* a run-time format string is not checked */
    size_t holes = 0;
    for (size_t i = 0; i < text.len; i++) {
        char ch = text.data[i];
        if (ch == '{') {
            if (i + 1u < text.len && text.data[i + 1u] == '{') { i++; continue; }
            if (i + 1u < text.len && text.data[i + 1u] == '}') { holes++; i++; continue; }
            oc_sema_error(ctx, f->span, "invalid format string: '{' at byte %zu must be followed by '}' "
                          "(write '{{' for a literal brace)", i);
            return;
        }
        if (ch == '}') {
            if (i + 1u < text.len && text.data[i + 1u] == '}') { i++; continue; }
            oc_sema_error(ctx, f->span, "invalid format string: unmatched '}' at byte %zu (write '}}' for a literal brace)", i);
            return;
        }
    }
    const OcExprRes *ar = oc_sema_expr_res(ctx->env->res, args);
    const OcType *at = ar != NULL ? ar->type : NULL;
    if (at == NULL || oc_type_is_error(at)) return;
    size_t n = (at->kind == OC_TY_STRUCT && at->as.struct_info->is_tuple) ? at->as.struct_info->field_count : 1u;
    if (n != holes) {
        oc_sema_error(ctx, args->span, "the format string has %zu '{}' placeholder%s but %zu value%s %s given",
                      holes, holes == 1u ? "" : "s", n, n == 1u ? "" : "s", n == 1u ? "is" : "are");
        if (n == 1u && holes != 1u) {
            oc_sema_note(ctx, args->span, "pass several values as a tuple: '(a, b)'; no values: '()'");
        }
    }
}

static bool is_bit_castable(const OcType *t) {
    return oc_type_is_concrete_int(t) || t->kind == OC_TY_F32 || t->kind == OC_TY_F64;
}

bool oc_sema_check_runtime_builtin(OcSemaCtx *ctx, const OcExpr *expr, OcType *expected,
                                   OcExprInfo *out) {
    OcStr name = expr->as.builtin.name.name;
    if (!oc_sema_is_runtime_builtin(name)) return false;
    OcTypeTable *tt = &ctx->env->res->types;
    OcArena *ar = &ctx->env->res->arena;
    out->type = tt->ty_error;

    if (is_named(expr, "format")) {
        check_format_builtin(ctx, expr, out);
        return true;
    }

    if (is_named(expr, "error_name")) {
        out->type = tt->ty_str;
        if (!expect_args(ctx, expr, 1u, "one error value")) return true;
        const OcExpr *arg = expr->as.builtin.args[0];
        OcExprInfo info = oc_sema_check_expr_rvalue(ctx, arg, NULL);
        if (!oc_type_is_error(info.type) && info.type->kind != OC_TY_ERROR_SET &&
            info.type->kind != OC_TY_ANY_ERROR) {
            oc_sema_error(ctx, arg->span, "'@error_name' expects an error value, found '%s'",
                          oc_type_to_cstr(ar, info.type));
            if (info.type->kind == OC_TY_ERROR_UNION) {
                oc_sema_note(ctx, arg->span, "take the error out first: 'x catch |e| @error_name(e)'");
            }
        }
        return true;
    }

    if (is_named(expr, "memcpy") || is_named(expr, "memset")) {
        bool cpy = is_named(expr, "memcpy");
        out->type = tt->ty_void;
        if (!expect_args(ctx, expr, 2u, cpy ? "a destination slice and a source slice of the same length"
                                            : "a destination slice and a value")) {
            return true;
        }
        const OcExpr *dst = expr->as.builtin.args[0];
        OcExprInfo di = oc_sema_check_expr_rvalue(ctx, dst, NULL);
        if (oc_type_is_error(di.type)) {
            (void)oc_sema_check_expr_rvalue(ctx, expr->as.builtin.args[1], NULL);
            return true;
        }
        OcType *dty = di.type;
        if (dty->kind == OC_TY_PTR && dty->as.ptr.elem->kind == OC_TY_ARRAY && dty->as.ptr.is_mut) {
            dty = oc_type_slice(tt, dty->as.ptr.elem->as.array.elem, true);
            (void)oc_sema_check_coerce(ctx, dst, &di, dty, "'@memcpy' destination");
        }
        if (dty->kind != OC_TY_SLICE || !dty->as.ptr.is_mut) {
            oc_sema_error(ctx, dst->span, "'@" OC_STR_FMT "' destination must be a mutable slice ('[]mut T'), found '%s'",
                          OC_STR_ARG(name), oc_type_to_cstr(ar, di.type));
            (void)oc_sema_check_expr_rvalue(ctx, expr->as.builtin.args[1], NULL);
            return true;
        }
        OcType *elem = dty->as.ptr.elem;
        if (oc_type_is_owning(elem)) {
            oc_sema_error(ctx, dst->span, "'@" OC_STR_FMT "' cannot copy elements of owning type '%s'",
                          OC_STR_ARG(name), oc_type_to_cstr(ar, elem));
        }
        const OcExpr *src = expr->as.builtin.args[1];
        OcType *want = cpy ? oc_type_slice(tt, elem, false) : elem;
        OcExprInfo si = oc_sema_check_expr_rvalue(ctx, src, want);
        (void)oc_sema_check_coerce(ctx, src, &si, want, cpy ? "'@memcpy' source" : "'@memset' value");
        return true;
    }

    if (is_named(expr, "popcount") || is_named(expr, "clz") || is_named(expr, "ctz")) {
        out->type = tt->ty_u32;
        if (!expect_args(ctx, expr, 1u, "one integer")) return true;
        (void)check_int_operand(ctx, expr->as.builtin.args[0], NULL, "this builtin");
        return true;
    }

    if (is_named(expr, "bswap")) {
        if (!expect_args(ctx, expr, 1u, "one integer")) return true;
        out->type = check_int_operand(ctx, expr->as.builtin.args[0], expected, "'@bswap'");
        return true;
    }

    if (is_named(expr, "add_overflow") || is_named(expr, "sub_overflow") || is_named(expr, "mul_overflow")) {
        if (!expect_args(ctx, expr, 2u, "two integers of the same type")) return true;
        OcExprInfo a = oc_sema_check_expr_rvalue(ctx, expr->as.builtin.args[0], NULL);
        OcExprInfo b = oc_sema_check_expr_rvalue(ctx, expr->as.builtin.args[1], NULL);
        if (oc_type_is_error(a.type) || oc_type_is_error(b.type)) return true;
        OcType *t = NULL;
        if (oc_type_is_concrete_int(a.type)) t = a.type;
        else if (oc_type_is_concrete_int(b.type)) t = b.type;
        else if (a.type->kind == OC_TY_UNTYPED_INT && b.type->kind == OC_TY_UNTYPED_INT) t = tt->ty_i64;
        if (t == NULL) {
            oc_sema_error(ctx, expr->span, "'@" OC_STR_FMT "' expects two integers, found '%s' and '%s'",
                          OC_STR_ARG(name), oc_type_to_cstr(ar, a.type), oc_type_to_cstr(ar, b.type));
            return true;
        }
        (void)oc_sema_check_coerce(ctx, expr->as.builtin.args[0], &a, t, "checked arithmetic operand");
        (void)oc_sema_check_coerce(ctx, expr->as.builtin.args[1], &b, t, "checked arithmetic operand");
        OcType *elems[2] = { t, tt->ty_bool };
        out->type = oc_sema_tuple_type(ctx, elems, 2u);
        return true;
    }

    if (is_named(expr, "trap")) {
        out->type = tt->ty_noreturn;
        (void)expect_args(ctx, expr, 0u, "no arguments");
        ctx->fn.narrow.terminated = true;
        return true;
    }

    if (is_named(expr, "likely") || is_named(expr, "unlikely")) {
        out->type = tt->ty_bool;
        if (!expect_args(ctx, expr, 1u, "one 'bool' condition")) return true;
        OcExprInfo c = oc_sema_check_expr_rvalue(ctx, expr->as.builtin.args[0], tt->ty_bool);
        (void)oc_sema_check_coerce(ctx, expr->as.builtin.args[0], &c, tt->ty_bool, "branch hint");
        return true;
    }

    if (is_named(expr, "bit_cast")) {
        if (expr->as.builtin.type_arg == NULL || expr->as.builtin.arg_count != 1u) {
            oc_sema_error(ctx, expr->span, "'@bit_cast' expects a target type and a value: '@bit_cast(u64, x)'");
            for (size_t i = 0; i < expr->as.builtin.arg_count; i++) {
                (void)oc_sema_check_expr_rvalue(ctx, expr->as.builtin.args[i], NULL);
            }
            return true;
        }
        OcType *to = oc_sema_resolve_type(ctx, expr->as.builtin.type_arg);
        const OcExpr *arg = expr->as.builtin.args[0];
        OcExprInfo info = oc_sema_check_expr_rvalue(ctx, arg, NULL);
        out->type = to;
        if (oc_type_is_error(to) || oc_type_is_error(info.type)) return true;
        OcType *from = info.type;
        if (from->kind == OC_TY_UNTYPED_INT || from->kind == OC_TY_UNTYPED_FLOAT) {
            oc_sema_error(ctx, arg->span, "'@bit_cast' needs a value of known size; give the literal a type ('1.5 as f64')");
            return true;
        }
        if (!is_bit_castable(to) || !is_bit_castable(from)) {
            oc_sema_error(ctx, expr->span, "'@bit_cast' converts between integer and float types, not '%s' to '%s'",
                          oc_type_to_cstr(ar, from), oc_type_to_cstr(ar, to));
            oc_sema_note(ctx, expr->span, "pointers convert with 'as' inside 'unsafe'");
            return true;
        }
        uint64_t fs = 0, fa = 0, ts = 0, ta = 0;
        (void)oc_type_layout(from, &fs, &fa);
        (void)oc_type_layout(to, &ts, &ta);
        if (fs != ts) {
            oc_sema_error(ctx, expr->span, "'@bit_cast' from '%s' (%llu bytes) to '%s' (%llu bytes): the sizes differ",
                          oc_type_to_cstr(ar, from), (unsigned long long)fs,
                          oc_type_to_cstr(ar, to), (unsigned long long)ts);
        }
        return true;
    }
    return false;
}
