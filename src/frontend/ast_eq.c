#include "frontend/ast.h"

/* Structural AST equality: every node kind, name, literal text, flag and child is compared;
 * source spans are not. Doc comments compare without trailing whitespace. */

static bool type_eq(const OcTypeNode *a, const OcTypeNode *b);
static bool expr_eq(const OcExpr *a, const OcExpr *b);
static bool stmt_eq(const OcStmt *a, const OcStmt *b);
static bool item_eq(const OcItem *a, const OcItem *b);

static bool ident_eq(OcIdent a, OcIdent b) {
    return oc_str_eq(a.name, b.name);
}

static bool idents_eq(const OcIdent *a, const OcIdent *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (!ident_eq(a[i], b[i])) return false;
    }
    return true;
}

static OcStr trim_end(OcStr s) {
    while (s.len > 0 && (s.data[s.len - 1u] == ' ' || s.data[s.len - 1u] == '\t' ||
                         s.data[s.len - 1u] == '\r')) {
        s.len--;
    }
    return s;
}

static bool types_eq(OcTypeNode *const *a, OcTypeNode *const *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (!type_eq(a[i], b[i])) return false;
    }
    return true;
}

static bool exprs_eq(OcExpr *const *a, OcExpr *const *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (!expr_eq(a[i], b[i])) return false;
    }
    return true;
}

static bool generic_args_eq(const OcGenericArg *a, const OcGenericArg *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i].is_type != b[i].is_type) return false;
        if (a[i].is_type ? !type_eq(a[i].type_node, b[i].type_node)
                         : !expr_eq(a[i].expr_node, b[i].expr_node)) {
            return false;
        }
    }
    return true;
}

static bool generic_params_eq(const OcGenericParam *a, size_t an, const OcGenericParam *b, size_t bn) {
    if (an != bn) return false;
    for (size_t i = 0; i < an; i++) {
        if (a[i].kind != b[i].kind || !ident_eq(a[i].name, b[i].name)) return false;
        if (!type_eq(a[i].value_type, b[i].value_type)) return false;
        if (a[i].bound_count != b[i].bound_count) return false;
        if (!types_eq(a[i].bounds, b[i].bounds, a[i].bound_count)) return false;
    }
    return true;
}

static bool type_eq(const OcTypeNode *a, const OcTypeNode *b) {
    if (a == NULL || b == NULL) return a == b;
    if (a->kind != b->kind) return false;
    switch (a->kind) {
        case OC_TYPE_NAMED:
            return a->as.named.segment_count == b->as.named.segment_count &&
                   idents_eq(a->as.named.segments, b->as.named.segments, a->as.named.segment_count);
        case OC_TYPE_INSTANCE:
            return a->as.instance.segment_count == b->as.instance.segment_count &&
                   idents_eq(a->as.instance.segments, b->as.instance.segments,
                             a->as.instance.segment_count) &&
                   a->as.instance.arg_count == b->as.instance.arg_count &&
                   generic_args_eq(a->as.instance.args, b->as.instance.args, a->as.instance.arg_count);
        case OC_TYPE_PTR:
        case OC_TYPE_MANY_PTR:
        case OC_TYPE_SLICE:
            return a->as.ptr.is_mut == b->as.ptr.is_mut && type_eq(a->as.ptr.elem, b->as.ptr.elem);
        case OC_TYPE_ARRAY:
            return expr_eq(a->as.array.len_expr, b->as.array.len_expr) &&
                   type_eq(a->as.array.elem, b->as.array.elem);
        case OC_TYPE_OPTIONAL:
            return type_eq(a->as.optional.inner, b->as.optional.inner);
        case OC_TYPE_ERROR_UNION:
            return type_eq(a->as.error_union.ok_type, b->as.error_union.ok_type) &&
                   type_eq(a->as.error_union.err_type, b->as.error_union.err_type);
        case OC_TYPE_FN:
            return a->as.fn_type.is_c_abi == b->as.fn_type.is_c_abi &&
                   a->as.fn_type.param_count == b->as.fn_type.param_count &&
                   types_eq(a->as.fn_type.params, b->as.fn_type.params, a->as.fn_type.param_count) &&
                   type_eq(a->as.fn_type.ret_type, b->as.fn_type.ret_type);
        case OC_TYPE_DYN:
            return type_eq(a->as.dyn_type.iface, b->as.dyn_type.iface);
        case OC_TYPE_TUPLE:
            return a->as.tuple.count == b->as.tuple.count &&
                   types_eq(a->as.tuple.elems, b->as.tuple.elems, a->as.tuple.count);
    }
    return false;
}

static bool pattern_eq(const OcPattern *a, const OcPattern *b) {
    if (a == NULL || b == NULL) return a == b;
    if (a->kind != b->kind) return false;
    switch (a->kind) {
        case OC_PAT_WILDCARD:
            return true;
        case OC_PAT_LIT:
            return expr_eq(a->as.lit_expr, b->as.lit_expr);
        case OC_PAT_PATH:
            return a->as.path.segment_count == b->as.path.segment_count &&
                   idents_eq(a->as.path.segments, b->as.path.segments, a->as.path.segment_count) &&
                   a->as.path.generic_arg_count == b->as.path.generic_arg_count &&
                   generic_args_eq(a->as.path.generic_args, b->as.path.generic_args,
                                   a->as.path.generic_arg_count) &&
                   a->as.path.binding_count == b->as.path.binding_count &&
                   idents_eq(a->as.path.bindings, b->as.path.bindings, a->as.path.binding_count);
    }
    return false;
}

static bool expr_eq(const OcExpr *a, const OcExpr *b) {
    if (a == NULL || b == NULL) return a == b;
    if (a->kind != b->kind) return false;
    switch (a->kind) {
        case OC_EXPR_INT_LIT:
        case OC_EXPR_FLOAT_LIT:
        case OC_EXPR_CHAR_LIT:
        case OC_EXPR_STRING_LIT:
            return oc_str_eq(a->as.lit_text, b->as.lit_text);
        case OC_EXPR_BOOL_LIT:
            return a->as.bool_val == b->as.bool_val;
        case OC_EXPR_NULL_LIT:
        case OC_EXPR_SELF:
        case OC_EXPR_UNREACHABLE:
            return true;
        case OC_EXPR_IDENT:
            return ident_eq(a->as.ident, b->as.ident);
        case OC_EXPR_UNARY:
            return a->as.unary.op == b->as.unary.op && expr_eq(a->as.unary.operand, b->as.unary.operand);
        case OC_EXPR_BINARY:
            return a->as.binary.op == b->as.binary.op && expr_eq(a->as.binary.lhs, b->as.binary.lhs) &&
                   expr_eq(a->as.binary.rhs, b->as.binary.rhs);
        case OC_EXPR_CAST:
            return expr_eq(a->as.cast_expr.expr, b->as.cast_expr.expr) &&
                   type_eq(a->as.cast_expr.target_type, b->as.cast_expr.target_type);
        case OC_EXPR_CALL:
            return expr_eq(a->as.call.callee, b->as.call.callee) &&
                   a->as.call.arg_count == b->as.call.arg_count &&
                   exprs_eq(a->as.call.args, b->as.call.args, a->as.call.arg_count);
        case OC_EXPR_INDEX:
            return expr_eq(a->as.index.target, b->as.index.target) &&
                   expr_eq(a->as.index.index, b->as.index.index);
        case OC_EXPR_GENERIC_INST:
            return expr_eq(a->as.generic_inst.target, b->as.generic_inst.target) &&
                   a->as.generic_inst.arg_count == b->as.generic_inst.arg_count &&
                   generic_args_eq(a->as.generic_inst.args, b->as.generic_inst.args,
                                   a->as.generic_inst.arg_count);
        case OC_EXPR_FIELD:
            return ident_eq(a->as.field.field, b->as.field.field) &&
                   expr_eq(a->as.field.target, b->as.field.target);
        case OC_EXPR_DEREF:
            return expr_eq(a->as.deref.target, b->as.deref.target);
        case OC_EXPR_RANGE:
            return a->as.range.inclusive == b->as.range.inclusive &&
                   expr_eq(a->as.range.start, b->as.range.start) &&
                   expr_eq(a->as.range.end, b->as.range.end);
        case OC_EXPR_ARRAY_LIT:
        case OC_EXPR_TUPLE:
            return a->as.array_lit.elem_count == b->as.array_lit.elem_count &&
                   exprs_eq(a->as.array_lit.elems, b->as.array_lit.elems, a->as.array_lit.elem_count);
        case OC_EXPR_STRUCT_LIT:
            if (!type_eq(a->as.struct_lit.type_path, b->as.struct_lit.type_path)) return false;
            if (a->as.struct_lit.field_count != b->as.struct_lit.field_count) return false;
            for (size_t i = 0; i < a->as.struct_lit.field_count; i++) {
                if (!ident_eq(a->as.struct_lit.fields[i].name, b->as.struct_lit.fields[i].name) ||
                    !expr_eq(a->as.struct_lit.fields[i].value, b->as.struct_lit.fields[i].value)) {
                    return false;
                }
            }
            return true;
        case OC_EXPR_ORELSE:
            return expr_eq(a->as.orelse_expr.lhs, b->as.orelse_expr.lhs) &&
                   expr_eq(a->as.orelse_expr.fallback, b->as.orelse_expr.fallback);
        case OC_EXPR_CATCH:
            return a->as.catch_expr.has_binding == b->as.catch_expr.has_binding &&
                   (!a->as.catch_expr.has_binding ||
                    ident_eq(a->as.catch_expr.err_binding, b->as.catch_expr.err_binding)) &&
                   expr_eq(a->as.catch_expr.lhs, b->as.catch_expr.lhs) &&
                   stmt_eq(a->as.catch_expr.handler_block, b->as.catch_expr.handler_block) &&
                   expr_eq(a->as.catch_expr.handler_expr, b->as.catch_expr.handler_expr);
        case OC_EXPR_SIZEOF:
        case OC_EXPR_ALIGNOF:
            return type_eq(a->as.type_query.type_arg, b->as.type_query.type_arg);
        case OC_EXPR_COMPTIME:
            return expr_eq(a->as.comptime_expr.expr, b->as.comptime_expr.expr);
        case OC_EXPR_BUILTIN:
            return ident_eq(a->as.builtin.name, b->as.builtin.name) &&
                   type_eq(a->as.builtin.type_arg, b->as.builtin.type_arg) &&
                   a->as.builtin.arg_count == b->as.builtin.arg_count &&
                   exprs_eq(a->as.builtin.args, b->as.builtin.args, a->as.builtin.arg_count);
        case OC_EXPR_GROUP:
            return expr_eq(a->as.group.inner, b->as.group.inner);
        case OC_EXPR_STMT:
            return stmt_eq(a->as.stmt_expr.stmt, b->as.stmt_expr.stmt);
        case OC_EXPR_ARRAY_REPEAT:
            return expr_eq(a->as.array_repeat.value, b->as.array_repeat.value) &&
                   expr_eq(a->as.array_repeat.count, b->as.array_repeat.count);
    }
    return false;
}

static bool stmt_eq(const OcStmt *a, const OcStmt *b) {
    if (a == NULL || b == NULL) return a == b;
    if (a->kind != b->kind || !ident_eq(a->label, b->label)) return false;
    switch (a->kind) {
        case OC_STMT_BLOCK:
            if (a->as.block.stmt_count != b->as.block.stmt_count) return false;
            for (size_t i = 0; i < a->as.block.stmt_count; i++) {
                if (!stmt_eq(a->as.block.stmts[i], b->as.block.stmts[i])) return false;
            }
            return true;
        case OC_STMT_LET:
        case OC_STMT_VAR:
        case OC_STMT_CONST:
            return ident_eq(a->as.binding.name, b->as.binding.name) &&
                   a->as.binding.tuple_arity == b->as.binding.tuple_arity &&
                   type_eq(a->as.binding.type_ann, b->as.binding.type_ann) &&
                   expr_eq(a->as.binding.init, b->as.binding.init);
        case OC_STMT_RETURN:
            return expr_eq(a->as.ret.value, b->as.ret.value);
        case OC_STMT_DEFER:
        case OC_STMT_ERRDEFER:
            return stmt_eq(a->as.defer_stmt.body, b->as.defer_stmt.body);
        case OC_STMT_BREAK:
        case OC_STMT_CONTINUE:
            return ident_eq(a->as.jump.label, b->as.jump.label) &&
                   expr_eq(a->as.jump.value, b->as.jump.value);
        case OC_STMT_IF:
            return a->as.if_stmt.is_if_let == b->as.if_stmt.is_if_let &&
                   (!a->as.if_stmt.is_if_let ||
                    ident_eq(a->as.if_stmt.binding_name, b->as.if_stmt.binding_name)) &&
                   expr_eq(a->as.if_stmt.cond, b->as.if_stmt.cond) &&
                   stmt_eq(a->as.if_stmt.then_block, b->as.if_stmt.then_block) &&
                   stmt_eq(a->as.if_stmt.else_branch, b->as.if_stmt.else_branch);
        case OC_STMT_WHILE:
            return a->as.while_stmt.is_while_let == b->as.while_stmt.is_while_let &&
                   (!a->as.while_stmt.is_while_let ||
                    ident_eq(a->as.while_stmt.binding_name, b->as.while_stmt.binding_name)) &&
                   expr_eq(a->as.while_stmt.cond, b->as.while_stmt.cond) &&
                   stmt_eq(a->as.while_stmt.body, b->as.while_stmt.body);
        case OC_STMT_FOR:
            return a->as.for_stmt.has_index == b->as.for_stmt.has_index &&
                   (!a->as.for_stmt.has_index ||
                    ident_eq(a->as.for_stmt.index_var, b->as.for_stmt.index_var)) &&
                   ident_eq(a->as.for_stmt.iter_var, b->as.for_stmt.iter_var) &&
                   expr_eq(a->as.for_stmt.iterable, b->as.for_stmt.iterable) &&
                   stmt_eq(a->as.for_stmt.body, b->as.for_stmt.body);
        case OC_STMT_LOOP:
            return stmt_eq(a->as.loop_stmt.body, b->as.loop_stmt.body);
        case OC_STMT_MATCH:
            if (!expr_eq(a->as.match_stmt.subject, b->as.match_stmt.subject)) return false;
            if (a->as.match_stmt.arm_count != b->as.match_stmt.arm_count) return false;
            for (size_t i = 0; i < a->as.match_stmt.arm_count; i++) {
                const OcMatchArm *x = &a->as.match_stmt.arms[i];
                const OcMatchArm *y = &b->as.match_stmt.arms[i];
                if (!pattern_eq(x->pattern, y->pattern) || !stmt_eq(x->body_block, y->body_block) ||
                    !expr_eq(x->body_expr, y->body_expr) || !stmt_eq(x->body_stmt, y->body_stmt)) {
                    return false;
                }
            }
            return true;
        case OC_STMT_UNSAFE:
            return stmt_eq(a->as.unsafe_stmt.body, b->as.unsafe_stmt.body);
        case OC_STMT_WITH:
            return ident_eq(a->as.with_stmt.binding_name, b->as.with_stmt.binding_name) &&
                   expr_eq(a->as.with_stmt.init, b->as.with_stmt.init) &&
                   stmt_eq(a->as.with_stmt.body, b->as.with_stmt.body);
        case OC_STMT_COMPTIME_IF:
            return expr_eq(a->as.comptime_if.cond, b->as.comptime_if.cond) &&
                   stmt_eq(a->as.comptime_if.then_block, b->as.comptime_if.then_block) &&
                   stmt_eq(a->as.comptime_if.else_branch, b->as.comptime_if.else_branch);
        case OC_STMT_COMPTIME_ASSERT:
            return a->as.comptime_assert.has_msg == b->as.comptime_assert.has_msg &&
                   (!a->as.comptime_assert.has_msg ||
                    oc_str_eq(a->as.comptime_assert.msg, b->as.comptime_assert.msg)) &&
                   expr_eq(a->as.comptime_assert.cond, b->as.comptime_assert.cond);
        case OC_STMT_ASSIGN:
            return a->as.assign.op == b->as.assign.op && expr_eq(a->as.assign.lhs, b->as.assign.lhs) &&
                   expr_eq(a->as.assign.rhs, b->as.assign.rhs);
        case OC_STMT_EXPR:
            return expr_eq(a->as.expr_stmt.expr, b->as.expr_stmt.expr);
        case OC_STMT_ASSERT:
            return expr_eq(a->as.assert_stmt.cond, b->as.assert_stmt.cond) &&
                   expr_eq(a->as.assert_stmt.msg, b->as.assert_stmt.msg);
    }
    return false;
}

static bool items_eq(OcItem *const *a, OcItem *const *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (!item_eq(a[i], b[i])) return false;
    }
    return true;
}

static bool item_eq(const OcItem *a, const OcItem *b) {
    if (a == NULL || b == NULL) return a == b;
    if (a->kind != b->kind || a->is_pub != b->is_pub) return false;
    if (a->doc_count != b->doc_count || a->attr_count != b->attr_count) return false;
    for (size_t i = 0; i < a->doc_count; i++) {
        if (!oc_str_eq(trim_end(a->doc_comments[i]), trim_end(b->doc_comments[i]))) return false;
    }
    for (size_t i = 0; i < a->attr_count; i++) {
        if (!ident_eq(a->attrs[i].name, b->attrs[i].name) ||
            a->attrs[i].arg_count != b->attrs[i].arg_count ||
            !exprs_eq(a->attrs[i].args, b->attrs[i].args, a->attrs[i].arg_count)) {
            return false;
        }
    }
    switch (a->kind) {
        case OC_ITEM_IMPORT:
            return a->as.import_decl.path_count == b->as.import_decl.path_count &&
                   idents_eq(a->as.import_decl.path, b->as.import_decl.path, a->as.import_decl.path_count) &&
                   a->as.import_decl.has_alias == b->as.import_decl.has_alias &&
                   (!a->as.import_decl.has_alias ||
                    ident_eq(a->as.import_decl.alias, b->as.import_decl.alias));
        case OC_ITEM_FN:
        case OC_ITEM_EXTERN_FN:
            break; /* compared below */
        case OC_ITEM_STRUCT:
            if (a->as.struct_decl.is_extern != b->as.struct_decl.is_extern ||
                a->as.struct_decl.is_union != b->as.struct_decl.is_union ||
                !ident_eq(a->as.struct_decl.name, b->as.struct_decl.name) ||
                !generic_params_eq(a->as.struct_decl.generic_params, a->as.struct_decl.generic_param_count,
                                   b->as.struct_decl.generic_params, b->as.struct_decl.generic_param_count) ||
                a->as.struct_decl.field_count != b->as.struct_decl.field_count ||
                a->as.struct_decl.method_count != b->as.struct_decl.method_count) {
                return false;
            }
            for (size_t i = 0; i < a->as.struct_decl.field_count; i++) {
                const OcStructField *x = &a->as.struct_decl.fields[i];
                const OcStructField *y = &b->as.struct_decl.fields[i];
                if (x->is_pub != y->is_pub || !ident_eq(x->name, y->name) || !type_eq(x->type, y->type) ||
                    !expr_eq(x->default_value, y->default_value)) {
                    return false;
                }
            }
            return items_eq(a->as.struct_decl.methods, b->as.struct_decl.methods,
                            a->as.struct_decl.method_count);
        case OC_ITEM_ENUM:
            if (!ident_eq(a->as.enum_decl.name, b->as.enum_decl.name) ||
                !generic_params_eq(a->as.enum_decl.generic_params, a->as.enum_decl.generic_param_count,
                                   b->as.enum_decl.generic_params, b->as.enum_decl.generic_param_count) ||
                !type_eq(a->as.enum_decl.backing_type, b->as.enum_decl.backing_type) ||
                a->as.enum_decl.variant_count != b->as.enum_decl.variant_count) {
                return false;
            }
            for (size_t i = 0; i < a->as.enum_decl.variant_count; i++) {
                const OcEnumVariant *x = &a->as.enum_decl.variants[i];
                const OcEnumVariant *y = &b->as.enum_decl.variants[i];
                if (!ident_eq(x->name, y->name) || x->payload_count != y->payload_count ||
                    !types_eq(x->payload_types, y->payload_types, x->payload_count) ||
                    !expr_eq(x->value, y->value)) {
                    return false;
                }
            }
            return true;
        case OC_ITEM_ERROR:
            return ident_eq(a->as.error_decl.name, b->as.error_decl.name) &&
                   a->as.error_decl.variant_count == b->as.error_decl.variant_count &&
                   idents_eq(a->as.error_decl.variants, b->as.error_decl.variants,
                             a->as.error_decl.variant_count);
        case OC_ITEM_CONST:
        case OC_ITEM_VAR:
            return ident_eq(a->as.const_decl.name, b->as.const_decl.name) &&
                   type_eq(a->as.const_decl.type_ann, b->as.const_decl.type_ann) &&
                   expr_eq(a->as.const_decl.value, b->as.const_decl.value);
        case OC_ITEM_TYPE_ALIAS:
            return ident_eq(a->as.type_alias.name, b->as.type_alias.name) &&
                   type_eq(a->as.type_alias.target, b->as.type_alias.target);
        case OC_ITEM_INTERFACE:
            return ident_eq(a->as.interface_decl.name, b->as.interface_decl.name) &&
                   generic_params_eq(a->as.interface_decl.generic_params,
                                     a->as.interface_decl.generic_param_count,
                                     b->as.interface_decl.generic_params,
                                     b->as.interface_decl.generic_param_count) &&
                   a->as.interface_decl.method_count == b->as.interface_decl.method_count &&
                   items_eq(a->as.interface_decl.methods, b->as.interface_decl.methods,
                            a->as.interface_decl.method_count);
        case OC_ITEM_IMPL:
            return generic_params_eq(a->as.impl_decl.generic_params, a->as.impl_decl.generic_param_count,
                                     b->as.impl_decl.generic_params, b->as.impl_decl.generic_param_count) &&
                   type_eq(a->as.impl_decl.iface, b->as.impl_decl.iface) &&
                   type_eq(a->as.impl_decl.target, b->as.impl_decl.target) &&
                   a->as.impl_decl.method_count == b->as.impl_decl.method_count &&
                   items_eq(a->as.impl_decl.methods, b->as.impl_decl.methods, a->as.impl_decl.method_count);
    }
    if (a->kind != OC_ITEM_FN && a->kind != OC_ITEM_EXTERN_FN) return false;

    /* Functions */
    if (!ident_eq(a->as.fn_decl.name, b->as.fn_decl.name) ||
        !generic_params_eq(a->as.fn_decl.generic_params, a->as.fn_decl.generic_param_count,
                           b->as.fn_decl.generic_params, b->as.fn_decl.generic_param_count) ||
        a->as.fn_decl.param_count != b->as.fn_decl.param_count ||
        !type_eq(a->as.fn_decl.ret_type, b->as.fn_decl.ret_type) ||
        !stmt_eq(a->as.fn_decl.body, b->as.fn_decl.body) ||
        !oc_str_eq(a->as.fn_decl.abi, b->as.fn_decl.abi) ||
        a->as.fn_decl.is_variadic != b->as.fn_decl.is_variadic ||
        a->as.fn_decl.is_export != b->as.fn_decl.is_export) {
        return false;
    }
    for (size_t i = 0; i < a->as.fn_decl.param_count; i++) {
        const OcParam *x = &a->as.fn_decl.params[i];
        const OcParam *y = &b->as.fn_decl.params[i];
        if (x->is_self != y->is_self || x->is_mut != y->is_mut || x->self_kind != y->self_kind ||
            !ident_eq(x->name, y->name) || !type_eq(x->type, y->type)) {
            return false;
        }
    }
    return true;
}

bool oc_ast_module_equal(const OcModule *a, const OcModule *b) {
    OC_ASSERT(a != NULL && b != NULL);
    return a->item_count == b->item_count && items_eq(a->items, b->items, a->item_count);
}
