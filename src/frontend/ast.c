#include "frontend/ast.h"

#include <inttypes.h>
#include <string.h>

void oc_module_init(OcModule *mod, const OcSourceFile *source) {
    OC_ASSERT(mod != NULL);
    oc_arena_init(&mod->arena, OC_ARENA_DEFAULT_BLOCK_SIZE);
    mod->source = source;
    mod->items = NULL;
    mod->item_count = 0;
}

void oc_module_destroy(OcModule *mod) {
    if (mod == NULL) {
        return;
    }
    oc_arena_destroy(&mod->arena);
    mod->source = NULL;
    mod->items = NULL;
    mod->item_count = 0;
}

const char *oc_unary_op_str(OcUnaryOp op) {
    switch (op) {
        case OC_UNARY_NEG:      return "-";
        case OC_UNARY_POS:      return "+";
        case OC_UNARY_BIT_NOT:  return "~";
        case OC_UNARY_LOG_NOT:  return "!";
        case OC_UNARY_ADDR:     return "&";
        case OC_UNARY_ADDR_MUT: return "&mut";
        case OC_UNARY_TRY:      return "try";
    }
    return "?";
}

const char *oc_binary_op_str(OcBinaryOp op) {
    switch (op) {
        case OC_BIN_ADD:      return "+";
        case OC_BIN_SUB:      return "-";
        case OC_BIN_MUL:      return "*";
        case OC_BIN_DIV:      return "/";
        case OC_BIN_MOD:      return "%";
        case OC_BIN_WRAP_ADD: return "+%";
        case OC_BIN_WRAP_SUB: return "-%";
        case OC_BIN_WRAP_MUL: return "*%";
        case OC_BIN_SHL:      return "<<";
        case OC_BIN_SHR:      return ">>";
        case OC_BIN_BIT_AND:  return "&";
        case OC_BIN_BIT_XOR:  return "^";
        case OC_BIN_BIT_OR:   return "|";
        case OC_BIN_EQ:       return "==";
        case OC_BIN_NEQ:      return "!=";
        case OC_BIN_LT:       return "<";
        case OC_BIN_LE:       return "<=";
        case OC_BIN_GT:       return ">";
        case OC_BIN_GE:       return ">=";
        case OC_BIN_LOG_AND:  return "and";
        case OC_BIN_LOG_OR:   return "or";
    }
    return "?";
}

const char *oc_assign_op_str(OcAssignOp op) {
    switch (op) {
        case OC_ASSIGN_EQ:      return "=";
        case OC_ASSIGN_ADD:     return "+=";
        case OC_ASSIGN_SUB:     return "-=";
        case OC_ASSIGN_MUL:     return "*=";
        case OC_ASSIGN_DIV:     return "/=";
        case OC_ASSIGN_MOD:     return "%=";
        case OC_ASSIGN_BIT_AND: return "&=";
        case OC_ASSIGN_BIT_OR:  return "|=";
        case OC_ASSIGN_BIT_XOR: return "^=";
        case OC_ASSIGN_SHL:     return "<<=";
        case OC_ASSIGN_SHR:     return ">>=";
    }
    return "?";
}

/* --- AST Dump ---
 *
 * One node per line, children indented by two spaces. Every item, statement, expression,
 * match arm, field, variant and attribute line ends with its byte span (`@start..end`).
 * The dump prints every field `oc_ast_module_equal` compares, so two parsers agree on a
 * module exactly when their dumps are identical (identifier and type-node spans are left
 * out; diagnostics cover them). */

static void print_indent(FILE *out, int depth) {
    for (int i = 0; i < depth; i++) {
        fputs("  ", out);
    }
}

static void end_line(FILE *out, OcSpan span) {
    fprintf(out, " @%" PRIu32 "..%" PRIu32 "\n", span.start, span.end);
}

static void dump_expr(const OcExpr *expr, FILE *out, int depth);
static void dump_stmt(const OcStmt *stmt, FILE *out, int depth);
static void dump_item(const OcItem *item, FILE *out, int depth);

static void dump_type_inline(const OcTypeNode *ty, FILE *out);
static void dump_expr_inline(const OcExpr *expr, FILE *out);

static void dump_generic_params_inline(const OcGenericParam *gp, size_t count, FILE *out) {
    if (count == 0) return;
    fputc('[', out);
    for (size_t i = 0; i < count; i++) {
        if (i > 0) fputs(", ", out);
        if (gp[i].kind == OC_GPARAM_CONST) {
            fprintf(out, "const " OC_STR_FMT ": ", OC_STR_ARG(gp[i].name.name));
            dump_type_inline(gp[i].value_type, out);
        } else {
            fprintf(out, OC_STR_FMT, OC_STR_ARG(gp[i].name.name));
            for (size_t b = 0; b < gp[i].bound_count; b++) {
                fputs(b == 0 ? ": " : " + ", out);
                dump_type_inline(gp[i].bounds[b], out);
            }
        }
    }
    fputc(']', out);
}

static void dump_generic_args_inline(const OcGenericArg *args, size_t count, FILE *out) {
    if (count == 0) return;
    fputc('[', out);
    for (size_t i = 0; i < count; i++) {
        if (i > 0) fputs(", ", out);
        if (args[i].is_type) {
            dump_type_inline(args[i].type_node, out);
        } else {
            fputs("expr(", out);
            dump_expr_inline(args[i].expr_node, out);
            fputc(')', out);
        }
    }
    fputc(']', out);
}

static void dump_type_inline(const OcTypeNode *ty, FILE *out) {
    if (ty == NULL) {
        fputs("void", out);
        return;
    }
    switch (ty->kind) {
        case OC_TYPE_NAMED:
            for (size_t i = 0; i < ty->as.named.segment_count; i++) {
                if (i > 0) fputc('.', out);
                fprintf(out, OC_STR_FMT, OC_STR_ARG(ty->as.named.segments[i].name));
            }
            break;
        case OC_TYPE_INSTANCE:
            for (size_t i = 0; i < ty->as.instance.segment_count; i++) {
                if (i > 0) fputc('.', out);
                fprintf(out, OC_STR_FMT, OC_STR_ARG(ty->as.instance.segments[i].name));
            }
            dump_generic_args_inline(ty->as.instance.args, ty->as.instance.arg_count, out);
            break;
        case OC_TYPE_PTR:
            fputs(ty->as.ptr.is_mut ? "*mut " : "*", out);
            dump_type_inline(ty->as.ptr.elem, out);
            break;
        case OC_TYPE_MANY_PTR:
            fputs(ty->as.ptr.is_mut ? "[*]mut " : "[*]", out);
            dump_type_inline(ty->as.ptr.elem, out);
            break;
        case OC_TYPE_SLICE:
            fputs(ty->as.ptr.is_mut ? "[]mut " : "[]", out);
            dump_type_inline(ty->as.ptr.elem, out);
            break;
        case OC_TYPE_ARRAY:
            fputc('[', out);
            dump_expr_inline(ty->as.array.len_expr, out);
            fputc(']', out);
            dump_type_inline(ty->as.array.elem, out);
            break;
        case OC_TYPE_OPTIONAL:
            fputc('?', out);
            dump_type_inline(ty->as.optional.inner, out);
            break;
        case OC_TYPE_ERROR_UNION:
            if (ty->as.error_union.err_type == NULL) {
                fputc('!', out);
                dump_type_inline(ty->as.error_union.ok_type, out);
            } else {
                dump_type_inline(ty->as.error_union.ok_type, out);
                fputs(" ! ", out);
                dump_type_inline(ty->as.error_union.err_type, out);
            }
            break;
        case OC_TYPE_FN:
            fputs(ty->as.fn_type.is_c_abi ? "extern \"C\" fn(" : "fn(", out);
            for (size_t i = 0; i < ty->as.fn_type.param_count; i++) {
                if (i > 0) fputs(", ", out);
                dump_type_inline(ty->as.fn_type.params[i], out);
            }
            fputs(") -> ", out);
            dump_type_inline(ty->as.fn_type.ret_type, out);
            break;
        case OC_TYPE_DYN:
            fputs("dyn ", out);
            dump_type_inline(ty->as.dyn_type.iface, out);
            break;
        case OC_TYPE_TUPLE:
            fputc('(', out);
            for (size_t i = 0; i < ty->as.tuple.count; i++) {
                if (i > 0) fputs(", ", out);
                dump_type_inline(ty->as.tuple.elems[i], out);
            }
            fputs(ty->as.tuple.count == 1u ? ",)" : ")", out);
            break;
    }
}

static void dump_exprs_inline(OcExpr *const *exprs, size_t count, FILE *out) {
    for (size_t i = 0; i < count; i++) {
        if (i > 0) fputs(", ", out);
        dump_expr_inline(exprs[i], out);
    }
}

/* A compact one-line form for expressions inside types, generic arguments and patterns.
 * Every composite is parenthesized, so the tree shape is unambiguous. */
static void dump_expr_inline(const OcExpr *expr, FILE *out) {
    if (expr == NULL) {
        fputs("<none>", out);
        return;
    }
    switch (expr->kind) {
        case OC_EXPR_INT_LIT:
        case OC_EXPR_FLOAT_LIT:
        case OC_EXPR_CHAR_LIT:
        case OC_EXPR_STRING_LIT:
            fprintf(out, OC_STR_FMT, OC_STR_ARG(expr->as.lit_text));
            break;
        case OC_EXPR_BOOL_LIT:
            fputs(expr->as.bool_val ? "true" : "false", out);
            break;
        case OC_EXPR_NULL_LIT:
            fputs("null", out);
            break;
        case OC_EXPR_SELF:
            fputs("self", out);
            break;
        case OC_EXPR_UNREACHABLE:
            fputs("unreachable", out);
            break;
        case OC_EXPR_IDENT:
            fprintf(out, OC_STR_FMT, OC_STR_ARG(expr->as.ident.name));
            break;
        case OC_EXPR_UNARY:
            fprintf(out, "(%s ", oc_unary_op_str(expr->as.unary.op));
            dump_expr_inline(expr->as.unary.operand, out);
            fputc(')', out);
            break;
        case OC_EXPR_BINARY:
            fputc('(', out);
            dump_expr_inline(expr->as.binary.lhs, out);
            fprintf(out, " %s ", oc_binary_op_str(expr->as.binary.op));
            dump_expr_inline(expr->as.binary.rhs, out);
            fputc(')', out);
            break;
        case OC_EXPR_CAST:
            fputc('(', out);
            dump_expr_inline(expr->as.cast_expr.expr, out);
            fputs(" as ", out);
            dump_type_inline(expr->as.cast_expr.target_type, out);
            fputc(')', out);
            break;
        case OC_EXPR_CALL:
            dump_expr_inline(expr->as.call.callee, out);
            fputc('(', out);
            dump_exprs_inline(expr->as.call.args, expr->as.call.arg_count, out);
            fputc(')', out);
            break;
        case OC_EXPR_INDEX:
            dump_expr_inline(expr->as.index.target, out);
            fputc('[', out);
            dump_expr_inline(expr->as.index.index, out);
            fputc(']', out);
            break;
        case OC_EXPR_GENERIC_INST:
            dump_expr_inline(expr->as.generic_inst.target, out);
            dump_generic_args_inline(expr->as.generic_inst.args, expr->as.generic_inst.arg_count, out);
            break;
        case OC_EXPR_FIELD:
            dump_expr_inline(expr->as.field.target, out);
            fprintf(out, "." OC_STR_FMT, OC_STR_ARG(expr->as.field.field.name));
            break;
        case OC_EXPR_DEREF:
            dump_expr_inline(expr->as.deref.target, out);
            fputs(".*", out);
            break;
        case OC_EXPR_RANGE:
            fputc('(', out);
            if (expr->as.range.start != NULL) dump_expr_inline(expr->as.range.start, out);
            fputs(expr->as.range.inclusive ? "..=" : "..", out);
            if (expr->as.range.end != NULL) dump_expr_inline(expr->as.range.end, out);
            fputc(')', out);
            break;
        case OC_EXPR_ARRAY_LIT:
            fputc('[', out);
            dump_exprs_inline(expr->as.array_lit.elems, expr->as.array_lit.elem_count, out);
            fputc(']', out);
            break;
        case OC_EXPR_TUPLE:
            fputs("tuple(", out);
            dump_exprs_inline(expr->as.array_lit.elems, expr->as.array_lit.elem_count, out);
            fputc(')', out);
            break;
        case OC_EXPR_ARRAY_REPEAT:
            fputc('[', out);
            dump_expr_inline(expr->as.array_repeat.value, out);
            fputs("; ", out);
            dump_expr_inline(expr->as.array_repeat.count, out);
            fputc(']', out);
            break;
        case OC_EXPR_STRUCT_LIT:
            dump_type_inline(expr->as.struct_lit.type_path, out);
            fputs(" {", out);
            for (size_t i = 0; i < expr->as.struct_lit.field_count; i++) {
                fprintf(out, "%s" OC_STR_FMT ": ", i > 0 ? ", " : " ",
                        OC_STR_ARG(expr->as.struct_lit.fields[i].name.name));
                dump_expr_inline(expr->as.struct_lit.fields[i].value, out);
            }
            fputs(" }", out);
            break;
        case OC_EXPR_ORELSE:
            fputc('(', out);
            dump_expr_inline(expr->as.orelse_expr.lhs, out);
            fputs(" orelse ", out);
            dump_expr_inline(expr->as.orelse_expr.fallback, out);
            fputc(')', out);
            break;
        case OC_EXPR_SIZEOF:
        case OC_EXPR_ALIGNOF:
            fputs(expr->kind == OC_EXPR_SIZEOF ? "@sizeof(" : "@alignof(", out);
            dump_type_inline(expr->as.type_query.type_arg, out);
            fputc(')', out);
            break;
        case OC_EXPR_COMPTIME:
            fputs("(comptime ", out);
            dump_expr_inline(expr->as.comptime_expr.expr, out);
            fputc(')', out);
            break;
        case OC_EXPR_BUILTIN:
            fprintf(out, "@" OC_STR_FMT "(", OC_STR_ARG(expr->as.builtin.name.name));
            if (expr->as.builtin.type_arg != NULL) {
                dump_type_inline(expr->as.builtin.type_arg, out);
                if (expr->as.builtin.arg_count > 0) fputs(", ", out);
            }
            dump_exprs_inline(expr->as.builtin.args, expr->as.builtin.arg_count, out);
            fputc(')', out);
            break;
        case OC_EXPR_GROUP:
            fputs("group(", out);
            dump_expr_inline(expr->as.group.inner, out);
            fputc(')', out);
            break;
        case OC_EXPR_CATCH:
            fputs("<catch>", out);
            break;
        case OC_EXPR_STMT:
            fputs("<stmt-expr>", out);
            break;
    }
}

static void dump_pattern_inline(const OcPattern *pat, FILE *out) {
    if (pat == NULL) {
        fputs("<null-pat>", out);
        return;
    }
    switch (pat->kind) {
        case OC_PAT_WILDCARD:
            fputc('_', out);
            break;
        case OC_PAT_LIT:
            dump_expr_inline(pat->as.lit_expr, out);
            break;
        case OC_PAT_PATH:
            for (size_t i = 0; i < pat->as.path.segment_count; i++) {
                if (i > 0) fputc('.', out);
                fprintf(out, OC_STR_FMT, OC_STR_ARG(pat->as.path.segments[i].name));
            }
            dump_generic_args_inline(pat->as.path.generic_args, pat->as.path.generic_arg_count, out);
            if (pat->as.path.binding_count > 0) {
                fputc('(', out);
                for (size_t i = 0; i < pat->as.path.binding_count; i++) {
                    if (i > 0) fputs(", ", out);
                    fprintf(out, OC_STR_FMT, OC_STR_ARG(pat->as.path.bindings[i].name));
                }
                fputc(')', out);
            }
            break;
    }
}

static void dump_expr(const OcExpr *expr, FILE *out, int depth) {
    print_indent(out, depth);
    if (expr == NULL) {
        fputs("<null-expr>\n", out);
        return;
    }

    switch (expr->kind) {
        case OC_EXPR_INT_LIT:
            fprintf(out, "IntLit(" OC_STR_FMT ")", OC_STR_ARG(expr->as.lit_text));
            end_line(out, expr->span);
            break;
        case OC_EXPR_FLOAT_LIT:
            fprintf(out, "FloatLit(" OC_STR_FMT ")", OC_STR_ARG(expr->as.lit_text));
            end_line(out, expr->span);
            break;
        case OC_EXPR_CHAR_LIT:
            fprintf(out, "CharLit(" OC_STR_FMT ")", OC_STR_ARG(expr->as.lit_text));
            end_line(out, expr->span);
            break;
        case OC_EXPR_STRING_LIT:
            fprintf(out, "StringLit(" OC_STR_FMT ")", OC_STR_ARG(expr->as.lit_text));
            end_line(out, expr->span);
            break;
        case OC_EXPR_BOOL_LIT:
            fprintf(out, "BoolLit(%s)", expr->as.bool_val ? "true" : "false");
            end_line(out, expr->span);
            break;
        case OC_EXPR_NULL_LIT:
            fputs("NullLit", out);
            end_line(out, expr->span);
            break;
        case OC_EXPR_SELF:
            fputs("Self", out);
            end_line(out, expr->span);
            break;
        case OC_EXPR_IDENT:
            fprintf(out, "Ident(" OC_STR_FMT ")", OC_STR_ARG(expr->as.ident.name));
            end_line(out, expr->span);
            break;
        case OC_EXPR_UNARY:
            fprintf(out, "Unary(%s)", oc_unary_op_str(expr->as.unary.op));
            end_line(out, expr->span);
            dump_expr(expr->as.unary.operand, out, depth + 1);
            break;
        case OC_EXPR_BINARY:
            fprintf(out, "Binary(%s)", oc_binary_op_str(expr->as.binary.op));
            end_line(out, expr->span);
            dump_expr(expr->as.binary.lhs, out, depth + 1);
            dump_expr(expr->as.binary.rhs, out, depth + 1);
            break;
        case OC_EXPR_CAST:
            fputs("Cast(as ", out);
            dump_type_inline(expr->as.cast_expr.target_type, out);
            fputs(")", out);
            end_line(out, expr->span);
            dump_expr(expr->as.cast_expr.expr, out, depth + 1);
            break;
        case OC_EXPR_CALL:
            fputs("Call", out);
            end_line(out, expr->span);
            dump_expr(expr->as.call.callee, out, depth + 1);
            for (size_t i = 0; i < expr->as.call.arg_count; i++) {
                dump_expr(expr->as.call.args[i], out, depth + 1);
            }
            break;
        case OC_EXPR_INDEX:
            fputs("Index", out);
            end_line(out, expr->span);
            dump_expr(expr->as.index.target, out, depth + 1);
            dump_expr(expr->as.index.index, out, depth + 1);
            break;
        case OC_EXPR_GENERIC_INST:
            fputs("GenericInst", out);
            dump_generic_args_inline(expr->as.generic_inst.args, expr->as.generic_inst.arg_count, out);
            end_line(out, expr->span);
            dump_expr(expr->as.generic_inst.target, out, depth + 1);
            break;
        case OC_EXPR_FIELD:
            fprintf(out, "Field(." OC_STR_FMT ")", OC_STR_ARG(expr->as.field.field.name));
            end_line(out, expr->span);
            dump_expr(expr->as.field.target, out, depth + 1);
            break;
        case OC_EXPR_DEREF:
            fputs("Deref(.*)", out);
            end_line(out, expr->span);
            dump_expr(expr->as.deref.target, out, depth + 1);
            break;
        case OC_EXPR_RANGE:
            fprintf(out, "Range(%s%s%s)", expr->as.range.start != NULL ? "start " : "",
                    expr->as.range.inclusive ? "..=" : "..",
                    expr->as.range.end != NULL ? " end" : "");
            end_line(out, expr->span);
            if (expr->as.range.start != NULL) dump_expr(expr->as.range.start, out, depth + 1);
            if (expr->as.range.end != NULL) dump_expr(expr->as.range.end, out, depth + 1);
            break;
        case OC_EXPR_ARRAY_LIT:
            fprintf(out, "ArrayLit(%zu)", expr->as.array_lit.elem_count);
            end_line(out, expr->span);
            for (size_t i = 0; i < expr->as.array_lit.elem_count; i++) {
                dump_expr(expr->as.array_lit.elems[i], out, depth + 1);
            }
            break;
        case OC_EXPR_STRUCT_LIT:
            fputs("StructLit(", out);
            dump_type_inline(expr->as.struct_lit.type_path, out);
            fputs(")", out);
            end_line(out, expr->span);
            for (size_t i = 0; i < expr->as.struct_lit.field_count; i++) {
                const OcFieldInit *f = &expr->as.struct_lit.fields[i];
                print_indent(out, depth + 1);
                fprintf(out, "FieldInit(" OC_STR_FMT ")", OC_STR_ARG(f->name.name));
                end_line(out, f->span);
                dump_expr(f->value, out, depth + 2);
            }
            break;
        case OC_EXPR_ORELSE:
            fputs("OrElse", out);
            end_line(out, expr->span);
            dump_expr(expr->as.orelse_expr.lhs, out, depth + 1);
            dump_expr(expr->as.orelse_expr.fallback, out, depth + 1);
            break;
        case OC_EXPR_CATCH:
            if (expr->as.catch_expr.has_binding) {
                fprintf(out, "Catch(|" OC_STR_FMT "|)",
                        OC_STR_ARG(expr->as.catch_expr.err_binding.name));
            } else {
                fputs("Catch", out);
            }
            end_line(out, expr->span);
            dump_expr(expr->as.catch_expr.lhs, out, depth + 1);
            if (expr->as.catch_expr.handler_block != NULL) {
                dump_stmt(expr->as.catch_expr.handler_block, out, depth + 1);
            } else {
                dump_expr(expr->as.catch_expr.handler_expr, out, depth + 1);
            }
            break;
        case OC_EXPR_SIZEOF:
        case OC_EXPR_ALIGNOF:
            fputs(expr->kind == OC_EXPR_SIZEOF ? "SizeOf(" : "AlignOf(", out);
            dump_type_inline(expr->as.type_query.type_arg, out);
            fputs(")", out);
            end_line(out, expr->span);
            break;
        case OC_EXPR_COMPTIME:
            fputs("Comptime", out);
            end_line(out, expr->span);
            dump_expr(expr->as.comptime_expr.expr, out, depth + 1);
            break;
        case OC_EXPR_BUILTIN:
            fprintf(out, "Builtin(@" OC_STR_FMT, OC_STR_ARG(expr->as.builtin.name.name));
            if (expr->as.builtin.type_arg != NULL) {
                fputs(", ", out);
                dump_type_inline(expr->as.builtin.type_arg, out);
            }
            fputs(")", out);
            end_line(out, expr->span);
            for (size_t i = 0; i < expr->as.builtin.arg_count; i++) {
                dump_expr(expr->as.builtin.args[i], out, depth + 1);
            }
            break;
        case OC_EXPR_GROUP:
            fputs("Group", out);
            end_line(out, expr->span);
            dump_expr(expr->as.group.inner, out, depth + 1);
            break;
        case OC_EXPR_STMT:
            fputs("StmtExpr", out);
            end_line(out, expr->span);
            dump_stmt(expr->as.stmt_expr.stmt, out, depth + 1);
            break;
        case OC_EXPR_UNREACHABLE:
            fputs("Unreachable", out);
            end_line(out, expr->span);
            break;
        case OC_EXPR_ARRAY_REPEAT:
            fputs("ArrayRepeat", out);
            end_line(out, expr->span);
            dump_expr(expr->as.array_repeat.value, out, depth + 1);
            dump_expr(expr->as.array_repeat.count, out, depth + 1);
            break;
        case OC_EXPR_TUPLE:
            fprintf(out, "Tuple(%zu)", expr->as.array_lit.elem_count);
            end_line(out, expr->span);
            for (size_t i = 0; i < expr->as.array_lit.elem_count; i++) {
                dump_expr(expr->as.array_lit.elems[i], out, depth + 1);
            }
            break;
    }
}

static void dump_stmt(const OcStmt *stmt, FILE *out, int depth) {
    print_indent(out, depth);
    if (stmt == NULL) {
        fputs("<null-stmt>\n", out);
        return;
    }
    if (stmt->label.name.len > 0) {
        fprintf(out, OC_STR_FMT ": ", OC_STR_ARG(stmt->label.name));
    }

    switch (stmt->kind) {
        case OC_STMT_BLOCK:
            fputs("Block", out);
            end_line(out, stmt->span);
            for (size_t i = 0; i < stmt->as.block.stmt_count; i++) {
                dump_stmt(stmt->as.block.stmts[i], out, depth + 1);
            }
            break;
        case OC_STMT_LET:
        case OC_STMT_VAR:
        case OC_STMT_CONST: {
            const char *kw = stmt->kind == OC_STMT_LET ? "Let"
                           : stmt->kind == OC_STMT_VAR ? "Var" : "Const";
            fprintf(out, "%s(" OC_STR_FMT, kw, OC_STR_ARG(stmt->as.binding.name.name));
            if (stmt->as.binding.type_ann != NULL) {
                fputs(": ", out);
                dump_type_inline(stmt->as.binding.type_ann, out);
            }
            if (stmt->as.binding.tuple_arity > 0) {
                fprintf(out, ", tuple %" PRIu32, stmt->as.binding.tuple_arity);
            }
            fputs(")", out);
            end_line(out, stmt->span);
            if (stmt->as.binding.init != NULL) {
                dump_expr(stmt->as.binding.init, out, depth + 1);
            }
            break;
        }
        case OC_STMT_RETURN:
            fputs("Return", out);
            end_line(out, stmt->span);
            if (stmt->as.ret.value != NULL) {
                dump_expr(stmt->as.ret.value, out, depth + 1);
            }
            break;
        case OC_STMT_DEFER:
        case OC_STMT_ERRDEFER:
            fputs(stmt->kind == OC_STMT_DEFER ? "Defer" : "ErrDefer", out);
            end_line(out, stmt->span);
            dump_stmt(stmt->as.defer_stmt.body, out, depth + 1);
            break;
        case OC_STMT_BREAK:
        case OC_STMT_CONTINUE:
            fputs(stmt->kind == OC_STMT_BREAK ? "Break" : "Continue", out);
            if (stmt->as.jump.label.name.len > 0) {
                fprintf(out, "(" OC_STR_FMT ")", OC_STR_ARG(stmt->as.jump.label.name));
            }
            end_line(out, stmt->span);
            if (stmt->as.jump.value != NULL) {
                dump_expr(stmt->as.jump.value, out, depth + 1);
            }
            break;
        case OC_STMT_ASSERT:
            fputs("Assert", out);
            end_line(out, stmt->span);
            dump_expr(stmt->as.assert_stmt.cond, out, depth + 1);
            if (stmt->as.assert_stmt.msg != NULL) {
                dump_expr(stmt->as.assert_stmt.msg, out, depth + 1);
            }
            break;
        case OC_STMT_IF:
            if (stmt->as.if_stmt.is_if_let) {
                fprintf(out, "IfLet(" OC_STR_FMT ")", OC_STR_ARG(stmt->as.if_stmt.binding_name.name));
            } else {
                fputs("If", out);
            }
            end_line(out, stmt->span);
            dump_expr(stmt->as.if_stmt.cond, out, depth + 1);
            dump_stmt(stmt->as.if_stmt.then_block, out, depth + 1);
            if (stmt->as.if_stmt.else_branch != NULL) {
                print_indent(out, depth);
                fputs("Else\n", out);
                dump_stmt(stmt->as.if_stmt.else_branch, out, depth + 1);
            }
            break;
        case OC_STMT_WHILE:
            if (stmt->as.while_stmt.is_while_let) {
                fprintf(out, "WhileLet(" OC_STR_FMT ")",
                        OC_STR_ARG(stmt->as.while_stmt.binding_name.name));
            } else {
                fputs("While", out);
            }
            end_line(out, stmt->span);
            dump_expr(stmt->as.while_stmt.cond, out, depth + 1);
            dump_stmt(stmt->as.while_stmt.body, out, depth + 1);
            break;
        case OC_STMT_FOR:
            if (stmt->as.for_stmt.has_index) {
                fprintf(out, "For(" OC_STR_FMT ", " OC_STR_FMT ")",
                        OC_STR_ARG(stmt->as.for_stmt.index_var.name),
                        OC_STR_ARG(stmt->as.for_stmt.iter_var.name));
            } else {
                fprintf(out, "For(" OC_STR_FMT ")", OC_STR_ARG(stmt->as.for_stmt.iter_var.name));
            }
            end_line(out, stmt->span);
            dump_expr(stmt->as.for_stmt.iterable, out, depth + 1);
            dump_stmt(stmt->as.for_stmt.body, out, depth + 1);
            break;
        case OC_STMT_LOOP:
            fputs("Loop", out);
            end_line(out, stmt->span);
            dump_stmt(stmt->as.loop_stmt.body, out, depth + 1);
            break;
        case OC_STMT_MATCH:
            fputs("Match", out);
            end_line(out, stmt->span);
            dump_expr(stmt->as.match_stmt.subject, out, depth + 1);
            for (size_t i = 0; i < stmt->as.match_stmt.arm_count; i++) {
                const OcMatchArm *arm = &stmt->as.match_stmt.arms[i];
                print_indent(out, depth + 1);
                fputs("Arm(", out);
                dump_pattern_inline(arm->pattern, out);
                fputs(arm->body_block != NULL ? ") block" : arm->body_stmt != NULL ? ") stmt" : ") expr",
                      out);
                end_line(out, arm->span);
                if (arm->body_block != NULL) {
                    dump_stmt(arm->body_block, out, depth + 2);
                } else if (arm->body_stmt != NULL) {
                    dump_stmt(arm->body_stmt, out, depth + 2);
                } else {
                    dump_expr(arm->body_expr, out, depth + 2);
                }
            }
            break;
        case OC_STMT_UNSAFE:
            fputs("Unsafe", out);
            end_line(out, stmt->span);
            dump_stmt(stmt->as.unsafe_stmt.body, out, depth + 1);
            break;
        case OC_STMT_WITH:
            fprintf(out, "With(" OC_STR_FMT ")", OC_STR_ARG(stmt->as.with_stmt.binding_name.name));
            end_line(out, stmt->span);
            dump_expr(stmt->as.with_stmt.init, out, depth + 1);
            dump_stmt(stmt->as.with_stmt.body, out, depth + 1);
            break;
        case OC_STMT_COMPTIME_IF:
            fputs("ComptimeIf", out);
            end_line(out, stmt->span);
            dump_expr(stmt->as.comptime_if.cond, out, depth + 1);
            dump_stmt(stmt->as.comptime_if.then_block, out, depth + 1);
            if (stmt->as.comptime_if.else_branch != NULL) {
                print_indent(out, depth);
                fputs("Else\n", out);
                dump_stmt(stmt->as.comptime_if.else_branch, out, depth + 1);
            }
            break;
        case OC_STMT_COMPTIME_ASSERT:
            fputs("ComptimeAssert", out);
            if (stmt->as.comptime_assert.has_msg) {
                fprintf(out, "(" OC_STR_FMT ")", OC_STR_ARG(stmt->as.comptime_assert.msg));
            }
            end_line(out, stmt->span);
            dump_expr(stmt->as.comptime_assert.cond, out, depth + 1);
            break;
        case OC_STMT_ASSIGN:
            fprintf(out, "Assign(%s)", oc_assign_op_str(stmt->as.assign.op));
            end_line(out, stmt->span);
            dump_expr(stmt->as.assign.lhs, out, depth + 1);
            dump_expr(stmt->as.assign.rhs, out, depth + 1);
            break;
        case OC_STMT_EXPR:
            fputs("ExprStmt", out);
            end_line(out, stmt->span);
            dump_expr(stmt->as.expr_stmt.expr, out, depth + 1);
            break;
    }
}

static void dump_fn_header(const OcItem *item, const char *vis, FILE *out) {
    const char *kind = item->kind == OC_ITEM_EXTERN_FN ? "ExternFn" : "Fn";
    fprintf(out, "%s%s%s", vis, item->as.fn_decl.is_export ? "export " : "", kind);
    if (item->as.fn_decl.abi.len > 0) {
        fprintf(out, "[abi " OC_STR_FMT "]", OC_STR_ARG(item->as.fn_decl.abi));
    }
    fprintf(out, "(" OC_STR_FMT, OC_STR_ARG(item->as.fn_decl.name.name));
    dump_generic_params_inline(item->as.fn_decl.generic_params, item->as.fn_decl.generic_param_count, out);
    fputs("(", out);
    for (size_t i = 0; i < item->as.fn_decl.param_count; i++) {
        const OcParam *p = &item->as.fn_decl.params[i];
        if (i > 0) fputs(", ", out);
        if (p->is_self) {
            if (p->self_kind == OC_SELF_TAKE) fputs("take self", out);
            else if (p->self_kind == OC_SELF_MUT_REF) fputs("mut self", out);
            else fputs("self", out);
            if (p->type != NULL) {
                fputs(": ", out);
                dump_type_inline(p->type, out);
            }
        } else {
            fprintf(out, "%s" OC_STR_FMT ": ", p->is_mut ? "mut " : "", OC_STR_ARG(p->name.name));
            dump_type_inline(p->type, out);
        }
    }
    if (item->as.fn_decl.is_variadic) {
        fputs(item->as.fn_decl.param_count > 0 ? ", ..." : "...", out);
    }
    fputs(") -> ", out);
    dump_type_inline(item->as.fn_decl.ret_type, out);
    fputs(")", out);
}

static void dump_item(const OcItem *item, FILE *out, int depth) {
    if (item == NULL) {
        return;
    }

    for (size_t i = 0; i < item->doc_count; i++) {
        print_indent(out, depth);
        fprintf(out, "Doc(" OC_STR_FMT ")\n", OC_STR_ARG(item->doc_comments[i]));
    }
    for (size_t i = 0; i < item->attr_count; i++) {
        print_indent(out, depth);
        fprintf(out, "Attr(@" OC_STR_FMT ")", OC_STR_ARG(item->attrs[i].name.name));
        end_line(out, item->attrs[i].span);
        for (size_t j = 0; j < item->attrs[i].arg_count; j++) {
            dump_expr(item->attrs[i].args[j], out, depth + 1);
        }
    }

    print_indent(out, depth);
    const char *vis = item->is_pub ? "pub " : "";

    switch (item->kind) {
        case OC_ITEM_IMPORT:
            fprintf(out, "%sImport(", vis);
            for (size_t i = 0; i < item->as.import_decl.path_count; i++) {
                if (i > 0) fputc('.', out);
                fprintf(out, OC_STR_FMT, OC_STR_ARG(item->as.import_decl.path[i].name));
            }
            if (item->as.import_decl.has_alias) {
                fprintf(out, " as " OC_STR_FMT, OC_STR_ARG(item->as.import_decl.alias.name));
            }
            fputs(")", out);
            end_line(out, item->span);
            break;

        case OC_ITEM_FN:
        case OC_ITEM_EXTERN_FN:
            dump_fn_header(item, vis, out);
            end_line(out, item->span);
            if (item->as.fn_decl.body != NULL) {
                dump_stmt(item->as.fn_decl.body, out, depth + 1);
            }
            break;

        case OC_ITEM_STRUCT:
            fprintf(out, "%s%s%s(" OC_STR_FMT, vis, item->as.struct_decl.is_extern ? "extern " : "",
                    item->as.struct_decl.is_union ? "Union" : "Struct",
                    OC_STR_ARG(item->as.struct_decl.name.name));
            dump_generic_params_inline(item->as.struct_decl.generic_params,
                                       item->as.struct_decl.generic_param_count, out);
            fputs(")", out);
            end_line(out, item->span);
            for (size_t i = 0; i < item->as.struct_decl.field_count; i++) {
                const OcStructField *f = &item->as.struct_decl.fields[i];
                print_indent(out, depth + 1);
                fprintf(out, "%sField(" OC_STR_FMT ": ", f->is_pub ? "pub " : "", OC_STR_ARG(f->name.name));
                dump_type_inline(f->type, out);
                fputs(f->default_value != NULL ? " = default)" : ")", out);
                end_line(out, f->span);
                if (f->default_value != NULL) {
                    dump_expr(f->default_value, out, depth + 2);
                }
            }
            for (size_t i = 0; i < item->as.struct_decl.method_count; i++) {
                dump_item(item->as.struct_decl.methods[i], out, depth + 1);
            }
            break;

        case OC_ITEM_ENUM:
            fprintf(out, "%sEnum(" OC_STR_FMT, vis, OC_STR_ARG(item->as.enum_decl.name.name));
            dump_generic_params_inline(item->as.enum_decl.generic_params,
                                       item->as.enum_decl.generic_param_count, out);
            if (item->as.enum_decl.backing_type != NULL) {
                fputs(": ", out);
                dump_type_inline(item->as.enum_decl.backing_type, out);
            }
            fputs(")", out);
            end_line(out, item->span);
            for (size_t i = 0; i < item->as.enum_decl.variant_count; i++) {
                const OcEnumVariant *v = &item->as.enum_decl.variants[i];
                print_indent(out, depth + 1);
                fprintf(out, "Variant(" OC_STR_FMT, OC_STR_ARG(v->name.name));
                if (v->payload_count > 0) {
                    fputc('(', out);
                    for (size_t j = 0; j < v->payload_count; j++) {
                        if (j > 0) fputs(", ", out);
                        dump_type_inline(v->payload_types[j], out);
                    }
                    fputc(')', out);
                }
                fputs(v->value != NULL ? " = value)" : ")", out);
                end_line(out, v->span);
                if (v->value != NULL) {
                    dump_expr(v->value, out, depth + 2);
                }
            }
            break;

        case OC_ITEM_ERROR:
            fprintf(out, "%sError(" OC_STR_FMT ")", vis, OC_STR_ARG(item->as.error_decl.name.name));
            end_line(out, item->span);
            for (size_t i = 0; i < item->as.error_decl.variant_count; i++) {
                print_indent(out, depth + 1);
                fprintf(out, "Variant(" OC_STR_FMT ")\n", OC_STR_ARG(item->as.error_decl.variants[i].name));
            }
            break;

        case OC_ITEM_CONST:
        case OC_ITEM_VAR:
            fprintf(out, "%s%s(" OC_STR_FMT, vis, item->kind == OC_ITEM_VAR ? "GlobalVar" : "Const",
                    OC_STR_ARG(item->as.const_decl.name.name));
            if (item->as.const_decl.type_ann != NULL) {
                fputs(": ", out);
                dump_type_inline(item->as.const_decl.type_ann, out);
            }
            fputs(")", out);
            end_line(out, item->span);
            dump_expr(item->as.const_decl.value, out, depth + 1);
            break;

        case OC_ITEM_TYPE_ALIAS:
            fprintf(out, "%sTypeAlias(" OC_STR_FMT " = ", vis, OC_STR_ARG(item->as.type_alias.name.name));
            dump_type_inline(item->as.type_alias.target, out);
            fputs(")", out);
            end_line(out, item->span);
            break;

        case OC_ITEM_INTERFACE:
            fprintf(out, "%sInterface(" OC_STR_FMT, vis, OC_STR_ARG(item->as.interface_decl.name.name));
            dump_generic_params_inline(item->as.interface_decl.generic_params,
                                       item->as.interface_decl.generic_param_count, out);
            fputs(")", out);
            end_line(out, item->span);
            for (size_t i = 0; i < item->as.interface_decl.method_count; i++) {
                dump_item(item->as.interface_decl.methods[i], out, depth + 1);
            }
            break;

        case OC_ITEM_IMPL:
            fprintf(out, "%sImpl", vis);
            dump_generic_params_inline(item->as.impl_decl.generic_params,
                                       item->as.impl_decl.generic_param_count, out);
            fputc('(', out);
            dump_type_inline(item->as.impl_decl.iface, out);
            fputs(" for ", out);
            dump_type_inline(item->as.impl_decl.target, out);
            fputs(")", out);
            end_line(out, item->span);
            for (size_t i = 0; i < item->as.impl_decl.method_count; i++) {
                dump_item(item->as.impl_decl.methods[i], out, depth + 1);
            }
            break;
    }
}

void oc_ast_dump_module(const OcModule *mod, FILE *stream) {
    OC_ASSERT(mod != NULL);
    OC_ASSERT(stream != NULL);

    fprintf(stream, "Module(%s)\n", mod->source != NULL ? mod->source->path : "<memory>");
    for (size_t i = 0; i < mod->item_count; i++) {
        dump_item(mod->items[i], stream, 1);
    }
}

/* --- AST Deep Copy (for generic monomorphization) --- */

static OcTypeNode *clone_type(OcArena *arena, const OcTypeNode *ty);
static OcExpr *clone_expr(OcArena *arena, const OcExpr *expr);
static OcStmt *clone_stmt(OcArena *arena, const OcStmt *stmt);

static OcIdent *clone_ident_array(OcArena *arena, const OcIdent *src, size_t count) {
    if (count == 0 || src == NULL) return NULL;
    OcIdent *dst = OC_ARENA_NEW_ARRAY(arena, OcIdent, count);
    OC_ASSERT(dst != NULL);
    memcpy(dst, src, count * sizeof(OcIdent));
    return dst;
}

static OcGenericArg *clone_generic_args(OcArena *arena, const OcGenericArg *src, size_t count) {
    if (count == 0 || src == NULL) return NULL;
    OcGenericArg *dst = OC_ARENA_NEW_ARRAY(arena, OcGenericArg, count);
    OC_ASSERT(dst != NULL);
    for (size_t i = 0; i < count; i++) {
        dst[i] = src[i];
        if (src[i].is_type) {
            dst[i].type_node = clone_type(arena, src[i].type_node);
            dst[i].expr_node = NULL;
        } else {
            dst[i].type_node = NULL;
            dst[i].expr_node = clone_expr(arena, src[i].expr_node);
        }
    }
    return dst;
}

static OcGenericParam *clone_generic_params(OcArena *arena, const OcGenericParam *src, size_t count) {
    if (count == 0 || src == NULL) return NULL;
    OcGenericParam *dst = OC_ARENA_NEW_ARRAY(arena, OcGenericParam, count);
    OC_ASSERT(dst != NULL);
    for (size_t i = 0; i < count; i++) {
        dst[i] = src[i];
        dst[i].value_type = clone_type(arena, src[i].value_type);
        if (src[i].bound_count > 0) {
            dst[i].bounds = OC_ARENA_NEW_ARRAY(arena, OcTypeNode *, src[i].bound_count);
            OC_ASSERT(dst[i].bounds != NULL);
            for (size_t b = 0; b < src[i].bound_count; b++) {
                dst[i].bounds[b] = clone_type(arena, src[i].bounds[b]);
            }
        }
    }
    return dst;
}

static OcItem **clone_item_array(OcArena *arena, OcItem *const *src, size_t count) {
    if (count == 0 || src == NULL) return NULL;
    OcItem **dst = OC_ARENA_NEW_ARRAY(arena, OcItem *, count);
    OC_ASSERT(dst != NULL);
    for (size_t i = 0; i < count; i++) {
        dst[i] = oc_ast_clone_item(arena, src[i]);
    }
    return dst;
}

static OcExpr **clone_expr_array(OcArena *arena, OcExpr *const *src, size_t count) {
    if (count == 0 || src == NULL) return NULL;
    OcExpr **dst = OC_ARENA_NEW_ARRAY(arena, OcExpr *, count);
    OC_ASSERT(dst != NULL);
    for (size_t i = 0; i < count; i++) {
        dst[i] = clone_expr(arena, src[i]);
    }
    return dst;
}

static OcTypeNode *clone_type(OcArena *arena, const OcTypeNode *ty) {
    if (ty == NULL) return NULL;
    OcTypeNode *c = OC_ARENA_NEW(arena, OcTypeNode);
    OC_ASSERT(c != NULL);
    *c = *ty;
    switch (ty->kind) {
        case OC_TYPE_NAMED:
            c->as.named.segments = clone_ident_array(arena, ty->as.named.segments, ty->as.named.segment_count);
            break;
        case OC_TYPE_INSTANCE:
            c->as.instance.segments = clone_ident_array(arena, ty->as.instance.segments, ty->as.instance.segment_count);
            c->as.instance.args = clone_generic_args(arena, ty->as.instance.args, ty->as.instance.arg_count);
            break;
        case OC_TYPE_PTR:
        case OC_TYPE_MANY_PTR:
        case OC_TYPE_SLICE:
            c->as.ptr.elem = clone_type(arena, ty->as.ptr.elem);
            break;
        case OC_TYPE_ARRAY:
            c->as.array.elem = clone_type(arena, ty->as.array.elem);
            c->as.array.len_expr = clone_expr(arena, ty->as.array.len_expr);
            break;
        case OC_TYPE_OPTIONAL:
            c->as.optional.inner = clone_type(arena, ty->as.optional.inner);
            break;
        case OC_TYPE_ERROR_UNION:
            c->as.error_union.ok_type = clone_type(arena, ty->as.error_union.ok_type);
            c->as.error_union.err_type = clone_type(arena, ty->as.error_union.err_type);
            break;
        case OC_TYPE_FN:
            if (ty->as.fn_type.param_count > 0) {
                c->as.fn_type.params = OC_ARENA_NEW_ARRAY(arena, OcTypeNode *, ty->as.fn_type.param_count);
                OC_ASSERT(c->as.fn_type.params != NULL);
                for (size_t i = 0; i < ty->as.fn_type.param_count; i++) {
                    c->as.fn_type.params[i] = clone_type(arena, ty->as.fn_type.params[i]);
                }
            }
            c->as.fn_type.ret_type = clone_type(arena, ty->as.fn_type.ret_type);
            break;
        case OC_TYPE_DYN:
            c->as.dyn_type.iface = clone_type(arena, ty->as.dyn_type.iface);
            break;
        case OC_TYPE_TUPLE:
            if (ty->as.tuple.count > 0) {
                c->as.tuple.elems = OC_ARENA_NEW_ARRAY(arena, OcTypeNode *, ty->as.tuple.count);
                OC_ASSERT(c->as.tuple.elems != NULL);
                for (size_t i = 0; i < ty->as.tuple.count; i++) {
                    c->as.tuple.elems[i] = clone_type(arena, ty->as.tuple.elems[i]);
                }
            }
            break;
    }
    return c;
}

static OcPattern *clone_pattern(OcArena *arena, const OcPattern *pat) {
    if (pat == NULL) return NULL;
    OcPattern *c = OC_ARENA_NEW(arena, OcPattern);
    OC_ASSERT(c != NULL);
    *c = *pat;
    switch (pat->kind) {
        case OC_PAT_WILDCARD:
            break;
        case OC_PAT_LIT:
            c->as.lit_expr = clone_expr(arena, pat->as.lit_expr);
            break;
        case OC_PAT_PATH:
            c->as.path.segments = clone_ident_array(arena, pat->as.path.segments, pat->as.path.segment_count);
            c->as.path.generic_args = clone_generic_args(arena, pat->as.path.generic_args, pat->as.path.generic_arg_count);
            c->as.path.bindings = clone_ident_array(arena, pat->as.path.bindings, pat->as.path.binding_count);
            break;
    }
    return c;
}

static OcExpr *clone_expr(OcArena *arena, const OcExpr *expr) {
    if (expr == NULL) return NULL;
    OcExpr *c = OC_ARENA_NEW(arena, OcExpr);
    OC_ASSERT(c != NULL);
    *c = *expr;
    switch (expr->kind) {
        case OC_EXPR_INT_LIT:
        case OC_EXPR_FLOAT_LIT:
        case OC_EXPR_CHAR_LIT:
        case OC_EXPR_STRING_LIT:
        case OC_EXPR_BOOL_LIT:
        case OC_EXPR_NULL_LIT:
        case OC_EXPR_SELF:
        case OC_EXPR_IDENT:
            break;
        case OC_EXPR_UNARY:
            c->as.unary.operand = clone_expr(arena, expr->as.unary.operand);
            break;
        case OC_EXPR_BINARY:
            c->as.binary.lhs = clone_expr(arena, expr->as.binary.lhs);
            c->as.binary.rhs = clone_expr(arena, expr->as.binary.rhs);
            break;
        case OC_EXPR_CAST:
            c->as.cast_expr.expr = clone_expr(arena, expr->as.cast_expr.expr);
            c->as.cast_expr.target_type = clone_type(arena, expr->as.cast_expr.target_type);
            break;
        case OC_EXPR_CALL:
            c->as.call.callee = clone_expr(arena, expr->as.call.callee);
            c->as.call.args = clone_expr_array(arena, expr->as.call.args, expr->as.call.arg_count);
            break;
        case OC_EXPR_INDEX:
            c->as.index.target = clone_expr(arena, expr->as.index.target);
            c->as.index.index = clone_expr(arena, expr->as.index.index);
            break;
        case OC_EXPR_GENERIC_INST:
            c->as.generic_inst.target = clone_expr(arena, expr->as.generic_inst.target);
            c->as.generic_inst.args = clone_generic_args(arena, expr->as.generic_inst.args,
                                                         expr->as.generic_inst.arg_count);
            break;
        case OC_EXPR_FIELD:
            c->as.field.target = clone_expr(arena, expr->as.field.target);
            break;
        case OC_EXPR_DEREF:
            c->as.deref.target = clone_expr(arena, expr->as.deref.target);
            break;
        case OC_EXPR_RANGE:
            c->as.range.start = clone_expr(arena, expr->as.range.start);
            c->as.range.end = clone_expr(arena, expr->as.range.end);
            break;
        case OC_EXPR_ARRAY_LIT:
            c->as.array_lit.elems = clone_expr_array(arena, expr->as.array_lit.elems,
                                                     expr->as.array_lit.elem_count);
            break;
        case OC_EXPR_STRUCT_LIT:
            c->as.struct_lit.type_path = clone_type(arena, expr->as.struct_lit.type_path);
            if (expr->as.struct_lit.field_count > 0) {
                c->as.struct_lit.fields = OC_ARENA_NEW_ARRAY(arena, OcFieldInit,
                                                             expr->as.struct_lit.field_count);
                OC_ASSERT(c->as.struct_lit.fields != NULL);
                for (size_t i = 0; i < expr->as.struct_lit.field_count; i++) {
                    c->as.struct_lit.fields[i] = expr->as.struct_lit.fields[i];
                    c->as.struct_lit.fields[i].value = clone_expr(arena, expr->as.struct_lit.fields[i].value);
                }
            }
            break;
        case OC_EXPR_ORELSE:
            c->as.orelse_expr.lhs = clone_expr(arena, expr->as.orelse_expr.lhs);
            c->as.orelse_expr.fallback = clone_expr(arena, expr->as.orelse_expr.fallback);
            break;
        case OC_EXPR_CATCH:
            c->as.catch_expr.lhs = clone_expr(arena, expr->as.catch_expr.lhs);
            c->as.catch_expr.handler_block = clone_stmt(arena, expr->as.catch_expr.handler_block);
            c->as.catch_expr.handler_expr = clone_expr(arena, expr->as.catch_expr.handler_expr);
            break;
        case OC_EXPR_SIZEOF:
        case OC_EXPR_ALIGNOF:
            c->as.type_query.type_arg = clone_type(arena, expr->as.type_query.type_arg);
            break;
        case OC_EXPR_COMPTIME:
            c->as.comptime_expr.expr = clone_expr(arena, expr->as.comptime_expr.expr);
            break;
        case OC_EXPR_BUILTIN:
            c->as.builtin.type_arg = clone_type(arena, expr->as.builtin.type_arg);
            c->as.builtin.args = clone_expr_array(arena, expr->as.builtin.args, expr->as.builtin.arg_count);
            break;
        case OC_EXPR_GROUP:
            c->as.group.inner = clone_expr(arena, expr->as.group.inner);
            break;
        case OC_EXPR_STMT:
            c->as.stmt_expr.stmt = clone_stmt(arena, expr->as.stmt_expr.stmt);
            break;
        case OC_EXPR_UNREACHABLE:
            break;
        case OC_EXPR_ARRAY_REPEAT:
            c->as.array_repeat.value = clone_expr(arena, expr->as.array_repeat.value);
            c->as.array_repeat.count = clone_expr(arena, expr->as.array_repeat.count);
            break;
        case OC_EXPR_TUPLE:
            c->as.array_lit.elems = clone_expr_array(arena, expr->as.array_lit.elems,
                                                     expr->as.array_lit.elem_count);
            break;
    }
    return c;
}

static OcStmt *clone_stmt(OcArena *arena, const OcStmt *stmt) {
    if (stmt == NULL) return NULL;
    OcStmt *c = OC_ARENA_NEW(arena, OcStmt);
    OC_ASSERT(c != NULL);
    *c = *stmt;
    switch (stmt->kind) {
        case OC_STMT_BLOCK:
            if (stmt->as.block.stmt_count > 0) {
                c->as.block.stmts = OC_ARENA_NEW_ARRAY(arena, OcStmt *, stmt->as.block.stmt_count);
                OC_ASSERT(c->as.block.stmts != NULL);
                for (size_t i = 0; i < stmt->as.block.stmt_count; i++) {
                    c->as.block.stmts[i] = clone_stmt(arena, stmt->as.block.stmts[i]);
                }
            }
            break;
        case OC_STMT_LET:
        case OC_STMT_VAR:
        case OC_STMT_CONST:
            c->as.binding.type_ann = clone_type(arena, stmt->as.binding.type_ann);
            c->as.binding.init = clone_expr(arena, stmt->as.binding.init);
            break;
        case OC_STMT_RETURN:
            c->as.ret.value = clone_expr(arena, stmt->as.ret.value);
            break;
        case OC_STMT_DEFER:
        case OC_STMT_ERRDEFER:
            c->as.defer_stmt.body = clone_stmt(arena, stmt->as.defer_stmt.body);
            break;
        case OC_STMT_BREAK:
        case OC_STMT_CONTINUE:
            c->as.jump.value = clone_expr(arena, stmt->as.jump.value);
            break;
        case OC_STMT_ASSERT:
            c->as.assert_stmt.cond = clone_expr(arena, stmt->as.assert_stmt.cond);
            c->as.assert_stmt.msg = clone_expr(arena, stmt->as.assert_stmt.msg);
            break;
        case OC_STMT_IF:
            c->as.if_stmt.cond = clone_expr(arena, stmt->as.if_stmt.cond);
            c->as.if_stmt.then_block = clone_stmt(arena, stmt->as.if_stmt.then_block);
            c->as.if_stmt.else_branch = clone_stmt(arena, stmt->as.if_stmt.else_branch);
            break;
        case OC_STMT_WHILE:
            c->as.while_stmt.cond = clone_expr(arena, stmt->as.while_stmt.cond);
            c->as.while_stmt.body = clone_stmt(arena, stmt->as.while_stmt.body);
            break;
        case OC_STMT_FOR:
            c->as.for_stmt.iterable = clone_expr(arena, stmt->as.for_stmt.iterable);
            c->as.for_stmt.body = clone_stmt(arena, stmt->as.for_stmt.body);
            break;
        case OC_STMT_LOOP:
            c->as.loop_stmt.body = clone_stmt(arena, stmt->as.loop_stmt.body);
            break;
        case OC_STMT_MATCH:
            c->as.match_stmt.subject = clone_expr(arena, stmt->as.match_stmt.subject);
            if (stmt->as.match_stmt.arm_count > 0) {
                c->as.match_stmt.arms = OC_ARENA_NEW_ARRAY(arena, OcMatchArm, stmt->as.match_stmt.arm_count);
                OC_ASSERT(c->as.match_stmt.arms != NULL);
                for (size_t i = 0; i < stmt->as.match_stmt.arm_count; i++) {
                    c->as.match_stmt.arms[i] = stmt->as.match_stmt.arms[i];
                    c->as.match_stmt.arms[i].pattern = clone_pattern(arena, stmt->as.match_stmt.arms[i].pattern);
                    c->as.match_stmt.arms[i].body_block = clone_stmt(arena, stmt->as.match_stmt.arms[i].body_block);
                    c->as.match_stmt.arms[i].body_expr = clone_expr(arena, stmt->as.match_stmt.arms[i].body_expr);
                    c->as.match_stmt.arms[i].body_stmt = clone_stmt(arena, stmt->as.match_stmt.arms[i].body_stmt);
                }
            }
            break;
        case OC_STMT_UNSAFE:
            c->as.unsafe_stmt.body = clone_stmt(arena, stmt->as.unsafe_stmt.body);
            break;
        case OC_STMT_WITH:
            c->as.with_stmt.init = clone_expr(arena, stmt->as.with_stmt.init);
            c->as.with_stmt.body = clone_stmt(arena, stmt->as.with_stmt.body);
            break;
        case OC_STMT_COMPTIME_IF:
            c->as.comptime_if.cond = clone_expr(arena, stmt->as.comptime_if.cond);
            c->as.comptime_if.then_block = clone_stmt(arena, stmt->as.comptime_if.then_block);
            c->as.comptime_if.else_branch = clone_stmt(arena, stmt->as.comptime_if.else_branch);
            break;
        case OC_STMT_COMPTIME_ASSERT:
            c->as.comptime_assert.cond = clone_expr(arena, stmt->as.comptime_assert.cond);
            break;
        case OC_STMT_ASSIGN:
            c->as.assign.lhs = clone_expr(arena, stmt->as.assign.lhs);
            c->as.assign.rhs = clone_expr(arena, stmt->as.assign.rhs);
            break;
        case OC_STMT_EXPR:
            c->as.expr_stmt.expr = clone_expr(arena, stmt->as.expr_stmt.expr);
            break;
    }
    return c;
}

OcItem *oc_ast_clone_item(OcArena *arena, const OcItem *item) {
    if (item == NULL) return NULL;
    OcItem *c = OC_ARENA_NEW(arena, OcItem);
    OC_ASSERT(c != NULL);
    *c = *item;
    if (item->doc_count > 0 && item->doc_comments != NULL) {
        c->doc_comments = OC_ARENA_NEW_ARRAY(arena, OcStr, item->doc_count);
        OC_ASSERT(c->doc_comments != NULL);
        memcpy(c->doc_comments, item->doc_comments, item->doc_count * sizeof(OcStr));
    }
    if (item->attr_count > 0 && item->attrs != NULL) {
        c->attrs = OC_ARENA_NEW_ARRAY(arena, OcAttr, item->attr_count);
        OC_ASSERT(c->attrs != NULL);
        for (size_t i = 0; i < item->attr_count; i++) {
            c->attrs[i] = item->attrs[i];
            c->attrs[i].args = clone_expr_array(arena, item->attrs[i].args, item->attrs[i].arg_count);
        }
    }
    switch (item->kind) {
        case OC_ITEM_IMPORT:
            c->as.import_decl.path = clone_ident_array(arena, item->as.import_decl.path,
                                                       item->as.import_decl.path_count);
            break;
        case OC_ITEM_FN:
        case OC_ITEM_EXTERN_FN:
            c->as.fn_decl.generic_params = clone_generic_params(arena, item->as.fn_decl.generic_params,
                                                                item->as.fn_decl.generic_param_count);
            if (item->as.fn_decl.param_count > 0) {
                c->as.fn_decl.params = OC_ARENA_NEW_ARRAY(arena, OcParam, item->as.fn_decl.param_count);
                OC_ASSERT(c->as.fn_decl.params != NULL);
                for (size_t i = 0; i < item->as.fn_decl.param_count; i++) {
                    c->as.fn_decl.params[i] = item->as.fn_decl.params[i];
                    c->as.fn_decl.params[i].type = clone_type(arena, item->as.fn_decl.params[i].type);
                }
            }
            c->as.fn_decl.ret_type = clone_type(arena, item->as.fn_decl.ret_type);
            c->as.fn_decl.body = clone_stmt(arena, item->as.fn_decl.body);
            break;
        case OC_ITEM_STRUCT:
            c->as.struct_decl.generic_params = clone_generic_params(arena, item->as.struct_decl.generic_params,
                                                                    item->as.struct_decl.generic_param_count);
            if (item->as.struct_decl.field_count > 0) {
                c->as.struct_decl.fields = OC_ARENA_NEW_ARRAY(arena, OcStructField,
                                                              item->as.struct_decl.field_count);
                OC_ASSERT(c->as.struct_decl.fields != NULL);
                for (size_t i = 0; i < item->as.struct_decl.field_count; i++) {
                    c->as.struct_decl.fields[i] = item->as.struct_decl.fields[i];
                    c->as.struct_decl.fields[i].type = clone_type(arena, item->as.struct_decl.fields[i].type);
                    c->as.struct_decl.fields[i].default_value =
                        clone_expr(arena, item->as.struct_decl.fields[i].default_value);
                }
            }
            if (item->as.struct_decl.method_count > 0) {
                c->as.struct_decl.methods = OC_ARENA_NEW_ARRAY(arena, OcItem *,
                                                               item->as.struct_decl.method_count);
                OC_ASSERT(c->as.struct_decl.methods != NULL);
                for (size_t i = 0; i < item->as.struct_decl.method_count; i++) {
                    c->as.struct_decl.methods[i] = oc_ast_clone_item(arena, item->as.struct_decl.methods[i]);
                }
            }
            break;
        case OC_ITEM_ENUM:
            c->as.enum_decl.generic_params = clone_generic_params(arena, item->as.enum_decl.generic_params,
                                                                  item->as.enum_decl.generic_param_count);
            if (item->as.enum_decl.variant_count > 0) {
                c->as.enum_decl.variants = OC_ARENA_NEW_ARRAY(arena, OcEnumVariant,
                                                              item->as.enum_decl.variant_count);
                OC_ASSERT(c->as.enum_decl.variants != NULL);
                for (size_t i = 0; i < item->as.enum_decl.variant_count; i++) {
                    c->as.enum_decl.variants[i] = item->as.enum_decl.variants[i];
                    if (item->as.enum_decl.variants[i].payload_count > 0) {
                        size_t pc = item->as.enum_decl.variants[i].payload_count;
                        c->as.enum_decl.variants[i].payload_types = OC_ARENA_NEW_ARRAY(arena, OcTypeNode *, pc);
                        OC_ASSERT(c->as.enum_decl.variants[i].payload_types != NULL);
                        for (size_t j = 0; j < pc; j++) {
                            c->as.enum_decl.variants[i].payload_types[j] =
                                clone_type(arena, item->as.enum_decl.variants[i].payload_types[j]);
                        }
                    }
                }
            }
            break;
        case OC_ITEM_ERROR:
            c->as.error_decl.variants = clone_ident_array(arena, item->as.error_decl.variants,
                                                          item->as.error_decl.variant_count);
            break;
        case OC_ITEM_CONST:
        case OC_ITEM_VAR:
            c->as.const_decl.type_ann = clone_type(arena, item->as.const_decl.type_ann);
            c->as.const_decl.value = clone_expr(arena, item->as.const_decl.value);
            break;
        case OC_ITEM_TYPE_ALIAS:
            c->as.type_alias.target = clone_type(arena, item->as.type_alias.target);
            break;
        case OC_ITEM_INTERFACE:
            c->as.interface_decl.generic_params = clone_generic_params(
                arena, item->as.interface_decl.generic_params, item->as.interface_decl.generic_param_count);
            c->as.interface_decl.methods = clone_item_array(arena, item->as.interface_decl.methods,
                                                            item->as.interface_decl.method_count);
            break;
        case OC_ITEM_IMPL:
            c->as.impl_decl.generic_params = clone_generic_params(
                arena, item->as.impl_decl.generic_params, item->as.impl_decl.generic_param_count);
            c->as.impl_decl.iface = clone_type(arena, item->as.impl_decl.iface);
            c->as.impl_decl.target = clone_type(arena, item->as.impl_decl.target);
            c->as.impl_decl.methods = clone_item_array(arena, item->as.impl_decl.methods,
                                                       item->as.impl_decl.method_count);
            break;
    }
    return c;
}
