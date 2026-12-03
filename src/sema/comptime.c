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
    const OcSourceFile *last_note_source;
    OcSpan last_note_span;
    bool has_note;
} CtErrorTrace;

typedef struct {
    OcSemaCtx *sema;
    CtErrorTrace *trace;
    CtBinding *vars;
    size_t var_count;
    size_t var_cap;
    uint32_t scope_depth;
    uint32_t call_depth;
    uint32_t steps;
    OcConstVal ret_val;
    bool has_ret;
    /* A `return` / `break` / `continue` reached inside an expression (an `if` used as a value):
     * the expression fails without an error and the enclosing statement takes this flow */
    CtFlow pending;
    OcStr jump_label;      /* Loop a `break` / `continue` leaves; empty for the innermost */
    OcConstVal break_val;  /* `break value` */
    bool has_break_val;
} CtEnv;

/* The flow of a statement whose expression failed: a pending jump, or an error */
static CtFlow ct_fail(CtEnv *env) {
    CtFlow f = env->pending;
    env->pending = CT_OK;
    return f != CT_OK ? f : CT_ERROR;
}

/* Whether a `break` / `continue` that reached `loop` is for it (and consumes its label) */
static bool ct_loop_owns(CtEnv *env, const OcStmt *loop) {
    if (env->jump_label.len == 0) return true;
    if (oc_str_eq(env->jump_label, loop->label.name)) {
        env->jump_label = OC_STR_LIT("");
        return true;
    }
    return false;
}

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

static OcConstVal ct_make_str(OcStr s) {
    return (OcConstVal){
        .kind = OC_CONST_STR,
        .str_val = s
    };
}

OcStr oc_comptime_decode_str_lit(OcArena *arena, OcStr lexeme) {
    const char *s = lexeme.data;
    size_t n = lexeme.len;
    if (n >= 2u && s[0] == '"' && s[n - 1u] == '"') {
        s++;
        n -= 2u;
    }
    char *buf = (char *)oc_arena_alloc(arena, n + 1u);
    OC_ASSERT(buf != NULL);
    size_t out_len = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\\' && i + 1u < n) {
            i++;
            switch (s[i]) {
                case 'n':  buf[out_len++] = '\n'; break;
                case 'r':  buf[out_len++] = '\r'; break;
                case 't':  buf[out_len++] = '\t'; break;
                case '\\': buf[out_len++] = '\\'; break;
                case '"':  buf[out_len++] = '"'; break;
                case '\'': buf[out_len++] = '\''; break;
                case '0':  buf[out_len++] = '\0'; break;
                default:   buf[out_len++] = s[i]; break;
            }
        } else {
            buf[out_len++] = s[i];
        }
    }
    buf[out_len] = '\0';
    return oc_str_from_parts(buf, out_len);
}

static int64_t ct_as_i64(const OcConstVal *v) {
    if (v->kind == OC_CONST_BOOL) return v->bool_val ? 1 : 0;
    return v->is_negative ? v->i64_val : (int64_t)v->u64_val;
}

/* --- Typed integer arithmetic: identical semantics to run time (see oc_int_eval) --- */

static const OcType *ct_expr_type(CtEnv *env, const OcExpr *expr) {
    if (expr == NULL) return NULL;
    return (const OcType *)oc_ptrmap_get(&env->sema->res->expr_types, expr);
}

static uint64_t ct_bits(const OcConstVal *v) {
    if (v->kind == OC_CONST_BOOL) return v->bool_val ? 1u : 0u;
    return v->is_negative ? (uint64_t)v->i64_val : v->u64_val;
}

static bool ct_type_is_unsigned(const OcType *t) {
    return t != NULL && oc_type_is_concrete_int(t) && !oc_type_is_signed_int(t);
}

static OcConstVal ct_from_bits(const OcType *t, uint64_t bits) {
    if (ct_type_is_unsigned(t)) {
        return (OcConstVal){
            .kind = OC_CONST_INT,
            .u64_val = bits,
            .i64_val = (int64_t)bits,
            .is_negative = false
        };
    }
    return ct_make_i64((int64_t)bits);
}

static bool ct_int_op(CtEnv *env, OcSpan span, const OcType *t, OcIntOp op,
                      const OcConstVal *a, const OcConstVal *b, OcConstVal *out) {
    uint64_t r = 0;
    switch (oc_int_eval(t, op, ct_bits(a), ct_bits(b), &r)) {
        case OC_INTEVAL_OK:
            *out = ct_from_bits(t, r);
            return true;
        case OC_INTEVAL_OVERFLOW:
            oc_sema_error(env->sema, span, "integer overflow in comptime evaluation (type '%s')",
                          oc_type_to_cstr(&env->sema->res->arena, t != NULL ? t : env->sema->res->types.ty_i64));
            return false;
        case OC_INTEVAL_DIV_ZERO:
            oc_sema_error(env->sema, span, "division by zero in comptime expression");
            return false;
        case OC_INTEVAL_SHIFT_RANGE:
            oc_sema_error(env->sema, span, "shift amount out of range in comptime expression");
            return false;
    }
    return false;
}

static bool ct_binop_to_intop(OcBinaryOp op, OcIntOp *out) {
    switch (op) {
        case OC_BIN_ADD:      *out = OC_INTOP_ADD; return true;
        case OC_BIN_SUB:      *out = OC_INTOP_SUB; return true;
        case OC_BIN_MUL:      *out = OC_INTOP_MUL; return true;
        case OC_BIN_WRAP_ADD: *out = OC_INTOP_WRAP_ADD; return true;
        case OC_BIN_WRAP_SUB: *out = OC_INTOP_WRAP_SUB; return true;
        case OC_BIN_WRAP_MUL: *out = OC_INTOP_WRAP_MUL; return true;
        case OC_BIN_DIV:      *out = OC_INTOP_DIV; return true;
        case OC_BIN_MOD:      *out = OC_INTOP_MOD; return true;
        case OC_BIN_BIT_AND:  *out = OC_INTOP_AND; return true;
        case OC_BIN_BIT_OR:   *out = OC_INTOP_OR; return true;
        case OC_BIN_BIT_XOR:  *out = OC_INTOP_XOR; return true;
        case OC_BIN_SHL:      *out = OC_INTOP_SHL; return true;
        case OC_BIN_SHR:      *out = OC_INTOP_SHR; return true;
        default:              return false;
    }
}

static bool ct_assignop_to_intop(OcAssignOp op, OcIntOp *out) {
    switch (op) {
        case OC_ASSIGN_ADD:     *out = OC_INTOP_ADD; return true;
        case OC_ASSIGN_SUB:     *out = OC_INTOP_SUB; return true;
        case OC_ASSIGN_MUL:     *out = OC_INTOP_MUL; return true;
        case OC_ASSIGN_DIV:     *out = OC_INTOP_DIV; return true;
        case OC_ASSIGN_MOD:     *out = OC_INTOP_MOD; return true;
        case OC_ASSIGN_BIT_AND: *out = OC_INTOP_AND; return true;
        case OC_ASSIGN_BIT_OR:  *out = OC_INTOP_OR; return true;
        case OC_ASSIGN_BIT_XOR: *out = OC_INTOP_XOR; return true;
        case OC_ASSIGN_SHL:     *out = OC_INTOP_SHL; return true;
        case OC_ASSIGN_SHR:     *out = OC_INTOP_SHR; return true;
        default:                return false;
    }
}

static bool ct_eval_expr(CtEnv *env, const OcExpr *expr, OcConstVal *out);
static CtFlow ct_eval_stmt(CtEnv *env, const OcStmt *stmt);
static CtFlow ct_eval_value_stmt(CtEnv *env, const OcStmt *stmt, OcConstVal *out);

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
        if (env->trace != NULL) {
            env->trace->has_note = true;
            env->trace->last_note_source = env->sema->source;
            env->trace->last_note_span = expr->span;
        }
        return false;
    }

    const OcSymbol *fn_sym = NULL;
    const OcExpr *callee = expr->as.call.callee;
    if (callee != NULL) {
        fn_sym = oc_sema_expr_symbol(env->sema->res, callee);
    }
    if (fn_sym == NULL && callee != NULL && callee->kind == OC_EXPR_IDENT) {
        fn_sym = oc_scope_lookup(env->sema->cur_module_scope, callee->as.ident.name);
    } else if (fn_sym == NULL && callee != NULL && callee->kind == OC_EXPR_FIELD) {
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

    /* Evaluation uses the callee's recorded expression types (integer widths): make sure its
     * body has been checked. Imported modules are analyzed first, so this only checks bodies
     * of the current module that pass 3 has not reached yet. */
    if (oc_scope_lookup_local(env->sema->cur_module_scope, fn_item->as.fn_decl.name.name) == fn_sym &&
        !oc_sema_ensure_fn_body_checked(env->sema, fn_item, fn_sym->type, NULL)) {
        oc_sema_error(env->sema, expr->span,
                      "cannot evaluate '" OC_STR_FMT "' at comptime while its own body is being checked",
                      OC_STR_ARG(fn_item->as.fn_decl.name.name));
        return false;
    }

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
        .trace = env->trace,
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

    /* Switch diagnostic source and module scope when evaluating an imported or instantiated callee */
    const OcSourceFile *saved_source = env->sema->source;
    OcScope *saved_mod_scope = env->sema->cur_module_scope;
    OcScope *saved_scope = env->sema->scope;
    if (fn_sym->def_source != NULL && fn_sym->def_module_scope != NULL) {
        env->sema->source = fn_sym->def_source;
        env->sema->cur_module_scope = fn_sym->def_module_scope;
        env->sema->scope = fn_sym->def_module_scope;
    } else if (env->sema->prog != NULL) {
        for (size_t m = 0; m < env->sema->prog->module_count; m++) {
            const OcLoadedModule *lm = &env->sema->prog->modules[m];
            bool found = false;
            for (size_t it = 0; it < lm->ast.item_count; it++) {
                if (lm->ast.items[it] == fn_item) {
                    found = true;
                    break;
                }
            }
            if (found) {
                env->sema->source = lm->source;
                if (m < env->sema->res->module_scope_count) {
                    env->sema->cur_module_scope = env->sema->res->module_scopes[m];
                    env->sema->scope = env->sema->res->module_scopes[m];
                }
                break;
            }
        }
    }

    CtFlow flow = ct_eval_block(&sub, fn_item->as.fn_decl.body);
    env->sema->source = saved_source;
    env->sema->cur_module_scope = saved_mod_scope;
    env->sema->scope = saved_scope;
    env->steps = sub.steps;
    free(sub.vars);

    if (flow == CT_ERROR) {
        if (env->trace == NULL || !env->trace->has_note ||
            env->trace->last_note_source != env->sema->source ||
            env->trace->last_note_span.start != expr->span.start ||
            env->trace->last_note_span.end != expr->span.end) {
            oc_sema_note(env->sema, expr->span, "in comptime call to '" OC_STR_FMT "'",
                         OC_STR_ARG(fn_item->as.fn_decl.name.name));
            if (env->trace != NULL) {
                env->trace->has_note = true;
                env->trace->last_note_source = env->sema->source;
                env->trace->last_note_span = expr->span;
            }
        }
        return false;
    }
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

        case OC_EXPR_STMT: {
            CtFlow f = ct_eval_value_stmt(env, expr->as.stmt_expr.stmt, out);
            if (f == CT_OK) return true;
            if (f != CT_ERROR) env->pending = f;
            return false;
        }

        case OC_EXPR_UNREACHABLE:
            oc_sema_error(env->sema, expr->span, "comptime evaluation reached 'unreachable'");
            return false;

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

        case OC_EXPR_STRING_LIT:
            *out = ct_make_str(oc_comptime_decode_str_lit(&env->sema->res->arena, expr->as.lit_text));
            return true;

        case OC_EXPR_BUILTIN: {
            if (oc_str_eq_cstr(expr->as.builtin.name.name, "panic")) {
                OcStr msg = { NULL, 0u };
                if (expr->as.builtin.arg_count == 1u &&
                    oc_sema_expr_const_str(env->sema->res, expr->as.builtin.args[0], &msg)) {
                    oc_sema_error(env->sema, expr->span, "comptime evaluation panicked: " OC_STR_FMT,
                                  OC_STR_ARG(msg));
                } else {
                    oc_sema_error(env->sema, expr->span, "comptime evaluation panicked");
                }
                return false;
            }
            OcStr cached_s;
            if (oc_sema_expr_const_str(env->sema->res, expr, &cached_s)) {
                *out = ct_make_str(cached_s);
                return true;
            }
            uint64_t cached_u = 0;
            if (oc_sema_expr_const_u64(env->sema->res, expr, &cached_u)) {
                const OcType *bt = oc_sema_expr_type(env->sema->res, expr);
                if (bt != NULL && bt->kind == OC_TY_BOOL) {
                    *out = ct_make_bool(cached_u != 0u);
                } else {
                    *out = (OcConstVal){
                        .kind = OC_CONST_INT,
                        .u64_val = cached_u,
                        .i64_val = (int64_t)cached_u,
                        .is_negative = false
                    };
                }
                return true;
            }
            OcType *bty = NULL;
            return oc_comptime_eval_builtin(env->sema, expr, &bty, out);
        }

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
            uint64_t cached_sz = 0;
            if (oc_sema_expr_const_u64(env->sema->res, expr, &cached_sz)) {
                *out = (OcConstVal){
                    .kind = OC_CONST_INT,
                    .u64_val = cached_sz,
                    .i64_val = (int64_t)cached_sz,
                    .is_negative = false
                };
                return true;
            }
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
            const OcSymbol *rsym = oc_sema_expr_symbol(env->sema->res, expr);
            if (rsym != NULL && rsym->kind == OC_SYM_CONST && rsym->const_val.kind != OC_CONST_NONE) {
                *out = rsym->const_val;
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
            OcConstVal tv;
            if (ct_eval_expr(env, tgt, &tv) && tv.kind == OC_CONST_STR &&
                oc_str_eq_cstr(expr->as.field.field.name, "len")) {
                *out = ct_make_i64((int64_t)tv.str_val.len);
                return true;
            }
            oc_sema_error(env->sema, expr->span, "field access is not supported in comptime expression");
            return false;
        }

        case OC_EXPR_INDEX: {
            OcConstVal tv, iv;
            if (!ct_eval_expr(env, expr->as.index.target, &tv)) return false;
            if (!ct_eval_expr(env, expr->as.index.index, &iv)) return false;
            if (tv.kind == OC_CONST_STR) {
                int64_t idx = ct_as_i64(&iv);
                if (idx < 0 || (size_t)idx >= tv.str_val.len) {
                    oc_sema_error(env->sema, expr->span, "comptime string index out of bounds");
                    return false;
                }
                *out = ct_make_i64((uint8_t)tv.str_val.data[idx]);
                return true;
            }
            oc_sema_error(env->sema, expr->span, "indexing is only supported on strings in comptime expressions");
            return false;
        }

        case OC_EXPR_UNARY: {
            OcConstVal ov;
            if (!ct_eval_expr(env, expr->as.unary.operand, &ov)) return false;
            switch (expr->as.unary.op) {
                case OC_UNARY_NEG: {
                    OcConstVal zero = ct_make_i64(0);
                    return ct_int_op(env, expr->span, ct_expr_type(env, expr), OC_INTOP_SUB, &zero, &ov, out);
                }
                case OC_UNARY_POS:
                    *out = ov;
                    return true;
                case OC_UNARY_BIT_NOT: {
                    const OcType *t = ct_expr_type(env, expr);
                    *out = ct_from_bits(t, oc_int_canonical(t, ~ct_bits(&ov)));
                    return true;
                }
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
            if (lv.kind == OC_CONST_STR && rv.kind == OC_CONST_STR) {
                if (op == OC_BIN_EQ) {
                    *out = ct_make_bool(oc_str_eq(lv.str_val, rv.str_val));
                    return true;
                }
                if (op == OC_BIN_NEQ) {
                    *out = ct_make_bool(!oc_str_eq(lv.str_val, rv.str_val));
                    return true;
                }
                oc_sema_error(env->sema, expr->span, "unsupported string operator in comptime expression");
                return false;
            }
            OcIntOp iop = OC_INTOP_ADD;
            if (ct_binop_to_intop(op, &iop)) {
                return ct_int_op(env, expr->span, ct_expr_type(env, expr), iop, &lv, &rv, out);
            }

            /* Comparisons: unsigned operands compare as unsigned 64-bit patterns */
            uint64_t ua = ct_bits(&lv);
            uint64_t ub = ct_bits(&rv);
            int64_t a = (int64_t)ua;
            int64_t b = (int64_t)ub;
            bool uns = ct_type_is_unsigned(ct_expr_type(env, expr->as.binary.lhs));
            switch (op) {
                case OC_BIN_EQ:      *out = ct_make_bool(ua == ub); return true;
                case OC_BIN_NEQ:     *out = ct_make_bool(ua != ub); return true;
                case OC_BIN_LT:      *out = ct_make_bool(uns ? ua < ub : a < b); return true;
                case OC_BIN_LE:      *out = ct_make_bool(uns ? ua <= ub : a <= b); return true;
                case OC_BIN_GT:      *out = ct_make_bool(uns ? ua > ub : a > b); return true;
                case OC_BIN_GE:      *out = ct_make_bool(uns ? ua >= ub : a >= b); return true;
                default: return false;
            }
        }

        case OC_EXPR_CAST: {
            OcConstVal sv;
            if (!ct_eval_expr(env, expr->as.cast_expr.expr, &sv)) return false;
            const OcType *dst = oc_sema_expr_type(env->sema->res, expr);
            if (dst == NULL) {
                dst = oc_sema_resolve_type(env->sema, expr->as.cast_expr.target_type);
            }
            if (dst != NULL && dst->kind == OC_TY_BOOL) {
                *out = ct_make_bool(ct_as_i64(&sv) != 0);
                return true;
            }
            /* `as` between integers is an explicit truncating / extending conversion */
            *out = ct_from_bits(dst, oc_int_canonical(dst, ct_bits(&sv)));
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
                if (!ct_eval_expr(env, stmt->as.binding.init, &v)) return ct_fail(env);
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
            if (!ct_eval_expr(env, stmt->as.assign.rhs, &rv)) return ct_fail(env);
            if (stmt->as.assign.op == OC_ASSIGN_EQ) {
                b->val = rv;
                return CT_OK;
            }
            OcIntOp iop = OC_INTOP_ADD;
            if (!ct_assignop_to_intop(stmt->as.assign.op, &iop)) {
                oc_sema_error(env->sema, stmt->span, "unsupported assignment operator in comptime evaluation");
                return CT_ERROR;
            }
            OcConstVal res;
            if (!ct_int_op(env, stmt->span, ct_expr_type(env, lhs), iop, &b->val, &rv, &res)) return CT_ERROR;
            b->val = res;
            return CT_OK;
        }

        case OC_STMT_IF: {
            OcConstVal cv;
            if (!ct_eval_expr(env, stmt->as.if_stmt.cond, &cv)) return ct_fail(env);
            bool cond = (cv.kind == OC_CONST_BOOL) ? cv.bool_val : (ct_as_i64(&cv) != 0);
            if (cond) {
                return ct_eval_block(env, stmt->as.if_stmt.then_block);
            } else if (stmt->as.if_stmt.else_branch != NULL) {
                return ct_eval_stmt(env, stmt->as.if_stmt.else_branch);
            }
            return CT_OK;
        }

        case OC_STMT_WHILE: {
            if (stmt->as.while_stmt.is_while_let) {
                oc_sema_error(env->sema, stmt->span, "'while let' is not supported in comptime evaluation");
                return CT_ERROR;
            }
            for (;;) {
                OcConstVal cv;
                if (!ct_eval_expr(env, stmt->as.while_stmt.cond, &cv)) return ct_fail(env);
                bool cond = (cv.kind == OC_CONST_BOOL) ? cv.bool_val : (ct_as_i64(&cv) != 0);
                if (!cond) break;
                CtFlow f = ct_eval_block(env, stmt->as.while_stmt.body);
                if (f == CT_BREAK || f == CT_CONTINUE) {
                    if (!ct_loop_owns(env, stmt)) return f;
                    if (f == CT_BREAK) break;
                    continue;
                }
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
            if (!ct_eval_expr(env, it->as.range.start, &sv)) return ct_fail(env);
            if (!ct_eval_expr(env, it->as.range.end, &ev)) return ct_fail(env);
            int64_t start = ct_as_i64(&sv);
            int64_t end = ct_as_i64(&ev);
            int64_t count = 0;
            for (int64_t i = start; it->as.range.inclusive ? (i <= end) : (i < end); i++, count++) {
                size_t mark = env->var_count;
                env->scope_depth++;
                if (stmt->as.for_stmt.has_index && !oc_str_eq_cstr(stmt->as.for_stmt.index_var.name, "_")) {
                    ct_push_var(env, stmt->as.for_stmt.index_var.name, ct_make_i64(count));
                }
                if (!oc_str_eq_cstr(stmt->as.for_stmt.iter_var.name, "_")) {
                    ct_push_var(env, stmt->as.for_stmt.iter_var.name, ct_make_i64(i));
                }
                CtFlow f = ct_eval_block(env, stmt->as.for_stmt.body);
                env->scope_depth--;
                ct_pop_scope(env, mark);
                if (f == CT_BREAK || f == CT_CONTINUE) {
                    if (!ct_loop_owns(env, stmt)) return f;
                    if (f == CT_BREAK) break;
                    continue;
                }
                if (f != CT_OK) return f;
            }
            return CT_OK;
        }

        case OC_STMT_LOOP: {
            for (;;) {
                CtFlow f = ct_eval_block(env, stmt->as.loop_stmt.body);
                if (f == CT_BREAK || f == CT_CONTINUE) {
                    if (!ct_loop_owns(env, stmt)) return f;
                    if (f == CT_BREAK) {
                        env->has_break_val = false;
                        break;
                    }
                    continue;
                }
                if (f != CT_OK) return f;
            }
            return CT_OK;
        }

        case OC_STMT_RETURN:
            if (stmt->as.ret.value != NULL) {
                if (!ct_eval_expr(env, stmt->as.ret.value, &env->ret_val)) return ct_fail(env);
            } else {
                env->ret_val = ct_make_i64(0);
            }
            env->has_ret = true;
            return CT_RETURN;

        case OC_STMT_BREAK:
        case OC_STMT_CONTINUE:
            if (stmt->kind == OC_STMT_BREAK && stmt->as.jump.value != NULL) {
                if (!ct_eval_expr(env, stmt->as.jump.value, &env->break_val)) return ct_fail(env);
                env->has_break_val = true;
            }
            env->jump_label = stmt->as.jump.label.name;
            return stmt->kind == OC_STMT_BREAK ? CT_BREAK : CT_CONTINUE;

        case OC_STMT_ASSERT: {
            OcConstVal cv;
            if (!ct_eval_expr(env, stmt->as.assert_stmt.cond, &cv)) return ct_fail(env);
            bool ok = (cv.kind == OC_CONST_BOOL) ? cv.bool_val : (ct_as_i64(&cv) != 0);
            if (!ok) {
                OcStr msg = { NULL, 0u };
                if (stmt->as.assert_stmt.msg != NULL &&
                    oc_sema_expr_const_str(env->sema->res, stmt->as.assert_stmt.msg, &msg)) {
                    oc_sema_error(env->sema, stmt->span, "assertion failed during comptime evaluation: " OC_STR_FMT,
                                  OC_STR_ARG(msg));
                } else {
                    oc_sema_error(env->sema, stmt->span, "assertion failed during comptime evaluation");
                }
                return CT_ERROR;
            }
            return CT_OK;
        }

        case OC_STMT_UNSAFE:
            return ct_eval_block(env, stmt->as.unsafe_stmt.body);

        case OC_STMT_EXPR: {
            OcConstVal ignored;
            if (!ct_eval_expr(env, stmt->as.expr_stmt.expr, &ignored)) return ct_fail(env);
            return CT_OK;
        }

        default:
            oc_sema_error(env->sema, stmt->span, "statement is not allowed in comptime evaluation");
            return CT_ERROR;
    }
}

static CtFlow ct_eval_value_block(CtEnv *env, const OcStmt *blk, OcConstVal *out) {
    if (blk == NULL || blk->kind != OC_STMT_BLOCK) return CT_ERROR;
    size_t mark = env->var_count;
    env->scope_depth++;
    CtFlow flow = CT_OK;
    size_t n = blk->as.block.stmt_count;
    for (size_t i = 0; i < n; i++) {
        flow = (i + 1u == n) ? ct_eval_value_stmt(env, blk->as.block.stmts[i], out)
                             : ct_eval_stmt(env, blk->as.block.stmts[i]);
        if (flow != CT_OK) break;
    }
    if (n == 0u) flow = CT_ERROR;
    env->scope_depth--;
    ct_pop_scope(env, mark);
    return flow;
}

/* A statement that gives the value of an `if` / block / `loop` used as a value */
static CtFlow ct_eval_value_stmt(CtEnv *env, const OcStmt *stmt, OcConstVal *out) {
    if (stmt == NULL) return CT_ERROR;
    if (!ct_step(env, stmt->span)) return CT_ERROR;
    switch (stmt->kind) {
        case OC_STMT_EXPR:
            if (!ct_eval_expr(env, stmt->as.expr_stmt.expr, out)) return ct_fail(env);
            return CT_OK;
        case OC_STMT_BLOCK:
            return ct_eval_value_block(env, stmt, out);
        case OC_STMT_UNSAFE:
            return ct_eval_value_block(env, stmt->as.unsafe_stmt.body, out);
        case OC_STMT_IF: {
            if (stmt->as.if_stmt.is_if_let) break;
            OcConstVal cv;
            if (!ct_eval_expr(env, stmt->as.if_stmt.cond, &cv)) return ct_fail(env);
            bool cond = (cv.kind == OC_CONST_BOOL) ? cv.bool_val : (ct_as_i64(&cv) != 0);
            if (cond) return ct_eval_value_block(env, stmt->as.if_stmt.then_block, out);
            return ct_eval_value_stmt(env, stmt->as.if_stmt.else_branch, out);
        }
        case OC_STMT_LOOP:
            for (;;) {
                CtFlow f = ct_eval_block(env, stmt->as.loop_stmt.body);
                if (f == CT_BREAK || f == CT_CONTINUE) {
                    if (!ct_loop_owns(env, stmt)) return f;
                    if (f == CT_CONTINUE) continue;
                    if (!env->has_break_val) return CT_ERROR;
                    *out = env->break_val;
                    env->has_break_val = false;
                    return CT_OK;
                }
                if (f != CT_OK) return f;
            }
        default: {
            CtFlow f = ct_eval_stmt(env, stmt);
            if (f != CT_OK) return f;
            break;
        }
    }
    oc_sema_error(env->sema, stmt->span, "this construct is not supported as a value in comptime evaluation");
    return CT_ERROR;
}

bool oc_comptime_eval_expr(OcSemaCtx *ctx, const OcExpr *expr, OcConstVal *out_val) {
    OC_ASSERT(ctx != NULL && expr != NULL && out_val != NULL);
    CtErrorTrace trace = { 0 };
    CtEnv env;
    memset(&env, 0, sizeof(env));
    env.sema = ctx;
    env.trace = &trace;
    bool ok = ct_eval_expr(&env, expr, out_val);
    free(env.vars);
    return ok;
}

bool oc_comptime_eval_builtin(OcSemaCtx *ctx, const OcExpr *expr, OcType **out_type, OcConstVal *out_val) {
    OC_ASSERT(ctx != NULL && expr != NULL && expr->kind == OC_EXPR_BUILTIN);
    OcTypeTable *tt = &ctx->res->types;
    OcStr bname = expr->as.builtin.name.name;

    if (oc_str_eq_cstr(bname, "target_os")) {
        if (expr->as.builtin.type_arg != NULL || expr->as.builtin.arg_count != 0u) {
            oc_sema_error(ctx, expr->span, "'@target_os' takes no arguments");
            if (out_type != NULL) *out_type = tt->ty_error;
            return false;
        }
#if defined(_WIN32)
        OcStr os_name = OC_STR_LIT("windows");
#elif defined(__APPLE__)
        OcStr os_name = OC_STR_LIT("macos");
#else
        OcStr os_name = OC_STR_LIT("linux");
#endif
        if (out_type != NULL) *out_type = tt->ty_str;
        if (out_val != NULL) *out_val = ct_make_str(os_name);
        return true;
    }

    if (oc_str_eq_cstr(bname, "compile_error")) {
        if (expr->as.builtin.arg_count != 1u) {
            oc_sema_error(ctx, expr->span, "'@compile_error' requires 1 string message argument");
            if (out_type != NULL) *out_type = tt->ty_error;
            return false;
        }
        OcConstVal mv;
        memset(&mv, 0, sizeof(mv));
        if (oc_comptime_eval_expr(ctx, expr->as.builtin.args[0], &mv) && mv.kind == OC_CONST_STR) {
            oc_sema_error(ctx, expr->span, "compile error: " OC_STR_FMT, OC_STR_ARG(mv.str_val));
        } else {
            oc_sema_error(ctx, expr->span, "compile error triggered");
        }
        if (out_type != NULL) *out_type = tt->ty_noreturn;
        return false;
    }

    /* All remaining builtins require a leading Type argument */
    if (expr->as.builtin.type_arg == NULL) {
        oc_sema_error(ctx, expr->span, "unknown or malformed builtin '@" OC_STR_FMT "'", OC_STR_ARG(bname));
        if (out_type != NULL) *out_type = tt->ty_error;
        return false;
    }

    OcType *ty = oc_sema_resolve_type(ctx, expr->as.builtin.type_arg);
    if (oc_type_is_error(ty)) {
        if (out_type != NULL) *out_type = tt->ty_error;
        return false;
    }

    if (oc_str_eq_cstr(bname, "type_name")) {
        if (expr->as.builtin.arg_count != 0u) {
            oc_sema_error(ctx, expr->span, "'@type_name' takes 1 type argument");
            if (out_type != NULL) *out_type = tt->ty_error;
            return false;
        }
        const char *ts = oc_type_to_cstr(&ctx->res->arena, ty);
        if (out_type != NULL) *out_type = tt->ty_str;
        if (out_val != NULL) *out_val = ct_make_str(oc_str_from_cstr(ts));
        return true;
    }

    if (oc_str_eq_cstr(bname, "field_count")) {
        if (expr->as.builtin.arg_count != 0u) {
            oc_sema_error(ctx, expr->span, "'@field_count' takes 1 type argument");
            if (out_type != NULL) *out_type = tt->ty_error;
            return false;
        }
        uint64_t cnt = 0;
        if (ty->kind == OC_TY_STRUCT && ty->as.struct_info != NULL) {
            cnt = ty->as.struct_info->field_count;
        } else if (ty->kind == OC_TY_ENUM && ty->as.enum_info != NULL) {
            cnt = ty->as.enum_info->variant_count;
        } else if (ty->kind == OC_TY_ERROR_SET && ty->as.error_set_info != NULL) {
            cnt = ty->as.error_set_info->variant_count;
        }
        if (out_type != NULL) *out_type = tt->ty_usize;
        if (out_val != NULL) *out_val = ct_make_i64((int64_t)cnt);
        return true;
    }

    if (oc_str_eq_cstr(bname, "is_int") || oc_str_eq_cstr(bname, "is_float") ||
        oc_str_eq_cstr(bname, "is_struct") || oc_str_eq_cstr(bname, "is_enum") ||
        oc_str_eq_cstr(bname, "is_ptr") || oc_str_eq_cstr(bname, "is_slice") ||
        oc_str_eq_cstr(bname, "needs_deinit")) {
        if (expr->as.builtin.arg_count != 0u) {
            oc_sema_error(ctx, expr->span, "'@" OC_STR_FMT "' takes 1 type argument", OC_STR_ARG(bname));
            if (out_type != NULL) *out_type = tt->ty_error;
            return false;
        }
        bool ans = false;
        if (oc_str_eq_cstr(bname, "is_int")) ans = oc_type_is_int(ty);
        else if (oc_str_eq_cstr(bname, "is_float")) ans = oc_type_is_float(ty);
        else if (oc_str_eq_cstr(bname, "is_struct")) ans = (ty->kind == OC_TY_STRUCT);
        else if (oc_str_eq_cstr(bname, "is_enum")) ans = (ty->kind == OC_TY_ENUM);
        else if (oc_str_eq_cstr(bname, "is_ptr")) ans = oc_type_is_pointer_like(ty);
        else if (oc_str_eq_cstr(bname, "is_slice")) ans = (ty->kind == OC_TY_SLICE);
        else if (oc_str_eq_cstr(bname, "needs_deinit")) ans = oc_type_is_owning(ty);
        if (out_type != NULL) *out_type = tt->ty_bool;
        if (out_val != NULL) *out_val = ct_make_bool(ans);
        return true;
    }

    /* 2-arg type + string name introspection builtins */
    if (oc_str_eq_cstr(bname, "has_field") || oc_str_eq_cstr(bname, "field_offset") ||
        oc_str_eq_cstr(bname, "field_size") || oc_str_eq_cstr(bname, "has_method")) {
        if (expr->as.builtin.arg_count != 1u) {
            oc_sema_error(ctx, expr->span, "'@" OC_STR_FMT "' requires (Type, \"name\")", OC_STR_ARG(bname));
            if (out_type != NULL) *out_type = tt->ty_error;
            return false;
        }
        OcConstVal nv;
        memset(&nv, 0, sizeof(nv));
        if (!oc_comptime_eval_expr(ctx, expr->as.builtin.args[0], &nv) || nv.kind != OC_CONST_STR) {
            oc_sema_error(ctx, expr->as.builtin.args[0]->span,
                          "second argument to '@" OC_STR_FMT "' must be a comptime string", OC_STR_ARG(bname));
            if (out_type != NULL) *out_type = tt->ty_error;
            return false;
        }
        OcStr member = nv.str_val;

        if (oc_str_eq_cstr(bname, "has_field")) {
            bool found = false;
            if (ty->kind == OC_TY_STRUCT && ty->as.struct_info != NULL) {
                found = (oc_struct_find_field(ty->as.struct_info, member) != NULL);
            } else if (ty->kind == OC_TY_ENUM && ty->as.enum_info != NULL) {
                found = (oc_enum_find_variant(ty->as.enum_info, member) != NULL);
            }
            if (out_type != NULL) *out_type = tt->ty_bool;
            if (out_val != NULL) *out_val = ct_make_bool(found);
            return true;
        }

        if (oc_str_eq_cstr(bname, "has_method")) {
            bool found = false;
            if (ty->kind == OC_TY_STRUCT && ty->as.struct_info != NULL) {
                found = (oc_struct_find_method(ty->as.struct_info, member) != NULL);
            }
            if (out_type != NULL) *out_type = tt->ty_bool;
            if (out_val != NULL) *out_val = ct_make_bool(found);
            return true;
        }

        /* field_offset / field_size require a struct type with a known layout */
        if (ty->kind != OC_TY_STRUCT || ty->as.struct_info == NULL) {
            oc_sema_error(ctx, expr->span, "'@" OC_STR_FMT "' requires a struct type", OC_STR_ARG(bname));
            if (out_type != NULL) *out_type = tt->ty_error;
            return false;
        }
        uint64_t tsz = 0, tal = 1;
        if (!oc_type_layout(ty, &tsz, &tal)) {
            oc_sema_error(ctx, expr->span, "cannot compute layout for struct in '@" OC_STR_FMT "'", OC_STR_ARG(bname));
            if (out_type != NULL) *out_type = tt->ty_error;
            return false;
        }
        const OcStructFieldInfo *fi = oc_struct_find_field(ty->as.struct_info, member);
        if (fi == NULL) {
            oc_sema_error(ctx, expr->span, "struct '" OC_STR_FMT "' has no field '" OC_STR_FMT "'",
                          OC_STR_ARG(ty->as.struct_info->name), OC_STR_ARG(member));
            if (out_type != NULL) *out_type = tt->ty_error;
            return false;
        }
        uint64_t ans = 0;
        if (oc_str_eq_cstr(bname, "field_offset")) {
            ans = fi->offset;
        } else {
            uint64_t fsz = 0, fal = 1;
            oc_type_layout(fi->type, &fsz, &fal);
            ans = fsz;
        }
        if (out_type != NULL) *out_type = tt->ty_usize;
        if (out_val != NULL) *out_val = ct_make_i64((int64_t)ans);
        return true;
    }

    oc_sema_error(ctx, expr->span, "unknown comptime builtin '@" OC_STR_FMT "'", OC_STR_ARG(bname));
    if (out_type != NULL) *out_type = tt->ty_error;
    return false;
}
