#include "frontend/ast.h"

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

static void print_indent(FILE *out, int depth) {
    for (int i = 0; i < depth; i++) {
        fputs("  ", out);
    }
}

static void dump_expr(const OcExpr *expr, FILE *out, int depth);
static void dump_stmt(const OcStmt *stmt, FILE *out, int depth);
static void dump_item(const OcItem *item, FILE *out, int depth);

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
            if (ty->as.array.len_expr != NULL && ty->as.array.len_expr->kind == OC_EXPR_INT_LIT) {
                fprintf(out, OC_STR_FMT, OC_STR_ARG(ty->as.array.len_expr->as.lit_text));
            } else {
                fputs("...", out);
            }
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
            fputs("fn(", out);
            for (size_t i = 0; i < ty->as.fn_type.param_count; i++) {
                if (i > 0) fputs(", ", out);
                dump_type_inline(ty->as.fn_type.params[i], out);
            }
            fputs(") -> ", out);
            dump_type_inline(ty->as.fn_type.ret_type, out);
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
            if (pat->as.lit_expr != NULL) {
                switch (pat->as.lit_expr->kind) {
                    case OC_EXPR_INT_LIT:
                    case OC_EXPR_FLOAT_LIT:
                    case OC_EXPR_CHAR_LIT:
                    case OC_EXPR_STRING_LIT:
                        fprintf(out, OC_STR_FMT, OC_STR_ARG(pat->as.lit_expr->as.lit_text));
                        break;
                    case OC_EXPR_BOOL_LIT:
                        fputs(pat->as.lit_expr->as.bool_val ? "true" : "false", out);
                        break;
                    case OC_EXPR_NULL_LIT:
                        fputs("null", out);
                        break;
                    case OC_EXPR_UNARY:
                        fputs(oc_unary_op_str(pat->as.lit_expr->as.unary.op), out);
                        if (pat->as.lit_expr->as.unary.operand != NULL) {
                            fprintf(out, OC_STR_FMT,
                                    OC_STR_ARG(pat->as.lit_expr->as.unary.operand->as.lit_text));
                        }
                        break;
                    default:
                        fputs("<lit>", out);
                        break;
                }
            }
            break;
        case OC_PAT_PATH:
            for (size_t i = 0; i < pat->as.path.segment_count; i++) {
                if (i > 0) fputc('.', out);
                fprintf(out, OC_STR_FMT, OC_STR_ARG(pat->as.path.segments[i].name));
            }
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
            fprintf(out, "IntLit(" OC_STR_FMT ")\n", OC_STR_ARG(expr->as.lit_text));
            break;
        case OC_EXPR_FLOAT_LIT:
            fprintf(out, "FloatLit(" OC_STR_FMT ")\n", OC_STR_ARG(expr->as.lit_text));
            break;
        case OC_EXPR_CHAR_LIT:
            fprintf(out, "CharLit(" OC_STR_FMT ")\n", OC_STR_ARG(expr->as.lit_text));
            break;
        case OC_EXPR_STRING_LIT:
            fprintf(out, "StringLit(" OC_STR_FMT ")\n", OC_STR_ARG(expr->as.lit_text));
            break;
        case OC_EXPR_BOOL_LIT:
            fprintf(out, "BoolLit(%s)\n", expr->as.bool_val ? "true" : "false");
            break;
        case OC_EXPR_NULL_LIT:
            fputs("NullLit\n", out);
            break;
        case OC_EXPR_SELF:
            fputs("Self\n", out);
            break;
        case OC_EXPR_IDENT:
            fprintf(out, "Ident(" OC_STR_FMT ")\n", OC_STR_ARG(expr->as.ident.name));
            break;
        case OC_EXPR_UNARY:
            fprintf(out, "Unary(%s)\n", oc_unary_op_str(expr->as.unary.op));
            dump_expr(expr->as.unary.operand, out, depth + 1);
            break;
        case OC_EXPR_BINARY:
            fprintf(out, "Binary(%s)\n", oc_binary_op_str(expr->as.binary.op));
            dump_expr(expr->as.binary.lhs, out, depth + 1);
            dump_expr(expr->as.binary.rhs, out, depth + 1);
            break;
        case OC_EXPR_CAST:
            fputs("Cast(as ", out);
            dump_type_inline(expr->as.cast_expr.target_type, out);
            fputs(")\n", out);
            dump_expr(expr->as.cast_expr.expr, out, depth + 1);
            break;
        case OC_EXPR_CALL:
            fputs("Call\n", out);
            dump_expr(expr->as.call.callee, out, depth + 1);
            for (size_t i = 0; i < expr->as.call.arg_count; i++) {
                dump_expr(expr->as.call.args[i], out, depth + 1);
            }
            break;
        case OC_EXPR_INDEX:
            fputs("Index\n", out);
            dump_expr(expr->as.index.target, out, depth + 1);
            dump_expr(expr->as.index.index, out, depth + 1);
            break;
        case OC_EXPR_FIELD:
            fprintf(out, "Field(." OC_STR_FMT ")\n", OC_STR_ARG(expr->as.field.field.name));
            dump_expr(expr->as.field.target, out, depth + 1);
            break;
        case OC_EXPR_DEREF:
            fputs("Deref(.*)\n", out);
            dump_expr(expr->as.deref.target, out, depth + 1);
            break;
        case OC_EXPR_RANGE:
            fprintf(out, "Range(%s)\n", expr->as.range.inclusive ? "..=" : "..");
            dump_expr(expr->as.range.start, out, depth + 1);
            dump_expr(expr->as.range.end, out, depth + 1);
            break;
        case OC_EXPR_ARRAY_LIT:
            fprintf(out, "ArrayLit(%zu)\n", expr->as.array_lit.elem_count);
            for (size_t i = 0; i < expr->as.array_lit.elem_count; i++) {
                dump_expr(expr->as.array_lit.elems[i], out, depth + 1);
            }
            break;
        case OC_EXPR_STRUCT_LIT:
            fputs("StructLit(", out);
            dump_type_inline(expr->as.struct_lit.type_path, out);
            fputs(")\n", out);
            for (size_t i = 0; i < expr->as.struct_lit.field_count; i++) {
                print_indent(out, depth + 1);
                fprintf(out, "FieldInit(" OC_STR_FMT ")\n",
                        OC_STR_ARG(expr->as.struct_lit.fields[i].name.name));
                dump_expr(expr->as.struct_lit.fields[i].value, out, depth + 2);
            }
            break;
        case OC_EXPR_ORELSE:
            fputs("OrElse\n", out);
            dump_expr(expr->as.orelse_expr.lhs, out, depth + 1);
            dump_expr(expr->as.orelse_expr.fallback, out, depth + 1);
            break;
        case OC_EXPR_CATCH:
            if (expr->as.catch_expr.has_binding) {
                fprintf(out, "Catch(|" OC_STR_FMT "|)\n",
                        OC_STR_ARG(expr->as.catch_expr.err_binding.name));
            } else {
                fputs("Catch\n", out);
            }
            dump_expr(expr->as.catch_expr.lhs, out, depth + 1);
            if (expr->as.catch_expr.handler_block != NULL) {
                dump_stmt(expr->as.catch_expr.handler_block, out, depth + 1);
            } else {
                dump_expr(expr->as.catch_expr.handler_expr, out, depth + 1);
            }
            break;
        case OC_EXPR_SIZEOF:
            fputs("SizeOf(", out);
            dump_type_inline(expr->as.type_query.type_arg, out);
            fputs(")\n", out);
            break;
        case OC_EXPR_ALIGNOF:
            fputs("AlignOf(", out);
            dump_type_inline(expr->as.type_query.type_arg, out);
            fputs(")\n", out);
            break;
        case OC_EXPR_COMPTIME:
            fputs("Comptime\n", out);
            dump_expr(expr->as.comptime_expr.expr, out, depth + 1);
            break;
        case OC_EXPR_BUILTIN:
            fprintf(out, "Builtin(@" OC_STR_FMT, OC_STR_ARG(expr->as.builtin.name.name));
            if (expr->as.builtin.type_arg != NULL) {
                fputs(", ", out);
                dump_type_inline(expr->as.builtin.type_arg, out);
            }
            fputs(")\n", out);
            for (size_t i = 0; i < expr->as.builtin.arg_count; i++) {
                dump_expr(expr->as.builtin.args[i], out, depth + 1);
            }
            break;
        case OC_EXPR_GROUP:
            fputs("Group\n", out);
            dump_expr(expr->as.group.inner, out, depth + 1);
            break;
    }
}

static void dump_stmt(const OcStmt *stmt, FILE *out, int depth) {
    print_indent(out, depth);
    if (stmt == NULL) {
        fputs("<null-stmt>\n", out);
        return;
    }

    switch (stmt->kind) {
        case OC_STMT_BLOCK:
            fputs("Block\n", out);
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
            fputs(")\n", out);
            if (stmt->as.binding.init != NULL) {
                dump_expr(stmt->as.binding.init, out, depth + 1);
            }
            break;
        }
        case OC_STMT_RETURN:
            fputs("Return\n", out);
            if (stmt->as.ret.value != NULL) {
                dump_expr(stmt->as.ret.value, out, depth + 1);
            }
            break;
        case OC_STMT_DEFER:
            fputs("Defer\n", out);
            dump_stmt(stmt->as.defer_stmt.body, out, depth + 1);
            break;
        case OC_STMT_ERRDEFER:
            fputs("ErrDefer\n", out);
            dump_stmt(stmt->as.defer_stmt.body, out, depth + 1);
            break;
        case OC_STMT_BREAK:
            fputs("Break\n", out);
            break;
        case OC_STMT_CONTINUE:
            fputs("Continue\n", out);
            break;
        case OC_STMT_IF:
            if (stmt->as.if_stmt.is_if_let) {
                fprintf(out, "IfLet(" OC_STR_FMT ")\n",
                        OC_STR_ARG(stmt->as.if_stmt.binding_name.name));
            } else {
                fputs("If\n", out);
            }
            dump_expr(stmt->as.if_stmt.cond, out, depth + 1);
            dump_stmt(stmt->as.if_stmt.then_block, out, depth + 1);
            if (stmt->as.if_stmt.else_branch != NULL) {
                print_indent(out, depth);
                fputs("Else\n", out);
                dump_stmt(stmt->as.if_stmt.else_branch, out, depth + 1);
            }
            break;
        case OC_STMT_WHILE:
            fputs("While\n", out);
            dump_expr(stmt->as.while_stmt.cond, out, depth + 1);
            dump_stmt(stmt->as.while_stmt.body, out, depth + 1);
            break;
        case OC_STMT_FOR:
            fprintf(out, "For(" OC_STR_FMT ")\n", OC_STR_ARG(stmt->as.for_stmt.iter_var.name));
            dump_expr(stmt->as.for_stmt.iterable, out, depth + 1);
            dump_stmt(stmt->as.for_stmt.body, out, depth + 1);
            break;
        case OC_STMT_LOOP:
            fputs("Loop\n", out);
            dump_stmt(stmt->as.loop_stmt.body, out, depth + 1);
            break;
        case OC_STMT_MATCH:
            fputs("Match\n", out);
            dump_expr(stmt->as.match_stmt.subject, out, depth + 1);
            for (size_t i = 0; i < stmt->as.match_stmt.arm_count; i++) {
                const OcMatchArm *arm = &stmt->as.match_stmt.arms[i];
                print_indent(out, depth + 1);
                fputs("Arm(", out);
                dump_pattern_inline(arm->pattern, out);
                fputs(")\n", out);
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
            fputs("Unsafe\n", out);
            dump_stmt(stmt->as.unsafe_stmt.body, out, depth + 1);
            break;
        case OC_STMT_WITH:
            fprintf(out, "With(" OC_STR_FMT ")\n", OC_STR_ARG(stmt->as.with_stmt.binding_name.name));
            dump_expr(stmt->as.with_stmt.init, out, depth + 1);
            dump_stmt(stmt->as.with_stmt.body, out, depth + 1);
            break;
        case OC_STMT_COMPTIME_IF:
            fputs("ComptimeIf\n", out);
            dump_expr(stmt->as.comptime_if.cond, out, depth + 1);
            dump_stmt(stmt->as.comptime_if.then_block, out, depth + 1);
            if (stmt->as.comptime_if.else_branch != NULL) {
                print_indent(out, depth);
                fputs("Else\n", out);
                dump_stmt(stmt->as.comptime_if.else_branch, out, depth + 1);
            }
            break;
        case OC_STMT_COMPTIME_ASSERT:
            fputs("ComptimeAssert\n", out);
            dump_expr(stmt->as.comptime_assert.cond, out, depth + 1);
            break;
        case OC_STMT_ASSIGN:
            fprintf(out, "Assign(%s)\n", oc_assign_op_str(stmt->as.assign.op));
            dump_expr(stmt->as.assign.lhs, out, depth + 1);
            dump_expr(stmt->as.assign.rhs, out, depth + 1);
            break;
        case OC_STMT_EXPR:
            fputs("ExprStmt\n", out);
            dump_expr(stmt->as.expr_stmt.expr, out, depth + 1);
            break;
    }
}

static void dump_item(const OcItem *item, FILE *out, int depth) {
    if (item == NULL) {
        return;
    }

    for (size_t i = 0; i < item->attr_count; i++) {
        print_indent(out, depth);
        fprintf(out, "Attr(@" OC_STR_FMT ")\n", OC_STR_ARG(item->attrs[i].name.name));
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
            fputs(")\n", out);
            break;

        case OC_ITEM_FN:
        case OC_ITEM_EXTERN_FN:
            if (item->kind == OC_ITEM_EXTERN_FN) {
                fprintf(out, "%sExternFn(" OC_STR_FMT, vis, OC_STR_ARG(item->as.fn_decl.name.name));
            } else {
                fprintf(out, "%sFn(" OC_STR_FMT, vis, OC_STR_ARG(item->as.fn_decl.name.name));
            }
            fputs("(", out);
            for (size_t i = 0; i < item->as.fn_decl.param_count; i++) {
                const OcParam *p = &item->as.fn_decl.params[i];
                if (i > 0) fputs(", ", out);
                if (p->is_self) {
                    fputs(p->is_mut ? "mut self" : "self", out);
                } else {
                    fprintf(out, OC_STR_FMT ": ", OC_STR_ARG(p->name.name));
                    dump_type_inline(p->type, out);
                }
            }
            fputs(") -> ", out);
            dump_type_inline(item->as.fn_decl.ret_type, out);
            fputs(")\n", out);
            if (item->as.fn_decl.body != NULL) {
                dump_stmt(item->as.fn_decl.body, out, depth + 1);
            }
            break;

        case OC_ITEM_STRUCT:
            fprintf(out, "%s%sStruct(" OC_STR_FMT ")\n",
                    vis, item->as.struct_decl.is_extern ? "extern " : "",
                    OC_STR_ARG(item->as.struct_decl.name.name));
            for (size_t i = 0; i < item->as.struct_decl.field_count; i++) {
                print_indent(out, depth + 1);
                fprintf(out, "Field(" OC_STR_FMT ": ",
                        OC_STR_ARG(item->as.struct_decl.fields[i].name.name));
                dump_type_inline(item->as.struct_decl.fields[i].type, out);
                fputs(")\n", out);
            }
            for (size_t i = 0; i < item->as.struct_decl.method_count; i++) {
                dump_item(item->as.struct_decl.methods[i], out, depth + 1);
            }
            break;

        case OC_ITEM_ENUM:
            fprintf(out, "%sEnum(" OC_STR_FMT ")\n", vis, OC_STR_ARG(item->as.enum_decl.name.name));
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
                fputs(")\n", out);
            }
            break;

        case OC_ITEM_ERROR:
            fprintf(out, "%sError(" OC_STR_FMT ")\n", vis, OC_STR_ARG(item->as.error_decl.name.name));
            for (size_t i = 0; i < item->as.error_decl.variant_count; i++) {
                print_indent(out, depth + 1);
                fprintf(out, "Variant(" OC_STR_FMT ")\n",
                        OC_STR_ARG(item->as.error_decl.variants[i].name));
            }
            break;

        case OC_ITEM_CONST:
            fprintf(out, "%sConst(" OC_STR_FMT, vis, OC_STR_ARG(item->as.const_decl.name.name));
            if (item->as.const_decl.type_ann != NULL) {
                fputs(": ", out);
                dump_type_inline(item->as.const_decl.type_ann, out);
            }
            fputs(")\n", out);
            dump_expr(item->as.const_decl.value, out, depth + 1);
            break;

        case OC_ITEM_TYPE_ALIAS:
            fprintf(out, "%sTypeAlias(" OC_STR_FMT " = ",
                    vis, OC_STR_ARG(item->as.type_alias.name.name));
            dump_type_inline(item->as.type_alias.target, out);
            fputs(")\n", out);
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
