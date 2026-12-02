#include "sema/comptime.h"

#include <stdlib.h>
#include <string.h>

#define CT_MAX_STEPS 100000u
#define CT_MAX_DEPTH 64u

typedef enum {
    CT_OK = 0,
    CT_RETURN,
    CT_BREAK,
    CT_CONTINUE,
    CT_ERROR
} CtFlow;

typedef struct {
    OcStr name;
    OcConstVal val;
    uint32_t scope_depth;
} CtBinding;

typedef struct {
    OcSemaCtx *sema;
    CtBinding *vars;
    size_t var_count;
    size_t var_cap;
    uint32_t scope_depth;
    uint32_t call_depth;
    uint32_t steps;
    OcConstVal ret_val;
    bool has_ret;
} CtEnv;

static bool ct_step(CtEnv *env, OcSpan span) {
    if (++env->steps > CT_MAX_STEPS) {
        oc_sema_error(env->sema, span, "comptime evaluation exceeded step limit (%u steps)", CT_MAX_STEPS);
        return false;
    }
    return true;
}

static void ct_push_var(CtEnv *env, OcStr name, OcConstVal val) {
    if (env->var_count >= env->var_cap) {
        size_t nc = env->var_cap == 0 ? 32u : env->var_cap * 2u;
        env->vars = (CtBinding *)realloc(env->vars, nc * sizeof(CtBinding));
        OC_ASSERT(env->vars != NULL);
        env->var_cap = nc;
    }
    env->vars[env->var_count++] = (CtBinding){
        .name = name,
        .val = val,
        .scope_depth = env->scope_depth
    };
}

static CtBinding *ct_lookup_var(CtEnv *env, OcStr name) {
    for (size_t i = env->var_count; i > 0; i--) {
        if (oc_str_eq(env->vars[i - 1u].name, name)) {
            return &env->vars[i - 1u];
        }
    }
    return NULL;
}

static void ct_pop_scope(CtEnv *env, size_t base_var_count) {
    env->var_count = base_var_count;
}

static OcConstVal ct_make_i64(int64_t v) {
    if (v < 0) {
        uint64_t mag = (v == INT64_MIN) ? ((uint64_t)INT64_MAX + 1u) : (uint64_t)(-v);
        return (OcConstVal){
            .kind = OC_CONST_INT,
            .u64_val = mag,
            .i64_val = v,
            .is_negative = true
        };
    }
    return (OcConstVal){
        .kind = OC_CONST_INT,
        .u64_val = (uint64_t)v,
        .i64_val = v,
        .is_negative = false
    };
}

static OcConstVal ct_make_bool(bool b) {
    return (OcConstVal){
        .kind = OC_CONST_BOOL,
        .bool_val = b
    };
}

static int64_t ct_as_i64(const OcConstVal *v) {
    if (v->kind == OC_CONST_BOOL) return v->bool_val ? 1 : 0;
    return v->is_negative ? v->i64_val : (int64_t)v->u64_val;
}

static bool ct_eval_expr(CtEnv *env, const OcExpr *expr, OcConstVal *out);
static CtFlow ct_eval_stmt(CtEnv *env, const OcStmt *stmt);

static CtFlow ct_eval_block(CtEnv *env, const OcStmt *blk) {
    if (blk == NULL || blk->kind != OC_STMT_BLOCK) return CT_OK;
    size_t mark = env->var_count;
    env->scope_depth++;
    CtFlow flow = CT_OK;
    for (size_t i = 0; i < blk->as.block.stmt_count; i++) {
        flow = ct_eval_stmt(env, blk->as.block.stmts[i]);
        if (flow != CT_OK) break;
    }
    env->scope_depth--;
    ct_pop_scope(env, mark);
    return flow;
}

static bool ct_eval_call(CtEnv *env, const OcExpr *expr, OcConstVal *out) {
    if (env->call_depth >= CT_MAX_DEPTH) {
        oc_sema_error(env->sema, expr->span, "comptime recursion depth limit (%u) exceeded", CT_MAX_DEPTH);
        return false;
    }

    const OcSymbol *fn_sym = NULL;
    const OcExpr *callee = expr->as.call.callee;
    if (callee != NULL && callee->kind == OC_EXPR_IDENT) {
        fn_sym = oc_scope_lookup(env->sema->cur_module_scope, callee->as.ident.name);
    } else if (callee != NULL && callee->kind == OC_EXPR_FIELD) {
        const OcExpr *tgt = callee->as.field.target;
        if (tgt != NULL && tgt->kind == OC_EXPR_IDENT) {
            const OcSymbol *msym = oc_scope_lookup(env->sema->cur_module_scope, tgt->as.ident.name);
            if (msym != NULL && msym->kind == OC_SYM_IMPORT && msym->module_scope != NULL) {
                fn_sym = oc_scope_lookup_local(msym->module_scope, callee->as.field.field.name);
            }
        }
    }

    if (fn_sym == NULL || fn_sym->kind != OC_SYM_FN || fn_sym->is_extern ||
        fn_sym->item_decl == NULL || fn_sym->item_decl->kind != OC_ITEM_FN ||
        fn_sym->item_decl->as.fn_decl.body == NULL) {
        oc_sema_error(env->sema, expr->span,
                      "cannot evaluate call at comptime (target must be a pure Octopus function)");
        return false;
    }

    const OcItem *fn_item = fn_sym->item_decl;
    if (expr->as.call.arg_count != fn_item->as.fn_decl.param_count) {
        oc_sema_error(env->sema, expr->span, "wrong argument count in comptime call");
        return false;
    }

    OcConstVal *arg_vals = NULL;
    if (expr->as.call.arg_count > 0) {
        arg_vals = (OcConstVal *)malloc(expr->as.call.arg_count * sizeof(OcConstVal));
        OC_ASSERT(arg_vals != NULL);
        for (size_t i = 0; i < expr->as.call.arg_count; i++) {
            if (!ct_eval_expr(env, expr->as.call.args[i], &arg_vals[i])) {
                free(arg_vals);
                return false;
            }
        }
    }

    /* Isolate local variable frame for callee */
    CtEnv sub = {
        .sema = env->sema,
        .vars = NULL,
        .var_count = 0,
        .var_cap = 0,
        .scope_depth = 0,
        .call_depth = env->call_depth + 1u,
        .steps = env->steps,
        .ret_val = ct_make_i64(0),
        .has_ret = false
    };

    for (size_t i = 0; i < fn_item->as.fn_decl.param_count; i++) {
        ct_push_var(&sub, fn_item->as.fn_decl.params[i].name.name, arg_vals[i]);
    }
    free(arg_vals);

    CtFlow flow = ct_eval_block(&sub, fn_item->as.fn_decl.body);
    env->steps = sub.steps;
    free(sub.vars);

    if (flow == CT_ERROR) return false;
    if (sub.has_ret) {
        *out = sub.ret_val;
    } else {
        *out = ct_make_i64(0);
    }
    return true;
}

static bool ct_eval_expr(CtEnv *env, const OcExpr *expr, OcConstVal *out) {
    if (expr == NULL) return false;
    if (!ct_step(env, expr->span)) return false;

    switch (expr->kind) {
        case OC_EXPR_GROUP:
            return ct_eval_expr(env, expr->as.group.inner, out);

        case OC_EXPR_COMPTIME:
            return ct_eval_expr(env, expr->as.comptime_expr.expr, out);

        case OC_EXPR_INT_LIT: {
            uint64_t v = 0;
            if (!oc_parse_int_literal(expr->as.lit_text, &v)) {
                oc_sema_error(env->sema, expr->span, "integer literal out of range in comptime expression");
                return false;
            }
            *out = (OcConstVal){
                .kind = OC_CONST_INT,
                .u64_val = v,
                .i64_val = (int64_t)v,
                .is_negative = false
            };
            return true;
        }

        case OC_EXPR_BOOL_LIT:
            *out = ct_make_bool(expr->as.bool_val);
            return true;

        case OC_EXPR_CHAR_LIT: {
            uint32_t cp = 0;
            if (expr->as.lit_text.len >= 3u) {
                cp = (uint8_t)expr->as.lit_text.data[1];
                if (cp == '\\' && expr->as.lit_text.len >= 4u) {
                    char esc = expr->as.lit_text.data[2];
                    if (esc == 'n') cp = '\n';
                    else if (esc == 'r') cp = '\r';
                    else if (esc == 't') cp = '\t';
                    else if (esc == '0') cp = 0;
                    else cp = (uint8_t)esc;
                }
            }
            *out = ct_make_i64((int64_t)cp);
            return true;
        }

        case OC_EXPR_SIZEOF:
        case OC_EXPR_ALIGNOF: {
            OcType *t = oc_sema_resolve_type(env->sema, expr->as.type_query.type_arg);
            uint64_t sz = 0, al = 1;
            if (oc_type_is_error(t) || !oc_type_layout(t, &sz, &al)) {
                oc_sema_error(env->sema, expr->span, "cannot compute layout at comptime");
                return false;
            }
            uint64_t res = (expr->kind == OC_EXPR_SIZEOF) ? sz : al;
            *out = (OcConstVal){
                .kind = OC_CONST_INT,
                .u64_val = res,
                .i64_val = (int64_t)res,
                .is_negative = false
            };
            return true;
        }

        case OC_EXPR_IDENT: {
            CtBinding *b = ct_lookup_var(env, expr->as.ident.name);
            if (b != NULL) {
                *out = b->val;
                return true;
            }
            OcSymbol *sym = oc_scope_lookup(env->sema->scope, expr->as.ident.name);
            if (sym == NULL) sym = oc_scope_lookup(env->sema->cur_module_scope, expr->as.ident.name);
            if (sym != NULL && sym->kind == OC_SYM_CONST && sym->const_val.kind != OC_CONST_NONE) {
                *out = sym->const_val;
                return true;
            }
            oc_sema_error(env->sema, expr->span,
                          "identifier '" OC_STR_FMT "' is not a comptime-known value",
                          OC_STR_ARG(expr->as.ident.name));
            return false;
        }

        case OC_EXPR_FIELD: {
            const OcExpr *tgt = expr->as.field.target;
            if (tgt != NULL && tgt->kind == OC_EXPR_IDENT) {
                OcSymbol *msym = oc_scope_lookup(env->sema->cur_module_scope, tgt->as.ident.name);
                if (msym != NULL && msym->kind == OC_SYM_IMPORT && msym->module_scope != NULL) {
                    OcSymbol *cs = oc_scope_lookup_local(msym->module_scope, expr->as.field.field.name);
                    if (cs != NULL && cs->kind == OC_SYM_CONST && cs->const_val.kind != OC_CONST_NONE) {
                        *out = cs->const_val;
                        return true;
                    }
                }
            }
            oc_sema_error(env->sema, expr->span, "field access is not supported in comptime expression");
            return false;
        }

        case OC_EXPR_UNARY: {
            OcConstVal ov;
            if (!ct_eval_expr(env, expr->as.unary.operand, &ov)) return false;
            switch (expr->as.unary.op) {
                case OC_UNARY_NEG:
                    *out = ct_make_i64(-ct_as_i64(&ov));
                    return true;
                case OC_UNARY_POS:
                    *out = ov;
                    return true;
                case OC_UNARY_BIT_NOT:
                    *out = ct_make_i64(~ct_as_i64(&ov));
                    return true;
                case OC_UNARY_LOG_NOT:
                    *out = ct_make_bool(ov.kind == OC_CONST_BOOL ? !ov.bool_val : (ct_as_i64(&ov) == 0));
                    return true;
                default:
                    oc_sema_error(env->sema, expr->span, "unsupported unary operator in comptime expression");
                    return false;
            }
        }

        case OC_EXPR_BINARY: {
            OcBinaryOp op = expr->as.binary.op;
            OcConstVal lv;
            if (!ct_eval_expr(env, expr->as.binary.lhs, &lv)) return false;

            if (op == OC_BIN_LOG_AND) {
                if (lv.kind == OC_CONST_BOOL && !lv.bool_val) {
                    *out = ct_make_bool(false);
                    return true;
                }
                OcConstVal rv;
                if (!ct_eval_expr(env, expr->as.binary.rhs, &rv)) return false;
                *out = ct_make_bool(rv.kind == OC_CONST_BOOL ? rv.bool_val : (ct_as_i64(&rv) != 0));
                return true;
            }
            if (op == OC_BIN_LOG_OR) {
                if (lv.kind == OC_CONST_BOOL && lv.bool_val) {
                    *out = ct_make_bool(true);
                    return true;
                }
                OcConstVal rv;
                if (!ct_eval_expr(env, expr->as.binary.rhs, &rv)) return false;
                *out = ct_make_bool(rv.kind == OC_CONST_BOOL ? rv.bool_val : (ct_as_i64(&rv) != 0));
                return true;
            }

            OcConstVal rv;
            if (!ct_eval_expr(env, expr->as.binary.rhs, &rv)) return false;
            int64_t a = ct_as_i64(&lv);
            int64_t b = ct_as_i64(&rv);

            switch (op) {
                case OC_BIN_ADD:
                case OC_BIN_WRAP_ADD: *out = ct_make_i64((int64_t)((uint64_t)a + (uint64_t)b)); return true;
                case OC_BIN_SUB:
                case OC_BIN_WRAP_SUB: *out = ct_make_i64((int64_t)((uint64_t)a - (uint64_t)b)); return true;
                case OC_BIN_MUL:
                case OC_BIN_WRAP_MUL: *out = ct_make_i64((int64_t)((uint64_t)a * (uint64_t)b)); return true;
                case OC_BIN_DIV:
                    if (b == 0) {
                        oc_sema_error(env->sema, expr->span, "division by zero in comptime expression");
                        return false;
                    }
                    *out = ct_make_i64(a / b);
                    return true;
                case OC_BIN_MOD:
                    if (b == 0) {
                        oc_sema_error(env->sema, expr->span, "modulo by zero in comptime expression");
                        return false;
                    }
                    *out = ct_make_i64(a % b);
                    return true;
                case OC_BIN_BIT_AND: *out = ct_make_i64((int64_t)((uint64_t)a & (uint64_t)b)); return true;
                case OC_BIN_BIT_OR:  *out = ct_make_i64((int64_t)((uint64_t)a | (uint64_t)b)); return true;
                case OC_BIN_BIT_XOR: *out = ct_make_i64((int64_t)((uint64_t)a ^ (uint64_t)b)); return true;
                case OC_BIN_SHL:     *out = ct_make_i64((int64_t)((uint64_t)a << ((uint64_t)b & 63u))); return true;
                case OC_BIN_SHR:     *out = ct_make_i64(a >> ((uint64_t)b & 63u)); return true;
                case OC_BIN_EQ:      *out = ct_make_bool(a == b); return true;
                case OC_BIN_NEQ:     *out = ct_make_bool(a != b); return true;
                case OC_BIN_LT:      *out = ct_make_bool(a < b); return true;
                case OC_BIN_LE:      *out = ct_make_bool(a <= b); return true;
                case OC_BIN_GT:      *out = ct_make_bool(a > b); return true;
                case OC_BIN_GE:      *out = ct_make_bool(a >= b); return true;
                default: return false;
            }
        }

        case OC_EXPR_CAST: {
            OcConstVal sv;
            if (!ct_eval_expr(env, expr->as.cast_expr.expr, &sv)) return false;
            OcType *dst = oc_sema_resolve_type(env->sema, expr->as.cast_expr.target_type);
            if (dst != NULL && dst->kind == OC_TY_BOOL) {
                *out = ct_make_bool(ct_as_i64(&sv) != 0);
                return true;
            }
            int64_t v = ct_as_i64(&sv);
            if (dst != NULL) {
                switch (dst->kind) {
                    case OC_TY_I8:  v = (int8_t)v; break;
                    case OC_TY_U8:  v = (uint8_t)v; break;
                    case OC_TY_I16: v = (int16_t)v; break;
                    case OC_TY_U16: v = (uint16_t)v; break;
                    case OC_TY_I32: v = (int32_t)v; break;
                    case OC_TY_U32: v = (int64_t)(uint32_t)v; break;
                    default: break;
                }
            }
            *out = ct_make_i64(v);
            return true;
        }

        case OC_EXPR_CALL:
            return ct_eval_call(env, expr, out);

        default:
            oc_sema_error(env->sema, expr->span, "expression cannot be evaluated at comptime");
            return false;
    }
}

static CtFlow ct_eval_stmt(CtEnv *env, const OcStmt *stmt) {
    if (stmt == NULL) return CT_OK;
    if (!ct_step(env, stmt->span)) return CT_ERROR;

    switch (stmt->kind) {
        case OC_STMT_BLOCK:
            return ct_eval_block(env, stmt);

        case OC_STMT_LET:
        case OC_STMT_VAR:
        case OC_STMT_CONST: {
            OcConstVal v = ct_make_i64(0);
            if (stmt->as.binding.init != NULL) {
                if (!ct_eval_expr(env, stmt->as.binding.init, &v)) return CT_ERROR;
            }
            if (!oc_str_eq_cstr(stmt->as.binding.name.name, "_")) {
                ct_push_var(env, stmt->as.binding.name.name, v);
            }
            return CT_OK;
        }

        case OC_STMT_ASSIGN: {
            const OcExpr *lhs = stmt->as.assign.lhs;
            if (lhs == NULL || lhs->kind != OC_EXPR_IDENT) {
                oc_sema_error(env->sema, stmt->span, "unsupported assignment target in comptime evaluation");
                return CT_ERROR;
            }
            CtBinding *b = ct_lookup_var(env, lhs->as.ident.name);
            if (b == NULL) {
                oc_sema_error(env->sema, lhs->span, "undeclared variable in comptime assignment");
                return CT_ERROR;
            }
            OcConstVal rv;
            if (!ct_eval_expr(env, stmt->as.assign.rhs, &rv)) return CT_ERROR;
            int64_t cur = ct_as_i64(&b->val);
            int64_t rhs = ct_as_i64(&rv);
            switch (stmt->as.assign.op) {
                case OC_ASSIGN_EQ:      b->val = rv; break;
                case OC_ASSIGN_ADD:     b->val = ct_make_i64((int64_t)((uint64_t)cur + (uint64_t)rhs)); break;
                case OC_ASSIGN_SUB:     b->val = ct_make_i64((int64_t)((uint64_t)cur - (uint64_t)rhs)); break;
                case OC_ASSIGN_MUL:     b->val = ct_make_i64((int64_t)((uint64_t)cur * (uint64_t)rhs)); break;
                case OC_ASSIGN_DIV:
                    if (rhs == 0) { oc_sema_error(env->sema, stmt->span, "division by zero in comptime"); return CT_ERROR; }
                    b->val = ct_make_i64(cur / rhs);
                    break;
                case OC_ASSIGN_MOD:
                    if (rhs == 0) { oc_sema_error(env->sema, stmt->span, "modulo by zero in comptime"); return CT_ERROR; }
                    b->val = ct_make_i64(cur % rhs);
                    break;
                case OC_ASSIGN_BIT_AND: b->val = ct_make_i64((int64_t)((uint64_t)cur & (uint64_t)rhs)); break;
                case OC_ASSIGN_BIT_OR:  b->val = ct_make_i64((int64_t)((uint64_t)cur | (uint64_t)rhs)); break;
                case OC_ASSIGN_BIT_XOR: b->val = ct_make_i64((int64_t)((uint64_t)cur ^ (uint64_t)rhs)); break;
                case OC_ASSIGN_SHL:     b->val = ct_make_i64((int64_t)((uint64_t)cur << ((uint64_t)rhs & 63u))); break;
                case OC_ASSIGN_SHR:     b->val = ct_make_i64(cur >> ((uint64_t)rhs & 63u)); break;
            }
            return CT_OK;
        }

        case OC_STMT_IF: {
            OcConstVal cv;
            if (!ct_eval_expr(env, stmt->as.if_stmt.cond, &cv)) return CT_ERROR;
            bool cond = (cv.kind == OC_CONST_BOOL) ? cv.bool_val : (ct_as_i64(&cv) != 0);
            if (cond) {
                return ct_eval_block(env, stmt->as.if_stmt.then_block);
            } else if (stmt->as.if_stmt.else_branch != NULL) {
                return ct_eval_stmt(env, stmt->as.if_stmt.else_branch);
            }
            return CT_OK;
        }

        case OC_STMT_WHILE: {
            for (;;) {
                OcConstVal cv;
                if (!ct_eval_expr(env, stmt->as.while_stmt.cond, &cv)) return CT_ERROR;
                bool cond = (cv.kind == OC_CONST_BOOL) ? cv.bool_val : (ct_as_i64(&cv) != 0);
                if (!cond) break;
                CtFlow f = ct_eval_block(env, stmt->as.while_stmt.body);
                if (f == CT_BREAK) break;
                if (f == CT_CONTINUE) continue;
                if (f != CT_OK) return f;
            }
            return CT_OK;
        }

        case OC_STMT_FOR: {
            const OcExpr *it = stmt->as.for_stmt.iterable;
            if (it == NULL || it->kind != OC_EXPR_RANGE) {
                oc_sema_error(env->sema, stmt->span, "comptime 'for' requires a range expression");
                return CT_ERROR;
            }
            OcConstVal sv, ev;
            if (!ct_eval_expr(env, it->as.range.start, &sv)) return CT_ERROR;
            if (!ct_eval_expr(env, it->as.range.end, &ev)) return CT_ERROR;
            int64_t start = ct_as_i64(&sv);
            int64_t end = ct_as_i64(&ev);
            for (int64_t i = start; it->as.range.inclusive ? (i <= end) : (i < end); i++) {
                size_t mark = env->var_count;
                env->scope_depth++;
                if (!oc_str_eq_cstr(stmt->as.for_stmt.iter_var.name, "_")) {
                    ct_push_var(env, stmt->as.for_stmt.iter_var.name, ct_make_i64(i));
                }
                CtFlow f = ct_eval_block(env, stmt->as.for_stmt.body);
                env->scope_depth--;
                ct_pop_scope(env, mark);
                if (f == CT_BREAK) break;
                if (f == CT_CONTINUE) continue;
                if (f != CT_OK) return f;
            }
            return CT_OK;
        }

        case OC_STMT_LOOP: {
            for (;;) {
                CtFlow f = ct_eval_block(env, stmt->as.loop_stmt.body);
                if (f == CT_BREAK) break;
                if (f == CT_CONTINUE) continue;
                if (f != CT_OK) return f;
            }
            return CT_OK;
        }

        case OC_STMT_RETURN:
            if (stmt->as.ret.value != NULL) {
                if (!ct_eval_expr(env, stmt->as.ret.value, &env->ret_val)) return CT_ERROR;
            } else {
                env->ret_val = ct_make_i64(0);
            }
            env->has_ret = true;
            return CT_RETURN;

        case OC_STMT_BREAK:    return CT_BREAK;
        case OC_STMT_CONTINUE: return CT_CONTINUE;

        case OC_STMT_EXPR: {
            OcConstVal ignored;
            if (!ct_eval_expr(env, stmt->as.expr_stmt.expr, &ignored)) return CT_ERROR;
            return CT_OK;
        }

        default:
            oc_sema_error(env->sema, stmt->span, "statement is not allowed in comptime evaluation");
            return CT_ERROR;
    }
}

bool oc_comptime_eval_expr(OcSemaCtx *ctx, const OcExpr *expr, OcConstVal *out_val) {
    OC_ASSERT(ctx != NULL && expr != NULL && out_val != NULL);
    CtEnv env;
    memset(&env, 0, sizeof(env));
    env.sema = ctx;
    bool ok = ct_eval_expr(&env, expr, out_val);
    free(env.vars);
    return ok;
}
