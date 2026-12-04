#include "sema/sema_internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <string.h>

/* --- Diagnostics & Unsafe Audit --- */

static void report_vdiag(OcSemaCtx *ctx, OcDiagSeverity sev, OcSpan span,
                         const char *fmt, va_list args) {
    if (sev == OC_DIAG_ERROR) {
        ctx->env->had_error = true;
    }
    if (ctx->env->diag == NULL) {
        return;
    }
    OcStrBuf buf;
    oc_strbuf_init(&buf);
    oc_strbuf_push_vfmt(&buf, fmt, args);
    oc_diag_report(ctx->env->diag, sev, ctx->mod.source, span, "%s", oc_strbuf_cstr(&buf));
    oc_strbuf_free(&buf);

    if (sev == OC_DIAG_ERROR && ctx->env->inst_stack.count > 0) {
        for (size_t i = ctx->env->inst_stack.count; i > 0; i--) {
            const OcInstStackFrame *f = &ctx->env->inst_stack.frames[i - 1u];
            oc_diag_report(ctx->env->diag, OC_DIAG_NOTE, f->source, f->span,
                           "in instantiation of '%s' requested here", f->desc);
        }
    }
}

void oc_sema_error(OcSemaCtx *ctx, OcSpan span, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    report_vdiag(ctx, OC_DIAG_ERROR, span, fmt, args);
    va_end(args);
}

void oc_sema_warning(OcSemaCtx *ctx, OcSpan span, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    report_vdiag(ctx, OC_DIAG_WARNING, span, fmt, args);
    va_end(args);
}

void oc_sema_note(OcSemaCtx *ctx, OcSpan span, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    report_vdiag(ctx, OC_DIAG_NOTE, span, fmt, args);
    va_end(args);
}

size_t oc_sema_add_unsafe_entry(OcSemaCtx *ctx, OcUnsafeKind kind, OcSpan span,
                                OcStr enclosing_fn, OcStr detail) {
    OcSemaResult *res = ctx->env->res;
    if (res->unsafe_count >= res->unsafe_cap) {
        size_t new_cap = res->unsafe_cap == 0 ? 16u : res->unsafe_cap * 2u;
        OcUnsafeEntry *next = (OcUnsafeEntry *)realloc(
            res->unsafe_entries, new_cap * sizeof(OcUnsafeEntry));
        OC_ASSERT(next != NULL);
        res->unsafe_entries = next;
        res->unsafe_cap = new_cap;
    }
    size_t idx = res->unsafe_count++;
    res->unsafe_entries[idx] = (OcUnsafeEntry){
        .kind = kind,
        .source = ctx->mod.source,
        .span = span,
        .enclosing_fn = enclosing_fn,
        .detail = detail,
        .op_flags = OC_UNSAFE_OP_NONE
    };
    return idx;
}

void oc_sema_record_unsafe_op(OcSemaCtx *ctx, uint32_t op_flag, OcSpan span, const char *desc) {
    if (ctx->fn.unsafe_depth == 0u) {
        oc_sema_error(ctx, span, "%s requires an 'unsafe' block", desc);
        return;
    }
    if (ctx->fn.has_active_unsafe_entry && ctx->fn.active_unsafe_entry_idx < ctx->env->res->unsafe_count) {
        ctx->env->res->unsafe_entries[ctx->fn.active_unsafe_entry_idx].op_flags |= op_flag;
    }
}

/* --- Type Compatibility & Smart Diagnostics --- */

bool oc_sema_is_assignable(const OcType *dst, const OcType *src) {
    if (oc_type_is_error(dst) || oc_type_is_error(src)) {
        return true;
    }
    if (src->kind == OC_TY_NORETURN) {
        return true;
    }
    if (oc_type_eq(dst, src)) {
        return true;
    }

    /* Untyped literals */
    if (src->kind == OC_TY_UNTYPED_INT && oc_type_is_int(dst)) {
        return true;
    }
    if (src->kind == OC_TY_UNTYPED_FLOAT && oc_type_is_float(dst)) {
        return true;
    }
    if (src->kind == OC_TY_NULL && dst->kind == OC_TY_OPTIONAL) {
        return true;
    }

    /* T -> ?T implicit optional lifting */
    if (dst->kind == OC_TY_OPTIONAL) {
        if (oc_sema_is_assignable(dst->as.optional.inner, src)) {
            return true;
        }
    }

    /* fn(A) -> R  ->  extern "C" fn(A) -> R: Octopus functions use the C calling convention */
    if (dst->kind == OC_TY_FN && src->kind == OC_TY_FN && dst->as.fn_type.is_c_abi &&
        !src->as.fn_type.is_c_abi && !src->as.fn_type.is_variadic && !dst->as.fn_type.is_variadic &&
        dst->as.fn_type.param_count == src->as.fn_type.param_count &&
        oc_type_eq(dst->as.fn_type.ret_type, src->as.fn_type.ret_type)) {
        bool same = true;
        for (size_t i = 0; i < dst->as.fn_type.param_count; i++) {
            if (!oc_type_eq(dst->as.fn_type.params[i], src->as.fn_type.params[i])) same = false;
        }
        if (same) return true;
    }

    /* E -> anyerror: error codes are program-wide, so any set's value is a valid `anyerror` */
    if (dst->kind == OC_TY_ANY_ERROR && src->kind == OC_TY_ERROR_SET) {
        return true;
    }

    /* T -> T ! E / !T, and E -> T ! E / !T */
    if (dst->kind == OC_TY_ERROR_UNION) {
        if (oc_sema_is_assignable(dst->as.error_union.ok_type, src)) {
            return true;
        }
        if (src->kind == OC_TY_ERROR_SET) {
            if (dst->as.error_union.err_type == NULL ||
                oc_type_eq(dst->as.error_union.err_type, src)) {
                return true;
            }
        }
        if (src->kind == OC_TY_ANY_ERROR && dst->as.error_union.err_type == NULL) {
            return true;
        }
        if (src->kind == OC_TY_ERROR_UNION &&
            oc_sema_is_assignable(dst->as.error_union.ok_type, src->as.error_union.ok_type)) {
            if (dst->as.error_union.err_type == NULL ||
                (src->as.error_union.err_type != NULL &&
                 oc_type_eq(dst->as.error_union.err_type, src->as.error_union.err_type))) {
                return true;
            }
        }
    }

    /* Mutability weakening: *mut T -> *T, [*]mut T -> [*]T, []mut T -> []T */
    if (dst->kind == OC_TY_PTR && src->kind == OC_TY_PTR &&
        !dst->as.ptr.is_mut && src->as.ptr.is_mut &&
        oc_type_eq(dst->as.ptr.elem, src->as.ptr.elem)) {
        return true;
    }
    if (dst->kind == OC_TY_MANY_PTR && src->kind == OC_TY_MANY_PTR &&
        !dst->as.ptr.is_mut && src->as.ptr.is_mut &&
        oc_type_eq(dst->as.ptr.elem, src->as.ptr.elem)) {
        return true;
    }
    if (dst->kind == OC_TY_SLICE && src->kind == OC_TY_SLICE &&
        !dst->as.ptr.is_mut && src->as.ptr.is_mut &&
        oc_type_eq(dst->as.ptr.elem, src->as.ptr.elem)) {
        return true;
    }
    if (dst->kind == OC_TY_DYN_PTR && src->kind == OC_TY_DYN_PTR &&
        !dst->as.ptr.is_mut && src->as.ptr.is_mut &&
        oc_type_eq(dst->as.ptr.elem, src->as.ptr.elem)) {
        return true;
    }

    /* Pointer to array *[N]T -> []T, *mut [N]T -> []mut T */
    if (dst->kind == OC_TY_SLICE && src->kind == OC_TY_PTR && src->as.ptr.elem->kind == OC_TY_ARRAY &&
        oc_type_eq(dst->as.ptr.elem, src->as.ptr.elem->as.array.elem) &&
        (!dst->as.ptr.is_mut || src->as.ptr.is_mut)) {
        return true;
    }

    /* Fixed array [N]T -> []T (or []mut T; mutability checked separately by caller) */
    if (dst->kind == OC_TY_SLICE && src->kind == OC_TY_ARRAY &&
        oc_type_eq(dst->as.ptr.elem, src->as.array.elem)) {
        return true;
    }

    return false;
}

void oc_sema_report_type_mismatch(OcSemaCtx *ctx, OcSpan span, const char *context,
                                  const OcType *expected, const OcType *actual) {
    if (oc_type_is_error(expected) || oc_type_is_error(actual)) {
        return;
    }
    const char *exp_s = oc_type_to_cstr(&ctx->env->res->arena, expected);
    const char *act_s = oc_type_to_cstr(&ctx->env->res->arena, actual);

    /* Unwrapping optional ?T -> T */
    if (actual->kind == OC_TY_OPTIONAL && oc_sema_is_assignable(expected, actual->as.optional.inner)) {
        oc_sema_error(ctx, span,
                      "mismatched types in %s: cannot use optional '%s' as '%s'; "
                      "unwrap with 'if let', 'orelse', or a null check",
                      context, act_s, exp_s);
        return;
    }

    /* Unwrapping error union T ! E -> T */
    if (actual->kind == OC_TY_ERROR_UNION &&
        oc_sema_is_assignable(expected, actual->as.error_union.ok_type)) {
        oc_sema_error(ctx, span,
                      "mismatched types in %s: cannot use error union '%s' as '%s'; "
                      "handle with 'try' or 'catch'",
                      context, act_s, exp_s);
        return;
    }

    /* Mutability upgrade: *T -> *mut T or []T -> []mut T */
    if (((expected->kind == OC_TY_PTR && actual->kind == OC_TY_PTR) ||
         (expected->kind == OC_TY_SLICE && actual->kind == OC_TY_SLICE) ||
         (expected->kind == OC_TY_MANY_PTR && actual->kind == OC_TY_MANY_PTR)) &&
        expected->as.ptr.is_mut && !actual->as.ptr.is_mut &&
        oc_type_eq(expected->as.ptr.elem, actual->as.ptr.elem)) {
        oc_sema_error(ctx, span,
                      "mismatched mutability in %s: cannot pass immutable '%s' where mutable '%s' is expected",
                      context, act_s, exp_s);
        return;
    }

    /* Strict numeric mismatch -> explicit cast fix-it */
    if (oc_type_is_numeric(expected) && oc_type_is_numeric(actual)) {
        oc_sema_error(ctx, span,
                      "mismatched types in %s: expected '%s', found '%s'; "
                      "consider explicit cast 'as %s'",
                      context, exp_s, act_s, exp_s);
        return;
    }

    /* Non-null pointer given null */
    if (actual->kind == OC_TY_NULL && expected->kind == OC_TY_PTR) {
        oc_sema_error(ctx, span,
                      "mismatched types in %s: pointer '%s' is non-null; use '?%s' for a nullable pointer",
                      context, exp_s, exp_s);
        return;
    }

    oc_sema_error(ctx, span, "mismatched types in %s: expected '%s', found '%s'",
                  context, exp_s, act_s);
}

static void format_unsafe_ops(uint32_t flags, OcStrBuf *out) {
    if (flags == OC_UNSAFE_OP_NONE) {
        oc_strbuf_push_cstr(out, "none");
        return;
    }
    bool first = true;
    struct {
        uint32_t bit;
        const char *label;
    } ops[] = {
        { OC_UNSAFE_OP_EXTERN_CALL, "extern-call" },
        { OC_UNSAFE_OP_RAW_DEREF,   "raw-ptr-deref" },
        { OC_UNSAFE_OP_RAW_INDEX,   "raw-ptr-index" },
        { OC_UNSAFE_OP_PTR_ARITH,   "ptr-arith" },
        { OC_UNSAFE_OP_PTR_CAST,    "unchecked-cast" },
        { OC_UNSAFE_OP_UNION_READ,  "union-read" }
    };
    for (size_t i = 0; i < OC_ARRAY_LEN(ops); i++) {
        if ((flags & ops[i].bit) != 0u) {
            if (!first) oc_strbuf_push_cstr(out, ", ");
            oc_strbuf_push_cstr(out, ops[i].label);
            first = false;
        }
    }
}

void oc_sema_format_unsafe_audit(const OcSemaResult *res, OcStrBuf *out) {
    OC_ASSERT(res != NULL);
    OC_ASSERT(out != NULL);

    const OcSourceFile *src = res->module != NULL ? res->module->source : NULL;
    size_t block_count = 0;
    size_t extern_count = 0;
    for (size_t i = 0; i < res->unsafe_count; i++) {
        if (res->unsafe_entries[i].kind == OC_UNSAFE_BLOCK) {
            block_count++;
        } else {
            extern_count++;
        }
    }

    oc_strbuf_push_fmt(out, "Unsafe Audit: %s (%zu unsafe block%s, %zu extern %s)\n",
                       src != NULL ? src->path : "<module>",
                       block_count, block_count == 1u ? "" : "s",
                       extern_count, extern_count == 1u ? "boundary" : "boundaries");

    for (size_t i = 0; i < res->unsafe_count; i++) {
        const OcUnsafeEntry *e = &res->unsafe_entries[i];
        const OcSourceFile *esrc = e->source != NULL ? e->source : src;
        OcLineCol lc = esrc != NULL ? oc_source_line_col(esrc, e->span.start)
                                    : (OcLineCol){ .line = 0, .col = 0 };
        oc_strbuf_push_fmt(out, "  %s:%" PRIu32 ":%" PRIu32 " ",
                           esrc != NULL ? esrc->path : "<module>", lc.line, lc.col);
        switch (e->kind) {
            case OC_UNSAFE_BLOCK:
                oc_strbuf_push_fmt(out, "[unsafe block] in fn '" OC_STR_FMT "' (ops: ",
                                   OC_STR_ARG(e->enclosing_fn));
                format_unsafe_ops(e->op_flags, out);
                oc_strbuf_push_cstr(out, ")\n");
                break;
            case OC_UNSAFE_EXTERN_FN:
                oc_strbuf_push_fmt(out, "[extern fn] " OC_STR_FMT "\n",
                                   OC_STR_ARG(e->detail));
                break;
            case OC_UNSAFE_EXTERN_STRUCT:
                oc_strbuf_push_fmt(out, "[extern struct] " OC_STR_FMT "\n",
                                   OC_STR_ARG(e->detail));
                break;
        }
    }
}

void oc_sema_print_unsafe_audit(const OcSemaResult *res, FILE *stream) {
    OC_ASSERT(res != NULL);
    OC_ASSERT(stream != NULL);
    OcStrBuf buf;
    oc_strbuf_init(&buf);
    oc_sema_format_unsafe_audit(res, &buf);
    fwrite(oc_strbuf_cstr(&buf), 1u, buf.len, stream);
    oc_strbuf_free(&buf);
}

/* --- Operator & Typo Diagnostics --- */

/* `a == b` / `a < b` on two values of a type the operator is not defined for */
void oc_sema_report_operator_not_defined(OcSemaCtx *ctx, OcSpan span, const char *op, const OcType *ty) {
    const char *ty_s = oc_type_to_cstr(&ctx->env->res->arena, ty);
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

/* --- Typo Suggestion Helpers --- */

void oc_sema_report_unknown_struct_field(OcSemaCtx *ctx, OcSpan span,
                                        const OcStructInfo *si, OcStr field_name) {
    OcStr *names = NULL;
    if (si->field_count > 0) {
        names = OC_ARENA_NEW_ARRAY(&ctx->env->res->arena, OcStr, si->field_count);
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

void oc_sema_report_unknown_struct_method(OcSemaCtx *ctx, OcSpan span,
                                         const OcStructInfo *si, OcStr method_name) {
    OcStr *names = NULL;
    if (si->method_count > 0) {
        names = OC_ARENA_NEW_ARRAY(&ctx->env->res->arena, OcStr, si->method_count);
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

void oc_sema_report_unknown_enum_variant(OcSemaCtx *ctx, OcSpan span,
                                        const OcEnumInfo *ei, OcStr vname) {
    OcStr *names = NULL;
    if (ei->variant_count > 0) {
        names = OC_ARENA_NEW_ARRAY(&ctx->env->res->arena, OcStr, ei->variant_count);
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

void oc_sema_report_unknown_error_variant(OcSemaCtx *ctx, OcSpan span,
                                         const OcErrorSetInfo *ei, OcStr vname) {
    OcStr *names = NULL;
    if (ei->variant_count > 0) {
        names = OC_ARENA_NEW_ARRAY(&ctx->env->res->arena, OcStr, ei->variant_count);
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

