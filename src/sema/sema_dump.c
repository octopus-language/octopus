/* `--dump-types`: the resolved types and resolutions sema recorded, in a stable text form.
 *
 * The walk follows the order lowering uses: every module of the program (load order), then
 * instantiated generic functions and impl methods, then the modules the compiler generates
 * (prelude, `@derive`), then impls, vtables and error codes. A node is printed only when sema
 * recorded something for it; its line starts with `line:col` and its syntax kind. Nesting is
 * shown by indentation. Only semantic facts are printed (no internal ids), so two compilers
 * that agree on the program's meaning print the same text. */

#include "sema/sema.h"

#include <inttypes.h>

typedef struct {
    const OcSemaResult *res;
    const OcSourceFile *source;
    OcStrBuf *out;
} DumpCtx;

static void walk_expr(DumpCtx *c, const OcExpr *e, int depth);
static void walk_stmt(DumpCtx *c, const OcStmt *s, int depth);
static void walk_item(DumpCtx *c, const OcItem *item, int depth);
static void walk_type_node(DumpCtx *c, const OcTypeNode *t, int depth);

static const char *expr_kind_name(OcExprKind k) {
    switch (k) {
        case OC_EXPR_INT_LIT: return "IntLit";
        case OC_EXPR_FLOAT_LIT: return "FloatLit";
        case OC_EXPR_CHAR_LIT: return "CharLit";
        case OC_EXPR_STRING_LIT: return "StringLit";
        case OC_EXPR_BOOL_LIT: return "BoolLit";
        case OC_EXPR_NULL_LIT: return "NullLit";
        case OC_EXPR_SELF: return "Self";
        case OC_EXPR_IDENT: return "Ident";
        case OC_EXPR_UNARY: return "Unary";
        case OC_EXPR_BINARY: return "Binary";
        case OC_EXPR_CAST: return "Cast";
        case OC_EXPR_CALL: return "Call";
        case OC_EXPR_INDEX: return "Index";
        case OC_EXPR_GENERIC_INST: return "GenericInst";
        case OC_EXPR_FIELD: return "Field";
        case OC_EXPR_DEREF: return "Deref";
        case OC_EXPR_RANGE: return "Range";
        case OC_EXPR_ARRAY_LIT: return "ArrayLit";
        case OC_EXPR_STRUCT_LIT: return "StructLit";
        case OC_EXPR_ORELSE: return "OrElse";
        case OC_EXPR_CATCH: return "Catch";
        case OC_EXPR_SIZEOF: return "SizeOf";
        case OC_EXPR_ALIGNOF: return "AlignOf";
        case OC_EXPR_COMPTIME: return "Comptime";
        case OC_EXPR_BUILTIN: return "Builtin";
        case OC_EXPR_GROUP: return "Group";
        case OC_EXPR_STMT: return "StmtExpr";
        case OC_EXPR_UNREACHABLE: return "Unreachable";
        case OC_EXPR_ARRAY_REPEAT: return "ArrayRepeat";
        case OC_EXPR_TUPLE: return "Tuple";
    }
    return "?";
}

static const char *stmt_kind_name(OcStmtKind k) {
    switch (k) {
        case OC_STMT_BLOCK: return "Block";
        case OC_STMT_LET: return "Let";
        case OC_STMT_VAR: return "Var";
        case OC_STMT_CONST: return "Const";
        case OC_STMT_RETURN: return "Return";
        case OC_STMT_DEFER: return "Defer";
        case OC_STMT_ERRDEFER: return "ErrDefer";
        case OC_STMT_BREAK: return "Break";
        case OC_STMT_CONTINUE: return "Continue";
        case OC_STMT_IF: return "If";
        case OC_STMT_WHILE: return "While";
        case OC_STMT_FOR: return "For";
        case OC_STMT_LOOP: return "Loop";
        case OC_STMT_MATCH: return "Match";
        case OC_STMT_UNSAFE: return "Unsafe";
        case OC_STMT_WITH: return "With";
        case OC_STMT_COMPTIME_IF: return "ComptimeIf";
        case OC_STMT_COMPTIME_ASSERT: return "ComptimeAssert";
        case OC_STMT_ASSIGN: return "Assign";
        case OC_STMT_EXPR: return "ExprStmt";
        case OC_STMT_ASSERT: return "Assert";
    }
    return "?";
}

static const char *item_kind_name(OcItemKind k) {
    switch (k) {
        case OC_ITEM_IMPORT: return "Import";
        case OC_ITEM_FN: return "Fn";
        case OC_ITEM_EXTERN_FN: return "ExternFn";
        case OC_ITEM_STRUCT: return "Struct";
        case OC_ITEM_ENUM: return "Enum";
        case OC_ITEM_ERROR: return "Error";
        case OC_ITEM_CONST: return "Const";
        case OC_ITEM_VAR: return "GlobalVar";
        case OC_ITEM_TYPE_ALIAS: return "TypeAlias";
        case OC_ITEM_INTERFACE: return "Interface";
        case OC_ITEM_IMPL: return "Impl";
    }
    return "?";
}

static const char *sym_kind_name(OcSymbolKind k) {
    switch (k) {
        case OC_SYM_VAR: return "var";
        case OC_SYM_CONST: return "const";
        case OC_SYM_FN: return "fn";
        case OC_SYM_TYPE: return "type";
        case OC_SYM_IMPORT: return "import";
    }
    return "?";
}

static const char *self_kind_name(OcSelfKind k) {
    switch (k) {
        case OC_SELF_NONE: return "none";
        case OC_SELF_REF: return "self";
        case OC_SELF_MUT_REF: return "mut self";
        case OC_SELF_TAKE: return "take self";
    }
    return "?";
}

static void indent(DumpCtx *c, int depth) {
    for (int i = 0; i < depth; i++) oc_strbuf_push_cstr(c->out, "  ");
}

static void put_pos(DumpCtx *c, OcSpan span) {
    if (c->source != NULL) {
        OcLineCol lc = oc_source_line_col(c->source, span.start);
        oc_strbuf_push_fmt(c->out, "%" PRIu32 ":%" PRIu32, lc.line, lc.col);
    } else {
        oc_strbuf_push_fmt(c->out, "@%" PRIu32, span.start);
    }
}

static void put_type(DumpCtx *c, const OcType *t) {
    if (t == NULL) {
        oc_strbuf_push_cstr(c->out, "-");
    } else {
        oc_type_format(t, c->out);
    }
}

/* Bytes as a quoted string with C-style escapes */
static void put_quoted(DumpCtx *c, OcStr s) {
    oc_strbuf_push_char(c->out, '"');
    for (size_t i = 0; i < s.len; i++) {
        unsigned char ch = (unsigned char)s.data[i];
        if (ch == '"' || ch == '\\') {
            oc_strbuf_push_char(c->out, '\\');
            oc_strbuf_push_char(c->out, (char)ch);
        } else if (ch >= 0x20u && ch < 0x7fu) {
            oc_strbuf_push_char(c->out, (char)ch);
        } else {
            oc_strbuf_push_fmt(c->out, "\\x%02x", (unsigned)ch);
        }
    }
    oc_strbuf_push_char(c->out, '"');
}

static void put_sym(DumpCtx *c, const char *label, const OcSymbol *sym) {
    if (sym == NULL) return;
    oc_strbuf_push_fmt(c->out, " %s=" OC_STR_FMT "(%s", label, OC_STR_ARG(sym->name), sym_kind_name(sym->kind));
    if (sym->type != NULL) {
        oc_strbuf_push_cstr(c->out, ": ");
        oc_type_format(sym->type, c->out);
    }
    if (sym->is_mut) oc_strbuf_push_cstr(c->out, ", mut");
    oc_strbuf_push_char(c->out, ')');
}

static void put_const_val(DumpCtx *c, const OcConstVal *v) {
    switch (v->kind) {
        case OC_CONST_NONE:
            oc_strbuf_push_cstr(c->out, "none");
            break;
        case OC_CONST_INT:
            if (v->is_negative) {
                oc_strbuf_push_fmt(c->out, "%" PRId64, v->i64_val);
            } else {
                oc_strbuf_push_fmt(c->out, "%" PRIu64, v->u64_val);
            }
            break;
        case OC_CONST_BOOL:
            oc_strbuf_push_cstr(c->out, v->bool_val ? "true" : "false");
            break;
        case OC_CONST_STR:
            put_quoted(c, v->str_val);
            break;
    }
}

static void put_method_call(DumpCtx *c, const char *label, const OcMethodCall *mc) {
    if (mc == NULL) return;
    if (mc->kind == OC_MCALL_DYN) {
        oc_strbuf_push_fmt(c->out, " %s=dyn#%" PRIu32, label, mc->vtable_index);
    } else {
        oc_strbuf_push_fmt(c->out, " %s=" OC_STR_FMT, label, OC_STR_ARG(mc->symbol));
    }
    oc_strbuf_push_fmt(c->out, "(%s; ", self_kind_name(mc->self_kind));
    put_type(c, mc->self_type);
    oc_strbuf_push_cstr(c->out, "; ");
    put_type(c, mc->fn_type);
    oc_strbuf_push_char(c->out, ')');
}

static void walk_exprs(DumpCtx *c, OcExpr *const *exprs, size_t count, int depth) {
    for (size_t i = 0; i < count; i++) walk_expr(c, exprs[i], depth);
}

static void walk_generic_args(DumpCtx *c, const OcGenericArg *args, size_t count, int depth) {
    for (size_t i = 0; i < count; i++) {
        if (args[i].is_type) {
            walk_type_node(c, args[i].type_node, depth);
        } else {
            walk_expr(c, args[i].expr_node, depth);
        }
    }
}

/* Type nodes can hold expressions: array lengths and const generic arguments */
static void walk_type_node(DumpCtx *c, const OcTypeNode *t, int depth) {
    if (t == NULL) return;
    switch (t->kind) {
        case OC_TYPE_NAMED:
            break;
        case OC_TYPE_INSTANCE:
            walk_generic_args(c, t->as.instance.args, t->as.instance.arg_count, depth);
            break;
        case OC_TYPE_PTR:
        case OC_TYPE_MANY_PTR:
        case OC_TYPE_SLICE:
            walk_type_node(c, t->as.ptr.elem, depth);
            break;
        case OC_TYPE_ARRAY:
            walk_expr(c, t->as.array.len_expr, depth);
            walk_type_node(c, t->as.array.elem, depth);
            break;
        case OC_TYPE_OPTIONAL:
            walk_type_node(c, t->as.optional.inner, depth);
            break;
        case OC_TYPE_ERROR_UNION:
            walk_type_node(c, t->as.error_union.ok_type, depth);
            walk_type_node(c, t->as.error_union.err_type, depth);
            break;
        case OC_TYPE_FN:
            for (size_t i = 0; i < t->as.fn_type.param_count; i++) {
                walk_type_node(c, t->as.fn_type.params[i], depth);
            }
            walk_type_node(c, t->as.fn_type.ret_type, depth);
            break;
        case OC_TYPE_DYN:
            walk_type_node(c, t->as.dyn_type.iface, depth);
            break;
        case OC_TYPE_TUPLE:
            for (size_t i = 0; i < t->as.tuple.count; i++) {
                walk_type_node(c, t->as.tuple.elems[i], depth);
            }
            break;
    }
}

static void print_expr_res(DumpCtx *c, const OcExpr *e, const OcExprRes *r, int depth) {
    indent(c, depth);
    put_pos(c, e->span);
    oc_strbuf_push_fmt(c->out, " %s : ", expr_kind_name(e->kind));
    put_type(c, r->type);
    put_sym(c, "sym", r->sym);
    put_method_call(c, "call", r->method_call);
    if (r->op_call != NULL) {
        put_method_call(c, r->op_call->is_cmp ? "cmp" : "eq", &r->op_call->call);
    }
    if (r->dyn_vtable != NULL) {
        oc_strbuf_push_fmt(c->out, " dyn=" OC_STR_FMT, OC_STR_ARG(r->dyn_vtable->label));
    }
    if (r->call_fn_type != NULL) {
        oc_strbuf_push_cstr(c->out, " fn=");
        oc_type_format(r->call_fn_type, c->out);
        oc_strbuf_push_fmt(c->out, "(%s)", self_kind_name(r->call_self_kind));
    }
    if (r->call_receiver != NULL) oc_strbuf_push_cstr(c->out, " receiver");
    if (r->call_eval_callee) oc_strbuf_push_cstr(c->out, " callee-value");
    if (r->is_struct_field) oc_strbuf_push_cstr(c->out, " struct-field");
    if (r->field_through_deref) oc_strbuf_push_cstr(c->out, " through-deref");
    put_sym(c, "catch", r->catch_err_sym);
    if (r->has_const_u64) oc_strbuf_push_fmt(c->out, " u64=%" PRIu64, r->const_u64);
    if (r->has_const_str) {
        oc_strbuf_push_cstr(c->out, " str=");
        put_quoted(c, r->const_str);
    }
    if (r->is_folded) {
        oc_strbuf_push_cstr(c->out, " folded=");
        put_const_val(c, &r->const_val);
    }
    if (r->coerce_array_slice) oc_strbuf_push_cstr(c->out, " array-to-slice");
    if (r->coerce_mut_slice) oc_strbuf_push_cstr(c->out, " mut-to-const-slice");
    oc_strbuf_push_char(c->out, '\n');
    for (size_t i = 0; i < r->format_part_count; i++) {
        indent(c, depth + 1);
        oc_strbuf_push_fmt(c->out, "format part %zu\n", i);
        walk_expr(c, r->format_parts[i], depth + 2);
    }
}

static void walk_expr(DumpCtx *c, const OcExpr *e, int depth) {
    if (e == NULL) return;
    const OcExprRes *r = oc_sema_expr_res(c->res, e);
    if (r != NULL) {
        print_expr_res(c, e, r, depth);
    }
    int d = depth + 1;
    switch (e->kind) {
        case OC_EXPR_INT_LIT:
        case OC_EXPR_FLOAT_LIT:
        case OC_EXPR_CHAR_LIT:
        case OC_EXPR_STRING_LIT:
        case OC_EXPR_BOOL_LIT:
        case OC_EXPR_NULL_LIT:
        case OC_EXPR_SELF:
        case OC_EXPR_IDENT:
        case OC_EXPR_UNREACHABLE:
            break;
        case OC_EXPR_UNARY:
            walk_expr(c, e->as.unary.operand, d);
            break;
        case OC_EXPR_BINARY:
            walk_expr(c, e->as.binary.lhs, d);
            walk_expr(c, e->as.binary.rhs, d);
            break;
        case OC_EXPR_CAST:
            walk_expr(c, e->as.cast_expr.expr, d);
            walk_type_node(c, e->as.cast_expr.target_type, d);
            break;
        case OC_EXPR_CALL:
            walk_expr(c, e->as.call.callee, d);
            walk_exprs(c, e->as.call.args, e->as.call.arg_count, d);
            break;
        case OC_EXPR_INDEX:
            walk_expr(c, e->as.index.target, d);
            walk_expr(c, e->as.index.index, d);
            break;
        case OC_EXPR_GENERIC_INST:
            walk_expr(c, e->as.generic_inst.target, d);
            walk_generic_args(c, e->as.generic_inst.args, e->as.generic_inst.arg_count, d);
            break;
        case OC_EXPR_FIELD:
            walk_expr(c, e->as.field.target, d);
            break;
        case OC_EXPR_DEREF:
            walk_expr(c, e->as.deref.target, d);
            break;
        case OC_EXPR_RANGE:
            walk_expr(c, e->as.range.start, d);
            walk_expr(c, e->as.range.end, d);
            break;
        case OC_EXPR_ARRAY_LIT:
        case OC_EXPR_TUPLE:
            walk_exprs(c, e->as.array_lit.elems, e->as.array_lit.elem_count, d);
            break;
        case OC_EXPR_STRUCT_LIT:
            walk_type_node(c, e->as.struct_lit.type_path, d);
            for (size_t i = 0; i < e->as.struct_lit.field_count; i++) {
                walk_expr(c, e->as.struct_lit.fields[i].value, d);
            }
            break;
        case OC_EXPR_ORELSE:
            walk_expr(c, e->as.orelse_expr.lhs, d);
            walk_expr(c, e->as.orelse_expr.fallback, d);
            break;
        case OC_EXPR_CATCH:
            walk_expr(c, e->as.catch_expr.lhs, d);
            walk_stmt(c, e->as.catch_expr.handler_block, d);
            walk_expr(c, e->as.catch_expr.handler_expr, d);
            break;
        case OC_EXPR_SIZEOF:
        case OC_EXPR_ALIGNOF:
            walk_type_node(c, e->as.type_query.type_arg, d);
            break;
        case OC_EXPR_COMPTIME:
            walk_expr(c, e->as.comptime_expr.expr, d);
            break;
        case OC_EXPR_BUILTIN:
            walk_type_node(c, e->as.builtin.type_arg, d);
            walk_exprs(c, e->as.builtin.args, e->as.builtin.arg_count, d);
            break;
        case OC_EXPR_GROUP:
            walk_expr(c, e->as.group.inner, d);
            break;
        case OC_EXPR_STMT:
            walk_stmt(c, e->as.stmt_expr.stmt, d);
            break;
        case OC_EXPR_ARRAY_REPEAT:
            walk_expr(c, e->as.array_repeat.value, d);
            walk_expr(c, e->as.array_repeat.count, d);
            break;
    }
}

static void print_stmt_res(DumpCtx *c, const OcStmt *s, const OcStmtRes *r, int depth) {
    indent(c, depth);
    put_pos(c, s->span);
    oc_strbuf_push_fmt(c->out, " %s : ", stmt_kind_name(s->kind));
    put_type(c, r->type);
    put_sym(c, "binding", r->binding_sym);
    put_sym(c, "index", r->index_sym);
    if (r->for_iter != NULL) {
        put_method_call(c, "next", &r->for_iter->next);
        oc_strbuf_push_cstr(c->out, " iter=");
        put_type(c, r->for_iter->iter_type);
        oc_strbuf_push_cstr(c->out, " item=");
        put_type(c, r->for_iter->item_type);
    }
    if (r->has_comptime_if) {
        oc_strbuf_push_cstr(c->out, r->comptime_if_taken ? " comptime-taken" : " comptime-not-taken");
    }
    if (r->assert_diverges) oc_strbuf_push_cstr(c->out, " diverges");
    if (r->match_exhaustive) oc_strbuf_push_cstr(c->out, " exhaustive");
    oc_strbuf_push_char(c->out, '\n');
    if (r->match_arm_sym_offsets != NULL && s->kind == OC_STMT_MATCH) {
        for (size_t a = 0; a < s->as.match_stmt.arm_count; a++) {
            size_t lo = r->match_arm_sym_offsets[a];
            size_t hi = r->match_arm_sym_offsets[a + 1u];
            if (lo == hi) continue;
            indent(c, depth + 1);
            oc_strbuf_push_fmt(c->out, "arm %zu bindings", a);
            for (size_t k = lo; k < hi; k++) put_sym(c, "b", r->match_arm_syms[k]);
            oc_strbuf_push_char(c->out, '\n');
        }
    }
}

static void walk_stmt(DumpCtx *c, const OcStmt *s, int depth) {
    if (s == NULL) return;
    const OcStmtRes *r = oc_sema_stmt_res(c->res, s);
    if (r != NULL) {
        print_stmt_res(c, s, r, depth);
    }
    int d = depth + 1;
    switch (s->kind) {
        case OC_STMT_BLOCK:
            for (size_t i = 0; i < s->as.block.stmt_count; i++) walk_stmt(c, s->as.block.stmts[i], d);
            break;
        case OC_STMT_LET:
        case OC_STMT_VAR:
        case OC_STMT_CONST:
            walk_type_node(c, s->as.binding.type_ann, d);
            walk_expr(c, s->as.binding.init, d);
            break;
        case OC_STMT_RETURN:
            walk_expr(c, s->as.ret.value, d);
            break;
        case OC_STMT_DEFER:
        case OC_STMT_ERRDEFER:
            walk_stmt(c, s->as.defer_stmt.body, d);
            break;
        case OC_STMT_BREAK:
        case OC_STMT_CONTINUE:
            walk_expr(c, s->as.jump.value, d);
            break;
        case OC_STMT_IF:
            walk_expr(c, s->as.if_stmt.cond, d);
            walk_stmt(c, s->as.if_stmt.then_block, d);
            walk_stmt(c, s->as.if_stmt.else_branch, d);
            break;
        case OC_STMT_WHILE:
            walk_expr(c, s->as.while_stmt.cond, d);
            walk_stmt(c, s->as.while_stmt.body, d);
            break;
        case OC_STMT_FOR:
            walk_expr(c, s->as.for_stmt.iterable, d);
            walk_stmt(c, s->as.for_stmt.body, d);
            break;
        case OC_STMT_LOOP:
            walk_stmt(c, s->as.loop_stmt.body, d);
            break;
        case OC_STMT_MATCH:
            walk_expr(c, s->as.match_stmt.subject, d);
            for (size_t i = 0; i < s->as.match_stmt.arm_count; i++) {
                const OcMatchArm *arm = &s->as.match_stmt.arms[i];
                if (arm->pattern != NULL && arm->pattern->kind == OC_PAT_LIT) {
                    walk_expr(c, arm->pattern->as.lit_expr, d);
                } else if (arm->pattern != NULL && arm->pattern->kind == OC_PAT_PATH) {
                    walk_generic_args(c, arm->pattern->as.path.generic_args,
                                      arm->pattern->as.path.generic_arg_count, d);
                }
                walk_stmt(c, arm->body_block, d);
                walk_stmt(c, arm->body_stmt, d);
                walk_expr(c, arm->body_expr, d);
            }
            break;
        case OC_STMT_UNSAFE:
            walk_stmt(c, s->as.unsafe_stmt.body, d);
            break;
        case OC_STMT_WITH:
            walk_expr(c, s->as.with_stmt.init, d);
            walk_stmt(c, s->as.with_stmt.body, d);
            break;
        case OC_STMT_COMPTIME_IF:
            walk_expr(c, s->as.comptime_if.cond, d);
            walk_stmt(c, s->as.comptime_if.then_block, d);
            walk_stmt(c, s->as.comptime_if.else_branch, d);
            break;
        case OC_STMT_COMPTIME_ASSERT:
            walk_expr(c, s->as.comptime_assert.cond, d);
            break;
        case OC_STMT_ASSIGN:
            walk_expr(c, s->as.assign.lhs, d);
            walk_expr(c, s->as.assign.rhs, d);
            break;
        case OC_STMT_EXPR:
            walk_expr(c, s->as.expr_stmt.expr, d);
            break;
        case OC_STMT_ASSERT:
            walk_expr(c, s->as.assert_stmt.cond, d);
            walk_expr(c, s->as.assert_stmt.msg, d);
            break;
    }
}

static OcStr item_name(const OcItem *item) {
    switch (item->kind) {
        case OC_ITEM_FN:
        case OC_ITEM_EXTERN_FN: return item->as.fn_decl.name.name;
        case OC_ITEM_STRUCT: return item->as.struct_decl.name.name;
        case OC_ITEM_ENUM: return item->as.enum_decl.name.name;
        case OC_ITEM_ERROR: return item->as.error_decl.name.name;
        case OC_ITEM_CONST:
        case OC_ITEM_VAR: return item->as.const_decl.name.name;
        case OC_ITEM_TYPE_ALIAS: return item->as.type_alias.name.name;
        case OC_ITEM_INTERFACE: return item->as.interface_decl.name.name;
        case OC_ITEM_IMPORT:
        case OC_ITEM_IMPL: break;
    }
    return OC_STR_LIT("");
}

static void walk_fn_signature(DumpCtx *c, const OcItem *item, int depth) {
    for (size_t i = 0; i < item->as.fn_decl.param_count; i++) {
        walk_type_node(c, item->as.fn_decl.params[i].type, depth);
    }
    walk_type_node(c, item->as.fn_decl.ret_type, depth);
}

static void walk_item(DumpCtx *c, const OcItem *item, int depth) {
    if (item == NULL) return;
    const OcItemRes *r = oc_sema_item_res(c->res, item);
    if (r != NULL) {
        indent(c, depth);
        put_pos(c, item->span);
        oc_strbuf_push_fmt(c->out, " %s " OC_STR_FMT " : ", item_kind_name(item->kind),
                           OC_STR_ARG(item_name(item)));
        put_type(c, r->type);
        if (r->impl_owner != NULL) {
            oc_strbuf_push_fmt(c->out, " impl=" OC_STR_FMT, OC_STR_ARG(r->impl_owner->symbol_base));
        }
        oc_strbuf_push_char(c->out, '\n');
    }
    int d = depth + 1;
    for (size_t i = 0; i < item->attr_count; i++) {
        walk_exprs(c, item->attrs[i].args, item->attrs[i].arg_count, d);
    }
    switch (item->kind) {
        case OC_ITEM_IMPORT:
        case OC_ITEM_ERROR:
            break;
        case OC_ITEM_FN:
        case OC_ITEM_EXTERN_FN:
            walk_fn_signature(c, item, d);
            walk_stmt(c, item->as.fn_decl.body, d);
            break;
        case OC_ITEM_STRUCT:
            for (size_t i = 0; i < item->as.struct_decl.field_count; i++) {
                walk_type_node(c, item->as.struct_decl.fields[i].type, d);
                walk_expr(c, item->as.struct_decl.fields[i].default_value, d);
            }
            for (size_t i = 0; i < item->as.struct_decl.method_count; i++) {
                walk_item(c, item->as.struct_decl.methods[i], d);
            }
            break;
        case OC_ITEM_ENUM:
            for (size_t i = 0; i < item->as.enum_decl.variant_count; i++) {
                const OcEnumVariant *v = &item->as.enum_decl.variants[i];
                for (size_t k = 0; k < v->payload_count; k++) walk_type_node(c, v->payload_types[k], d);
                walk_expr(c, v->value, d);
            }
            break;
        case OC_ITEM_CONST:
        case OC_ITEM_VAR:
            walk_type_node(c, item->as.const_decl.type_ann, d);
            walk_expr(c, item->as.const_decl.value, d);
            break;
        case OC_ITEM_TYPE_ALIAS:
            walk_type_node(c, item->as.type_alias.target, d);
            break;
        case OC_ITEM_INTERFACE:
            for (size_t i = 0; i < item->as.interface_decl.method_count; i++) {
                walk_item(c, item->as.interface_decl.methods[i], d);
            }
            break;
        case OC_ITEM_IMPL:
            for (size_t i = 0; i < item->as.impl_decl.method_count; i++) {
                walk_item(c, item->as.impl_decl.methods[i], d);
            }
            break;
    }
}

static void walk_module(DumpCtx *c, const OcModule *mod) {
    c->source = mod->source;
    for (size_t i = 0; i < mod->item_count; i++) walk_item(c, mod->items[i], 1);
}

void oc_sema_dump_types(const OcProgram *prog, const OcSemaResult *res, OcStrBuf *out) {
    DumpCtx c = { .res = res, .source = NULL, .out = out };

    for (size_t i = 0; i < prog->module_count; i++) {
        const OcLoadedModule *m = &prog->modules[i];
        oc_strbuf_push_fmt(out, "module %s (%s)\n", m->is_root ? "<root>" : m->module_name,
                           m->source != NULL ? m->source->path : "?");
        walk_module(&c, &m->ast);
    }

    for (size_t i = 0; i < res->inst_fn_count; i++) {
        const OcInstFnEntry *e = &res->inst_fns[i];
        oc_strbuf_push_fmt(out, "instance " OC_STR_FMT, OC_STR_ARG(e->symbol_name));
        if (e->self_type != NULL) {
            oc_strbuf_push_cstr(out, " self=");
            oc_type_format(e->self_type, out);
        }
        oc_strbuf_push_fmt(out, " (%s)\n", e->source != NULL ? e->source->path : "?");
        c.source = e->source;
        walk_item(&c, e->item, 1);
    }

    for (size_t i = 0; i < res->gen_module_count; i++) {
        const OcGenModule *gm = res->gen_modules[i];
        oc_strbuf_push_fmt(out, "generated module %zu (%s)\n", i, gm->source.path);
        walk_module(&c, &gm->module);
    }

    for (size_t i = 0; i < res->impl_count; i++) {
        const OcImplInfo *impl = res->impls[i];
        oc_strbuf_push_cstr(out, "impl ");
        if (impl->iface != NULL) {
            oc_strbuf_push_fmt(out, OC_STR_FMT, OC_STR_ARG(impl->iface->name));
        } else {
            oc_strbuf_push_cstr(out, "-");
        }
        oc_strbuf_push_cstr(out, " for ");
        put_type(&c, impl->target);
        oc_strbuf_push_fmt(out, " symbol=" OC_STR_FMT "%s%s%s\n", OC_STR_ARG(impl->symbol_base),
                           impl->is_generic ? " generic" : "", impl->is_builtin ? " builtin" : "",
                           impl->bad ? " bad" : "");
        for (size_t k = 0; k < impl->method_count; k++) {
            oc_strbuf_push_fmt(out, "  method " OC_STR_FMT " : ", OC_STR_ARG(impl->methods[k].name));
            put_type(&c, impl->methods[k].fn_type);
            oc_strbuf_push_char(out, '\n');
        }
    }

    for (size_t i = 0; i < res->vtable_count; i++) {
        const OcVtableInfo *vt = res->vtables[i];
        oc_strbuf_push_fmt(out, "vtable " OC_STR_FMT "\n", OC_STR_ARG(vt->label));
        for (size_t k = 0; k < vt->entry_count; k++) {
            oc_strbuf_push_fmt(out, "  " OC_STR_FMT "\n", OC_STR_ARG(vt->entries[k]));
        }
    }

    for (size_t i = 0; i < res->error_set_count; i++) {
        const OcErrorSetInfo *es = res->error_sets[i];
        oc_strbuf_push_fmt(out, "error set " OC_STR_FMT OC_STR_FMT "\n", OC_STR_ARG(es->module_prefix),
                           OC_STR_ARG(es->name));
        for (size_t k = 0; k < es->variant_count; k++) {
            oc_strbuf_push_fmt(out, "  %" PRIu32 " " OC_STR_FMT "\n", es->first_code + (uint32_t)k,
                               OC_STR_ARG(es->variants[k].name));
        }
    }
}
