#include "sema/sema_internal.h"
#include "sema/comptime.h"

#include <string.h>

/* --- Loop Stack Helpers (Pass A: Type Checking & Narrowing) --- */

static void push_loop_track(OcSemaCtx *ctx, OcStr label, bool is_loop, OcYield *yield) {
    if (ctx->fn.type_loop_count >= ctx->fn.type_loop_cap) {
        size_t new_cap = ctx->fn.type_loop_cap == 0 ? 8u : ctx->fn.type_loop_cap * 2u;
        OcTypeLoopTrack *next = (OcTypeLoopTrack *)realloc(ctx->fn.type_loops, new_cap * sizeof(OcTypeLoopTrack));
        OC_ASSERT(next != NULL);
        ctx->fn.type_loops = next;
        ctx->fn.type_loop_cap = new_cap;
    }
    OcTypeLoopTrack *tr = &ctx->fn.type_loops[ctx->fn.type_loop_count++];
    tr->has_break = false;
    oc_narrow_state_init(&tr->break_narrow);
    tr->label = label;
    tr->is_loop = is_loop;
    tr->yield = yield;
    ctx->fn.loop_depth++;
}

/* The loop a `break` / `continue` leaves: the innermost one, or the one with `label` */
static OcTypeLoopTrack *find_loop_track(OcSemaCtx *ctx, OcIdent label) {
    if (ctx->fn.type_loop_count == 0u) return NULL;
    if (label.name.len == 0u) return &ctx->fn.type_loops[ctx->fn.type_loop_count - 1u];
    for (size_t i = ctx->fn.type_loop_count; i > 0; i--) {
        if (oc_str_eq(ctx->fn.type_loops[i - 1u].label, label.name)) return &ctx->fn.type_loops[i - 1u];
    }
    oc_sema_error(ctx, label.span, "no enclosing loop is labeled '" OC_STR_FMT "'", OC_STR_ARG(label.name));
    return NULL;
}

static OcTypeLoopTrack pop_loop_track(OcSemaCtx *ctx) {
    OC_ASSERT(ctx->fn.type_loop_count > 0);
    ctx->fn.loop_depth--;
    return ctx->fn.type_loops[--ctx->fn.type_loop_count];
}

/* --- Values of `if` / `match` / blocks / `loop` --- */

static void check_stmt_impl(OcSemaCtx *ctx, const OcStmt *stmt, OcYield *y);

void oc_yield_init(OcYield *y, OcSemaCtx *ctx, OcType *expected, const char *what) {
    memset(y, 0, sizeof(*y));
    y->expected = expected;
    y->what = what;
    y->scope_depth = ctx->scope != NULL ? ctx->scope->depth : 0u;
}

void oc_yield_free(OcYield *y) {
    free((void *)y->exprs);
    free(y->infos);
    y->exprs = NULL;
    y->infos = NULL;
    y->count = 0;
    y->cap = 0;
}

static void yield_push(OcYield *y, const OcExpr *e, OcExprInfo info) {
    if (y->count >= y->cap) {
        size_t nc = y->cap == 0 ? 4u : y->cap * 2u;
        const OcExpr **ne = (const OcExpr **)realloc((void *)y->exprs, nc * sizeof(*ne));
        OcExprInfo *ni = (OcExprInfo *)realloc(y->infos, nc * sizeof(*ni));
        OC_ASSERT(ne != NULL && ni != NULL);
        y->exprs = ne;
        y->infos = ni;
        y->cap = nc;
    }
    y->exprs[y->count] = e;
    y->infos[y->count] = info;
    y->count++;
}

/* The type hint for the next value: the context's type, else the first concrete value's type */
static OcType *yield_hint(const OcYield *y) {
    if (y->expected != NULL) return y->expected;
    for (size_t i = 0; i < y->count; i++) {
        OcType *t = y->infos[i].type;
        if (oc_type_is_error(t)) continue;
        if (t->kind == OC_TY_NORETURN || t->kind == OC_TY_NULL ||
            t->kind == OC_TY_UNTYPED_INT || t->kind == OC_TY_UNTYPED_FLOAT) continue;
        return t;
    }
    return NULL;
}

static void yield_expr(OcSemaCtx *ctx, OcYield *y, const OcExpr *e) {
    if (e == NULL) return;
    OcExprInfo info = oc_sema_check_expr_rvalue(ctx, e, yield_hint(y));
    if (!oc_type_is_error(info.type) && info.type->kind == OC_TY_VOID) {
        oc_sema_error(ctx, e->span, "this expression has no value, but the %s needs one here", y->what);
        info.type = ctx->env->res->types.ty_error;
    }
    yield_push(y, e, info);
}

/* The common type of two values from different branches, or NULL if there is none */
static OcType *join_yield_types(OcSemaCtx *ctx, OcType *a, OcType *b) {
    OcTypeTable *tt = &ctx->env->res->types;
    if (oc_type_eq(a, b)) return a;
    if (a->kind == OC_TY_UNTYPED_INT && oc_type_is_int(b)) return b;
    if (b->kind == OC_TY_UNTYPED_INT && oc_type_is_int(a)) return a;
    if (a->kind == OC_TY_UNTYPED_FLOAT && oc_type_is_float(b)) return b;
    if (b->kind == OC_TY_UNTYPED_FLOAT && oc_type_is_float(a)) return a;
    if (a->kind == OC_TY_NULL || b->kind == OC_TY_NULL) {
        OcType *other = a->kind == OC_TY_NULL ? b : a;
        if (other->kind == OC_TY_OPTIONAL) return other;
        if (other->kind == OC_TY_VOID) return NULL;
        return oc_type_optional(tt, oc_sema_default_type(ctx, other));
    }
    if (oc_sema_is_assignable(a, b)) return a;
    if (oc_sema_is_assignable(b, a)) return b;
    return NULL;
}

OcExprInfo oc_yield_finalize(OcSemaCtx *ctx, OcYield *y) {
    OcTypeTable *tt = &ctx->env->res->types;
    OcExprInfo res;
    memset(&res, 0, sizeof(res));
    res.type = tt->ty_error;

    size_t live = 0;
    for (size_t i = 0; i < y->count; i++) {
        if (oc_type_is_error(y->infos[i].type)) return res;
        if (y->infos[i].type->kind != OC_TY_NORETURN) live++;
    }
    if (live == 0u) {
        /* Every branch diverges (or one without a value was already reported) */
        if (ctx->fn.narrow.terminated) res.type = tt->ty_noreturn;
        return res;
    }

    OcType *target = NULL;
    if (y->expected != NULL && !oc_type_is_error(y->expected)) {
        bool all = true;
        for (size_t i = 0; i < y->count; i++) {
            OcType *t = y->infos[i].type;
            if (t->kind != OC_TY_NORETURN && !oc_sema_is_assignable(y->expected, t)) all = false;
        }
        if (all || y->force_expected) target = y->expected;
    }
    if (target == NULL) {
        size_t first = 0;
        while (y->infos[first].type->kind == OC_TY_NORETURN) first++;
        target = y->infos[first].type;
        for (size_t i = first + 1u; i < y->count; i++) {
            OcType *t = y->infos[i].type;
            if (t->kind == OC_TY_NORETURN) continue;
            OcType *j = join_yield_types(ctx, target, t);
            if (j == NULL) {
                oc_sema_error(ctx, y->exprs[i]->span,
                              "the branches of this %s have different types: '%s' and '%s'",
                              y->what, oc_type_to_cstr(&ctx->env->res->arena, target),
                              oc_type_to_cstr(&ctx->env->res->arena, t));
                oc_sema_note(ctx, y->exprs[first]->span, "the first value has type '%s'",
                             oc_type_to_cstr(&ctx->env->res->arena, target));
                return res;
            }
            target = j;
        }
        target = oc_sema_default_type(ctx, target);
    }

    bool ok = true;
    for (size_t i = 0; i < y->count; i++) {
        if (y->infos[i].type->kind == OC_TY_NORETURN) continue;
        if (!oc_sema_check_coerce(ctx, y->exprs[i], &y->infos[i], target, y->what)) {
            ok = false;
            continue;
        }
    }
    if (ok) res.type = target;
    return res;
}

/* A statement in value position: an expression, or a construct whose branches give the value */
static void check_value_stmt(OcSemaCtx *ctx, const OcStmt *stmt, OcYield *y) {
    if (stmt == NULL) return;
    switch (stmt->kind) {
        case OC_STMT_EXPR:
            if (ctx->fn.narrow.terminated && !ctx->fn.narrow.warned_unreachable) {
                oc_sema_warning(ctx, stmt->span, "unreachable statement");
                ctx->fn.narrow.warned_unreachable = true;
            }
            yield_expr(ctx, y, stmt->as.expr_stmt.expr);
            return;
        case OC_STMT_BLOCK:
        case OC_STMT_IF:
        case OC_STMT_MATCH:
        case OC_STMT_LOOP:
        case OC_STMT_UNSAFE:
            check_stmt_impl(ctx, stmt, y);
            return;
        default:
            oc_sema_check_stmt(ctx, stmt);
            if (!ctx->fn.narrow.terminated) {
                oc_sema_error(ctx, stmt->span,
                              "the %s needs a value here: end the block with an expression", y->what);
            }
            return;
    }
}

void oc_sema_check_block_stmts(OcSemaCtx *ctx, const OcStmt *blk, OcYield *y) {
    if (blk == NULL || blk->kind != OC_STMT_BLOCK) return;
    size_t n = blk->as.block.stmt_count;
    for (size_t i = 0; i < n; i++) {
        const OcStmt *s = blk->as.block.stmts[i];
        if (y != NULL && i + 1u == n) {
            check_value_stmt(ctx, s, y);
        } else {
            oc_sema_check_stmt(ctx, s);
        }
    }
    if (y != NULL && n == 0u && !ctx->fn.narrow.terminated) {
        oc_sema_error(ctx, blk->span, "this block is empty, but the %s needs a value here", y->what);
    }
}

/* A block with its own scope; with `y`, its last statement gives the value */
static void check_scoped_block(OcSemaCtx *ctx, const OcStmt *block, OcScopeKind scope_kind, OcYield *y) {
    if (block == NULL || block->kind != OC_STMT_BLOCK) return;
    OcScope *prev_scope = ctx->scope;
    ctx->scope = oc_scope_new(&ctx->env->res->arena, prev_scope, scope_kind);
    oc_sema_stmt_res_mut(ctx->env->res, block)->scope_depth = ctx->scope->depth;
    oc_sema_check_block_stmts(ctx, block, y);
    ctx->scope = prev_scope;
}

OcExprInfo oc_sema_check_value_stmt(OcSemaCtx *ctx, const OcStmt *stmt, OcType *expected) {
    const char *what = "block";
    switch (stmt->kind) {
        case OC_STMT_IF:     what = "'if' expression"; break;
        case OC_STMT_MATCH:  what = "'match' expression"; break;
        case OC_STMT_LOOP:   what = "'loop' expression"; break;
        case OC_STMT_UNSAFE: what = "'unsafe' block"; break;
        default: break;
    }
    OcYield y;
    oc_yield_init(&y, ctx, expected, what);
    check_stmt_impl(ctx, stmt, &y);
    OcExprInfo info = oc_yield_finalize(ctx, &y);
    oc_yield_free(&y);
    return info;
}

/* --- Statement Checking --- */

static void check_binding_stmt(OcSemaCtx *ctx, const OcStmt *stmt) {
    OcTypeTable *tt = &ctx->env->res->types;
    OcIdent name = stmt->as.binding.name;
    bool is_discard = oc_str_eq_cstr(name.name, "_");
    bool is_var = (stmt->kind == OC_STMT_VAR);
    bool is_const = (stmt->kind == OC_STMT_CONST);

    OcType *ann_ty = stmt->as.binding.type_ann != NULL
        ? oc_sema_resolve_type(ctx, stmt->as.binding.type_ann)
        : NULL;

    OcExprInfo init_info;
    memset(&init_info, 0, sizeof(init_info));
    bool has_init = (stmt->as.binding.init != NULL);

    if (has_init) {
        init_info = oc_sema_check_expr_rvalue(ctx, stmt->as.binding.init, ann_ty);
    }

    OcType *final_ty = tt->ty_error;
    if (ann_ty != NULL && has_init) {
        oc_sema_check_coerce(ctx, stmt->as.binding.init, &init_info, ann_ty,
                             is_const ? "constant declaration" : "variable initialization");
        final_ty = ann_ty;
    } else if (ann_ty != NULL) {
        final_ty = ann_ty;
    } else if (has_init) {
        final_ty = oc_sema_default_type(ctx, init_info.type);
        if (init_info.type->kind == OC_TY_UNTYPED_INT && init_info.is_const &&
            init_info.const_val.kind == OC_CONST_INT &&
            !oc_int_type_fits_u64(final_ty, init_info.const_val.u64_val, init_info.const_val.is_negative)) {
            oc_sema_error(ctx, stmt->as.binding.init->span,
                          "integer literal overflows default type 'i32'; add an explicit type annotation (e.g. ': i64' or ': u64')");
        }
        if (final_ty->kind == OC_TY_NULL) {
            oc_sema_error(ctx, stmt->as.binding.init->span,
                          "cannot infer type of 'null'; add an explicit optional type annotation (e.g. ': ?T')");
            final_ty = tt->ty_error;
        } else if (final_ty->kind == OC_TY_VOID) {
            oc_sema_error(ctx, stmt->as.binding.init->span,
                          "cannot bind variable '" OC_STR_FMT "' to 'void' expression",
                          OC_STR_ARG(name.name));
            final_ty = tt->ty_error;
        }
    } else {
        oc_sema_error(ctx, stmt->span,
                      "variable '" OC_STR_FMT "' requires either a type annotation or an initializer",
                      OC_STR_ARG(name.name));
    }

    if (stmt->as.binding.tuple_arity > 0 && final_ty != NULL && !oc_type_is_error(final_ty)) {
        uint32_t want = stmt->as.binding.tuple_arity;
        bool is_tuple = final_ty->kind == OC_TY_STRUCT && final_ty->as.struct_info->is_tuple;
        if (!is_tuple || final_ty->as.struct_info->field_count != want) {
            oc_sema_error(ctx, stmt->span,
                          "cannot destructure a value of type '%s' into %u names%s",
                          oc_type_to_cstr(&ctx->env->res->arena, final_ty), (unsigned)want,
                          is_tuple ? " (the tuple has a different number of elements)" : " (it is not a tuple)");
            final_ty = tt->ty_error; /* the names bound from it stay quiet */
        }
    }

    if (is_discard) {
        return;
    }

    OcStmtRes *sr = oc_sema_stmt_res_mut(ctx->env->res, stmt);
    sr->type = final_ty;

    OcSymbol *existing = oc_scope_lookup_local(ctx->scope, name.name);
    if (existing != NULL) {
        oc_sema_error(ctx, name.span, "duplicate declaration of '" OC_STR_FMT "' in this scope",
                      OC_STR_ARG(name.name));
        oc_sema_note(ctx, existing->span, "previous declaration of '" OC_STR_FMT "' is here",
                     OC_STR_ARG(existing->name));
        return;
    }

    OcSymbol *sym = oc_sema_alloc_symbol(ctx, is_const ? OC_SYM_CONST : OC_SYM_VAR, name.name, name.span);
    sym->type = final_ty;
    sym->is_mut = is_var;
    sym->stmt_decl = stmt;
    sym->is_resolved = true;
    if (is_const && !oc_type_is_error(final_ty) && oc_type_is_owning(final_ty)) {
        oc_sema_error(ctx, name.span,
                      "constant '" OC_STR_FMT "' cannot have owning type '%s'",
                      OC_STR_ARG(name.name), oc_type_to_cstr(&ctx->env->res->arena, final_ty));
    } else if (is_const && has_init && init_info.is_const &&
               oc_sema_const_val_fits(final_ty, init_info.const_val)) {
        sym->const_val = init_info.const_val;
    } else if (is_const && has_init && !init_info.is_const && !oc_type_is_error(final_ty)) {
        oc_sema_check_const_initializer(ctx, stmt->as.binding.init, name.name);
    }

    oc_scope_insert(ctx->scope, sym);
    sr->binding_sym = sym;

    if (!is_const) {
        uint32_t id = oc_sema_register_local(ctx, sym, has_init ? OC_INIT_INIT : OC_INIT_UNINIT);
        if (has_init && final_ty->kind == OC_TY_OPTIONAL && !oc_type_is_error(init_info.type)) {
            const OcExpr *init_unw = oc_sema_unwrap_group(stmt->as.binding.init);
            if (init_info.type->kind != OC_TY_NULL &&
                !(init_unw != NULL && init_unw->kind == OC_EXPR_NULL_LIT) &&
                init_info.type->kind != OC_TY_OPTIONAL) {
                ctx->fn.narrow.narrowed[id] = final_ty->as.optional.inner;
            }
        }
    }
}

static void check_assign_stmt(OcSemaCtx *ctx, const OcStmt *stmt) {
    OcTypeTable *tt = &ctx->env->res->types;
    OcAssignOp op = stmt->as.assign.op;
    const OcExpr *lhs = stmt->as.assign.lhs;
    const OcExpr *rhs = stmt->as.assign.rhs;
    const OcExpr *lhs_unwrapped = oc_sema_unwrap_group(lhs);

    bool is_bare_ident_plain_eq = (op == OC_ASSIGN_EQ && lhs_unwrapped != NULL &&
                                   lhs_unwrapped->kind == OC_EXPR_IDENT);

    /* Discard assignment `_ = expr` */
    if (is_bare_ident_plain_eq && oc_str_eq_cstr(lhs_unwrapped->as.ident.name, "_")) {
        (void)oc_sema_check_expr_rvalue(ctx, rhs, NULL);
        return;
    }

    OcExprInfo li;
    OcType *expected_rhs = NULL;
    if (is_bare_ident_plain_eq) {
        li = oc_sema_check_expr(ctx, lhs, NULL);
        /* Use declared type (not narrowed type) so `p = null` works on `var p: ?*T` */
        if (li.sym != NULL && li.sym->type != NULL) {
            expected_rhs = li.sym->type;
            li.type = li.sym->type;
        } else {
            expected_rhs = li.type;
        }
    } else {
        const OcExpr *prev_target = ctx->fn.union_write_target;
        if (op == OC_ASSIGN_EQ) ctx->fn.union_write_target = lhs_unwrapped;
        li = oc_sema_check_expr_place(ctx, lhs);
        ctx->fn.union_write_target = prev_target;
        expected_rhs = li.type;
    }

    OcExprInfo ri = oc_sema_check_expr_rvalue(ctx, rhs, expected_rhs);

    if (oc_type_is_error(li.type)) {
        return;
    }

    /* Check lvalue & mutability with smart fix-its */
    if (!li.is_lvalue) {
        if (li.sym != NULL && li.sym->kind == OC_SYM_CONST) {
            oc_sema_error(ctx, lhs->span, "cannot assign to constant '" OC_STR_FMT "'",
                          OC_STR_ARG(li.sym->name));
        } else {
            oc_sema_error(ctx, lhs->span, "cannot assign to non-lvalue expression");
        }
        return;
    }

    if (!li.is_mut_lvalue && li.lvalue_root != NULL && li.lvalue_root->kind == OC_SYM_CONST &&
        !li.lvalue_through_deref) {
        oc_sema_error(ctx, lhs->span, "cannot assign to constant '" OC_STR_FMT "'",
                      OC_STR_ARG(li.lvalue_root->name));
        oc_sema_note(ctx, li.lvalue_root->span,
                     "help: declare a mutable global with 'var " OC_STR_FMT " ...'",
                     OC_STR_ARG(li.lvalue_root->name));
        return;
    }
    if (!li.is_mut_lvalue) {
        if (li.lvalue_through_deref) {
            if (lhs_unwrapped != NULL && lhs_unwrapped->kind == OC_EXPR_INDEX) {
                oc_sema_error(ctx, lhs->span,
                              "cannot assign to element of immutable slice; use '[]mut T' to allow mutation");
            } else if (li.lvalue_root != NULL && li.lvalue_root->is_self) {
                oc_sema_error(ctx, lhs->span,
                              "cannot mutate field through immutable 'self'; use 'mut self' in method signature");
            } else {
                oc_sema_error(ctx, lhs->span,
                              "cannot assign through immutable pointer; use '*mut T' to allow mutation");
            }
        } else if (li.lvalue_root != NULL && li.lvalue_root->is_self) {
            oc_sema_error(ctx, lhs->span,
                          "cannot mutate through immutable 'self'; use 'mut self' in method signature");
        } else if (li.lvalue_root != NULL && li.lvalue_root->is_param) {
            oc_sema_error(ctx, lhs->span,
                          "cannot assign to immutable parameter '" OC_STR_FMT "'",
                          OC_STR_ARG(li.lvalue_root->name));
        } else if (li.lvalue_root != NULL) {
            oc_sema_error(ctx, lhs->span,
                          "cannot assign to immutable variable '" OC_STR_FMT "'",
                          OC_STR_ARG(li.lvalue_root->name));
            oc_sema_note(ctx, li.lvalue_root->span,
                         "help: declare '" OC_STR_FMT "' as mutable with 'var " OC_STR_FMT " ...'",
                         OC_STR_ARG(li.lvalue_root->name),
                         OC_STR_ARG(li.lvalue_root->name));
        } else {
            oc_sema_error(ctx, lhs->span, "cannot assign to immutable location");
        }
        return;
    }

    /* Compound assignment operator validation */
    if (op != OC_ASSIGN_EQ) {
        bool int_only = (op == OC_ASSIGN_MOD || op == OC_ASSIGN_BIT_AND ||
                         op == OC_ASSIGN_BIT_OR || op == OC_ASSIGN_BIT_XOR ||
                         op == OC_ASSIGN_SHL || op == OC_ASSIGN_SHR);
        if (int_only && !oc_type_is_int(li.type)) {
            oc_sema_error(ctx, stmt->span,
                          "compound assignment '%s' requires integer type, found '%s'",
                          oc_assign_op_str(op), oc_type_to_cstr(&ctx->env->res->arena, li.type));
            return;
        }
        if (!int_only && !oc_type_is_numeric(li.type)) {
            oc_sema_error(ctx, stmt->span,
                          "compound assignment '%s' requires numeric type, found '%s'",
                          oc_assign_op_str(op), oc_type_to_cstr(&ctx->env->res->arena, li.type));
            return;
        }
        if (op == OC_ASSIGN_SHL || op == OC_ASSIGN_SHR) {
            if (!oc_type_is_error(ri.type) && !oc_type_is_int(ri.type)) {
                oc_sema_error(ctx, rhs->span, "shift amount must be an integer, found '%s'",
                              oc_type_to_cstr(&ctx->env->res->arena, ri.type));
            }
            return;
        }
    }

    oc_sema_check_coerce(ctx, rhs, &ri, expected_rhs, "assignment");

    /* Update flow-sensitive narrowing for bare local optional reassignment */
    if (is_bare_ident_plain_eq && li.sym != NULL && li.sym->local_id != UINT32_MAX &&
        li.sym->local_id < ctx->fn.narrow.count && expected_rhs->kind == OC_TY_OPTIONAL) {
        const OcExpr *rhs_unw = oc_sema_unwrap_group(rhs);
        bool is_null_rhs = (ri.type->kind == OC_TY_NULL ||
                            (rhs_unw != NULL && rhs_unw->kind == OC_EXPR_NULL_LIT));
        if (!oc_type_is_error(ri.type) && !is_null_rhs && ri.type->kind != OC_TY_OPTIONAL) {
            ctx->fn.narrow.narrowed[li.sym->local_id] = expected_rhs->as.optional.inner;
        } else {
            ctx->fn.narrow.narrowed[li.sym->local_id] = NULL;
        }
    }
    OC_UNUSED(tt);
}

static void check_return_stmt(OcSemaCtx *ctx, const OcStmt *stmt) {
    OcTypeTable *tt = &ctx->env->res->types;
    if (ctx->fn.defer_depth > 0u) {
        oc_sema_error(ctx, stmt->span, "'return' is not allowed inside 'defer' or 'errdefer'");
        return;
    }
    if (!ctx->fn.in_fn || ctx->fn.ret_type == NULL) {
        oc_sema_error(ctx, stmt->span, "'return' outside of function");
        return;
    }

    OcType *ret_ty = ctx->fn.ret_type;
    bool accepts_bare_return = (ret_ty->kind == OC_TY_VOID) ||
                               (ret_ty->kind == OC_TY_ERROR_UNION &&
                                ret_ty->as.error_union.ok_type->kind == OC_TY_VOID);

    if (stmt->as.ret.value == NULL) {
        if (!accepts_bare_return && !oc_type_is_error(ret_ty)) {
            oc_sema_error(ctx, stmt->span,
                          "expected return value of type '%s'",
                          oc_type_to_cstr(&ctx->env->res->arena, ret_ty));
        }
    } else {
        OcExprInfo vi = oc_sema_check_expr_rvalue(ctx, stmt->as.ret.value, ret_ty);
        if (ret_ty->kind == OC_TY_VOID && !oc_type_is_error(vi.type) &&
            vi.type->kind != OC_TY_VOID && vi.type->kind != OC_TY_NORETURN) {
            oc_sema_error(ctx, stmt->as.ret.value->span,
                          "function '" OC_STR_FMT "' returns 'void' and cannot return a value of type '%s'",
                          OC_STR_ARG(ctx->fn.name),
                          oc_type_to_cstr(&ctx->env->res->arena, vi.type));
        } else {
            oc_sema_check_coerce(ctx, stmt->as.ret.value, &vi, ret_ty, "return statement");
        }
    }

    ctx->fn.narrow.terminated = true;
    OC_UNUSED(tt);
}

static void check_if_stmt(OcSemaCtx *ctx, const OcStmt *stmt, OcYield *y) {
    OcTypeTable *tt = &ctx->env->res->types;
    if (y != NULL && stmt->as.if_stmt.else_branch == NULL) {
        oc_sema_error(ctx, stmt->span, "an 'if' used as a value needs an 'else' branch");
    }

    if (stmt->as.if_stmt.is_if_let) {
        OcExprInfo ci = oc_sema_check_expr_rvalue(ctx, stmt->as.if_stmt.cond, NULL);
        OcType *unwrapped = tt->ty_error;
        if (!oc_type_is_error(ci.type)) {
            if (ci.type->kind != OC_TY_OPTIONAL) {
                oc_sema_error(ctx, stmt->as.if_stmt.cond->span,
                              "'if let' expects an optional expression, found '%s'",
                              oc_type_to_cstr(&ctx->env->res->arena, ci.type));
            } else {
                unwrapped = ci.type->as.optional.inner;
            }
        }

        OcNarrowState base_narrow, then_narrow, else_narrow;
        oc_narrow_state_init(&base_narrow);
        oc_narrow_state_init(&then_narrow);
        oc_narrow_state_init(&else_narrow);
        oc_narrow_state_copy(&base_narrow, &ctx->fn.narrow);

        OcScope *prev_scope = ctx->scope;
        ctx->scope = oc_scope_new(&ctx->env->res->arena, prev_scope, OC_SCOPE_BLOCK);
        OcStmtRes *sr = oc_sema_stmt_res_mut(ctx->env->res, stmt);
        sr->scope_depth = ctx->scope->depth;

        OcIdent bname = stmt->as.if_stmt.binding_name;
        if (!oc_str_eq_cstr(bname.name, "_")) {
            OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, bname.name, bname.span);
            sym->type = unwrapped;
            sym->is_mut = false;
            oc_scope_insert(ctx->scope, sym);
            (void)oc_sema_register_local(ctx, sym, OC_INIT_INIT);
            sr->binding_sym = sym;
        }
        oc_sema_check_block_stmts(ctx, stmt->as.if_stmt.then_block, y);
        ctx->scope = prev_scope;
        oc_narrow_state_copy(&then_narrow, &ctx->fn.narrow);

        oc_narrow_state_copy(&ctx->fn.narrow, &base_narrow);
        if (stmt->as.if_stmt.else_branch != NULL) {
            if (y != NULL) check_value_stmt(ctx, stmt->as.if_stmt.else_branch, y);
            else oc_sema_check_stmt(ctx, stmt->as.if_stmt.else_branch);
        }
        oc_narrow_state_copy(&else_narrow, &ctx->fn.narrow);

        oc_narrow_state_merge(&ctx->fn.narrow, &then_narrow, &else_narrow);
        oc_narrow_state_free(&base_narrow);
        oc_narrow_state_free(&then_narrow);
        oc_narrow_state_free(&else_narrow);
        return;
    }

    /* Regular `if cond { ... } else { ... }` with flow-sensitive smart narrowing */
    OcNarrowList t_facts = { 0 }, f_facts = { 0 };
    OcExprInfo ci = oc_sema_check_cond_with_narrowing(ctx, stmt->as.if_stmt.cond, &t_facts, &f_facts);
    if (!oc_type_is_error(ci.type) && ci.type->kind != OC_TY_BOOL) {
        oc_sema_report_type_mismatch(ctx, stmt->as.if_stmt.cond->span, "'if' condition",
                                     tt->ty_bool, ci.type);
    }

    oc_sema_stmt_res_mut(ctx->env->res, stmt)->scope_depth = (ctx->scope != NULL ? ctx->scope->depth : 0u) + 1u;

    OcNarrowState base_narrow, then_narrow, else_narrow;
    oc_narrow_state_init(&base_narrow);
    oc_narrow_state_init(&then_narrow);
    oc_narrow_state_init(&else_narrow);
    oc_narrow_state_copy(&base_narrow, &ctx->fn.narrow);

    oc_sema_apply_narrowing(ctx, &t_facts);
    check_scoped_block(ctx, stmt->as.if_stmt.then_block, OC_SCOPE_BLOCK, y);
    oc_narrow_state_copy(&then_narrow, &ctx->fn.narrow);

    oc_narrow_state_copy(&ctx->fn.narrow, &base_narrow);
    oc_sema_apply_narrowing(ctx, &f_facts);
    if (stmt->as.if_stmt.else_branch != NULL) {
        if (y != NULL) check_value_stmt(ctx, stmt->as.if_stmt.else_branch, y);
        else oc_sema_check_stmt(ctx, stmt->as.if_stmt.else_branch);
    }
    oc_narrow_state_copy(&else_narrow, &ctx->fn.narrow);

    oc_narrow_state_merge(&ctx->fn.narrow, &then_narrow, &else_narrow);

    oc_narrow_list_free(&t_facts);
    oc_narrow_list_free(&f_facts);
    oc_narrow_state_free(&base_narrow);
    oc_narrow_state_free(&then_narrow);
    oc_narrow_state_free(&else_narrow);
}

static void check_while_stmt(OcSemaCtx *ctx, const OcStmt *stmt) {
    OcTypeTable *tt = &ctx->env->res->types;
    OcNarrowList t_facts = { 0 }, f_facts = { 0 };
    OcNarrowState base_narrow, body_narrow;
    oc_narrow_state_init(&base_narrow);
    oc_narrow_state_init(&body_narrow);

    OcExprInfo ci;
    if (stmt->as.while_stmt.is_while_let) {
        ci = oc_sema_check_expr_rvalue(ctx, stmt->as.while_stmt.cond, NULL);
        if (!oc_type_is_error(ci.type) && ci.type->kind != OC_TY_OPTIONAL) {
            oc_sema_error(ctx, stmt->as.while_stmt.cond->span,
                          "'while let' expects an optional expression, found '%s'",
                          oc_type_to_cstr(&ctx->env->res->arena, ci.type));
            ci.type = tt->ty_error;
        }
    } else {
        ci = oc_sema_check_cond_with_narrowing(ctx, stmt->as.while_stmt.cond, &t_facts, &f_facts);
        if (!oc_type_is_error(ci.type) && ci.type->kind != OC_TY_BOOL) {
            oc_sema_report_type_mismatch(ctx, stmt->as.while_stmt.cond->span, "'while' condition",
                                         tt->ty_bool, ci.type);
        }
    }

    oc_narrow_state_copy(&base_narrow, &ctx->fn.narrow);

    oc_sema_apply_narrowing(ctx, &t_facts);
    OcStmtRes *sr = oc_sema_stmt_res_mut(ctx->env->res, stmt);
    sr->scope_depth = (ctx->scope != NULL ? ctx->scope->depth : 0u) + 1u;
    push_loop_track(ctx, stmt->label.name, false, NULL);
    if (stmt->as.while_stmt.is_while_let) {
        OcScope *prev_scope = ctx->scope;
        ctx->scope = oc_scope_new(&ctx->env->res->arena, prev_scope, OC_SCOPE_LOOP);
        sr->scope_depth = ctx->scope->depth;
        OcIdent bname = stmt->as.while_stmt.binding_name;
        OcType *inner_ty = oc_type_is_error(ci.type) ? tt->ty_error : ci.type->as.optional.inner;
        if (!oc_str_eq_cstr(bname.name, "_")) {
            OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, bname.name, bname.span);
            sym->type = inner_ty;
            sym->is_mut = false;
            oc_scope_insert(ctx->scope, sym);
            (void)oc_sema_register_local(ctx, sym, OC_INIT_INIT);
            sr->binding_sym = sym;
        }
        oc_sema_check_block_stmts(ctx, stmt->as.while_stmt.body, NULL);
        ctx->scope = prev_scope;
    } else if (stmt->as.while_stmt.body != NULL) {
        oc_sema_check_block(ctx, stmt->as.while_stmt.body, OC_SCOPE_LOOP);
    }
    OcTypeLoopTrack track = pop_loop_track(ctx);
    oc_narrow_state_copy(&body_narrow, &ctx->fn.narrow);

    oc_narrow_state_copy(&ctx->fn.narrow, &base_narrow);
    oc_sema_apply_narrowing(ctx, &f_facts);
    if (track.has_break) {
        OcNarrowState merged;
        oc_narrow_state_init(&merged);
        oc_narrow_state_merge(&merged, &ctx->fn.narrow, &track.break_narrow);
        oc_narrow_state_copy(&ctx->fn.narrow, &merged);
        oc_narrow_state_free(&merged);
    }
    size_t n = oc_min_size(ctx->fn.narrow.count, body_narrow.count);
    for (size_t i = 0; i < n; i++) {
        if (body_narrow.narrowed[i] == NULL && base_narrow.narrowed[i] != NULL) {
            ctx->fn.narrow.narrowed[i] = NULL;
        }
    }

    oc_narrow_state_free(&track.break_narrow);
    oc_narrow_state_free(&base_narrow);
    oc_narrow_state_free(&body_narrow);
    oc_narrow_list_free(&t_facts);
    oc_narrow_list_free(&f_facts);
}

/* `for x in it` where `it` (or `*mut` to it) implements `Iterator[T]`: the loop calls
 * `it.next()` until it returns null. Returns false if the type is not an iterator. */
static bool check_for_iterator(OcSemaCtx *ctx, const OcStmt *stmt, const OcExprInfo *iter_info,
                               OcType **out_elem) {
    const OcExpr *iterable = stmt->as.for_stmt.iterable;
    OcType *it_ty = iter_info->type;
    bool through_ptr = false;
    if (it_ty->kind == OC_TY_PTR) {
        through_ptr = true;
        it_ty = it_ty->as.ptr.elem;
    }
    if (ctx->env->res->iface_iterator_item == NULL) return false;
    OcImplInfo *impl = oc_sema_find_impl_of(ctx, it_ty, ctx->env->res->iface_iterator_item);
    if (impl == NULL || impl->bad || !impl->members_ready || impl->method_count != 1u) return false;
    const OcMethodInfo *m = &impl->methods[0];
    if (m->fn_type == NULL || m->fn_type->kind != OC_TY_FN) return false;
    OcType *ret = m->fn_type->as.fn_type.ret_type;
    if (ret->kind != OC_TY_OPTIONAL) return false;
    *out_elem = ret->as.optional.inner;

    if (through_ptr) {
        if (!iter_info->type->as.ptr.is_mut) {
            oc_sema_error(ctx, iterable->span,
                          "cannot iterate through immutable pointer '%s'; 'next' needs '*mut %s'",
                          oc_type_to_cstr(&ctx->env->res->arena, iter_info->type),
                          oc_type_to_cstr(&ctx->env->res->arena, it_ty));
        }
    } else if (iter_info->is_lvalue && !iter_info->is_mut_lvalue) {
        oc_sema_error(ctx, iterable->span, "cannot iterate over immutable iterator of type '%s'",
                      oc_type_to_cstr(&ctx->env->res->arena, it_ty));
        if (iter_info->lvalue_root != NULL && !iter_info->lvalue_root->is_param) {
            oc_sema_note(ctx, iter_info->lvalue_root->span,
                         "help: declare '" OC_STR_FMT "' as mutable with 'var " OC_STR_FMT " ...'",
                         OC_STR_ARG(iter_info->lvalue_root->name), OC_STR_ARG(iter_info->lvalue_root->name));
        }
    }

    oc_sema_use_impl_method(ctx, impl, m, iterable->span);
    OcForIter *fi = OC_ARENA_NEW(&ctx->env->res->arena, OcForIter);
    OC_ASSERT(fi != NULL);
    memset(fi, 0, sizeof(*fi));
    oc_sema_fill_method_call(ctx, &fi->next, impl, m);
    fi->iter_type = iter_info->type;
    fi->item_type = ret;
    oc_sema_stmt_res_mut(ctx->env->res, stmt)->for_iter = fi;
    return true;
}

static void check_for_stmt(OcSemaCtx *ctx, const OcStmt *stmt) {
    OcTypeTable *tt = &ctx->env->res->types;
    OcExprInfo iter_info = oc_sema_check_expr_place(ctx, stmt->as.for_stmt.iterable);
    OcType *elem_ty = tt->ty_error;

    if (!oc_type_is_error(iter_info.type)) {
        if (iter_info.type->kind == OC_TY_RANGE) {
            elem_ty = iter_info.type->as.range.elem;
        } else if (iter_info.type->kind == OC_TY_SLICE) {
            elem_ty = iter_info.type->as.ptr.elem;
        } else if (iter_info.type->kind == OC_TY_ARRAY) {
            elem_ty = iter_info.type->as.array.elem;
        } else if (iter_info.type->kind == OC_TY_STR) {
            elem_ty = tt->ty_u8;
        } else if (!check_for_iterator(ctx, stmt, &iter_info, &elem_ty)) {
            oc_sema_error(ctx, stmt->as.for_stmt.iterable->span,
                          "cannot iterate over type '%s'; expected range, slice, array, 'str', "
                          "or a type that implements 'Iterator'",
                          oc_type_to_cstr(&ctx->env->res->arena, iter_info.type));
        }
    }
    if (!oc_type_is_error(elem_ty) && oc_type_is_owning(elem_ty)) {
        oc_sema_error(ctx, stmt->as.for_stmt.iterable->span,
                      "cannot iterate by value over owning element type '%s'",
                      oc_type_to_cstr(&ctx->env->res->arena, elem_ty));
        oc_sema_note(ctx, stmt->span,
                     "iterate by index (e.g. 'for i in 0..xs.len') and borrow each element");
        elem_ty = tt->ty_error;
    }

    OcNarrowState base_narrow;
    oc_narrow_state_init(&base_narrow);
    oc_narrow_state_copy(&base_narrow, &ctx->fn.narrow);

    OcScope *prev_scope = ctx->scope;
    ctx->scope = oc_scope_new(&ctx->env->res->arena, prev_scope, OC_SCOPE_LOOP);
    OcStmtRes *sr = oc_sema_stmt_res_mut(ctx->env->res, stmt);
    sr->scope_depth = ctx->scope->depth;

    if (stmt->as.for_stmt.has_index) {
        OcIdent ix = stmt->as.for_stmt.index_var;
        if (!oc_str_eq_cstr(ix.name, "_")) {
            OcSymbol *isym = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, ix.name, ix.span);
            isym->type = tt->ty_usize;
            isym->is_mut = false;
            oc_scope_insert(ctx->scope, isym);
            (void)oc_sema_register_local(ctx, isym, OC_INIT_INIT);
            sr->index_sym = isym;
        }
    }

    OcIdent iv = stmt->as.for_stmt.iter_var;
    if (!oc_str_eq_cstr(iv.name, "_")) {
        OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, iv.name, iv.span);
        sym->type = elem_ty;
        sym->is_mut = false;
        if (stmt->as.for_stmt.has_index &&
            oc_str_eq(iv.name, stmt->as.for_stmt.index_var.name)) {
            oc_sema_error(ctx, iv.span, "the index and the element of a 'for' loop need different names");
        }
        oc_scope_insert(ctx->scope, sym);
        (void)oc_sema_register_local(ctx, sym, OC_INIT_INIT);
        sr->binding_sym = sym;
    }

    push_loop_track(ctx, stmt->label.name, false, NULL);
    oc_sema_check_block_stmts(ctx, stmt->as.for_stmt.body, NULL);
    OcTypeLoopTrack track = pop_loop_track(ctx);
    ctx->scope = prev_scope;

    oc_narrow_state_copy(&ctx->fn.narrow, &base_narrow);
    if (track.has_break) {
        OcNarrowState merged;
        oc_narrow_state_init(&merged);
        oc_narrow_state_merge(&merged, &ctx->fn.narrow, &track.break_narrow);
        oc_narrow_state_copy(&ctx->fn.narrow, &merged);
        oc_narrow_state_free(&merged);
    }

    oc_narrow_state_free(&track.break_narrow);
    oc_narrow_state_free(&base_narrow);
}

static void check_loop_stmt(OcSemaCtx *ctx, const OcStmt *stmt, OcYield *y) {
    uint32_t body_depth = (ctx->scope != NULL ? ctx->scope->depth : 0u) + 1u;
    oc_sema_stmt_res_mut(ctx->env->res, stmt)->scope_depth = body_depth;
    push_loop_track(ctx, stmt->label.name, true, y);
    if (stmt->as.loop_stmt.body != NULL) {
        oc_sema_check_block(ctx, stmt->as.loop_stmt.body, OC_SCOPE_LOOP);
    }
    OcTypeLoopTrack track = pop_loop_track(ctx);

    if (!track.has_break) {
        ctx->fn.narrow.terminated = true;
    } else {
        oc_narrow_state_copy(&ctx->fn.narrow, &track.break_narrow);
        ctx->fn.narrow.terminated = false;
    }
    oc_narrow_state_free(&track.break_narrow);
}

static void check_match_stmt(OcSemaCtx *ctx, const OcStmt *stmt, OcYield *y) {
    OcExprInfo subj = oc_sema_check_expr_rvalue(ctx, stmt->as.match_stmt.subject, NULL);
    OcType *sty = subj.type;
    size_t arm_count = stmt->as.match_stmt.arm_count;

    /* Detect if subject is an optional local variable for null-pattern narrowing */
    const OcExpr *subj_unwrapped = oc_sema_unwrap_group(stmt->as.match_stmt.subject);
    const OcSymbol *subj_opt_local = NULL;
    if (subj_unwrapped != NULL && subj_unwrapped->kind == OC_EXPR_IDENT &&
        !oc_type_is_error(sty) && sty->kind == OC_TY_OPTIONAL) {
        OcSymbol *s = oc_scope_lookup(ctx->scope, subj_unwrapped->as.ident.name);
        if (s != NULL && s->kind == OC_SYM_VAR && s->local_id != UINT32_MAX) {
            subj_opt_local = s;
        }
    }

    bool *enum_covered = NULL;
    size_t enum_vcount = 0;
    if (!oc_type_is_error(sty) && sty->kind == OC_TY_ENUM) {
        enum_vcount = sty->as.enum_info->variant_count;
    } else if (!oc_type_is_error(sty) && sty->kind == OC_TY_ERROR_SET) {
        enum_vcount = sty->as.error_set_info->variant_count; /* named error sets are closed */
    }
    if (enum_vcount > 0) {
        enum_covered = (bool *)calloc(enum_vcount, sizeof(bool));
        OC_ASSERT(enum_covered != NULL);
    }

    bool has_wildcard = false;
    bool seen_true = false;
    bool seen_false = false;
    bool seen_null = false;

    OcNarrowState base_narrow, merged_narrow;
    oc_narrow_state_init(&base_narrow);
    oc_narrow_state_init(&merged_narrow);
    oc_narrow_state_copy(&base_narrow, &ctx->fn.narrow);
    bool have_merged = false;

    uint32_t arm_depth = (ctx->scope != NULL ? ctx->scope->depth : 0u) + 1u;
    size_t *arm_offsets = OC_ARENA_NEW_ARRAY(&ctx->env->res->arena, size_t, arm_count + 1u);
    OC_ASSERT(arm_offsets != NULL);
    const OcSymbol **arm_syms = NULL;
    size_t arm_sym_count = 0u;
    size_t arm_sym_cap = 0u;

    for (size_t i = 0; i < arm_count; i++) {
        const OcMatchArm *arm = &stmt->as.match_stmt.arms[i];
        const OcPattern *pat = arm->pattern;
        arm_offsets[i] = arm_sym_count;

        if (has_wildcard) {
            oc_sema_warning(ctx, arm->span, "unreachable match arm");
        }

        oc_narrow_state_copy(&ctx->fn.narrow, &base_narrow);
        OcScope *prev_scope = ctx->scope;
        ctx->scope = oc_scope_new(&ctx->env->res->arena, prev_scope, OC_SCOPE_BLOCK);
        arm_depth = ctx->scope->depth;

        if (pat != NULL) {
            switch (pat->kind) {
                case OC_PAT_WILDCARD:
                    has_wildcard = true;
                    if (!oc_type_is_error(sty) && oc_type_is_owning(sty)) {
                        if (sty->kind == OC_TY_ENUM) {
                            const OcEnumInfo *ei = sty->as.enum_info;
                            for (size_t v = 0; v < ei->variant_count; v++) {
                                if (enum_covered != NULL && enum_covered[v]) continue;
                                bool has_own = false;
                                for (size_t p = 0; p < ei->variants[v].payload_count; p++) {
                                    if (oc_type_is_owning(ei->variants[v].payload_types[p])) {
                                        has_own = true;
                                        break;
                                    }
                                }
                                if (has_own) {
                                    oc_sema_error(ctx, pat->span,
                                                  "wildcard '_' cannot discard owning variant '" OC_STR_FMT "." OC_STR_FMT "'; match and consume its payload explicitly",
                                                  OC_STR_ARG(ei->name), OC_STR_ARG(ei->variants[v].name));
                                }
                            }
                        } else {
                            oc_sema_error(ctx, pat->span,
                                          "wildcard '_' cannot discard owning value of type '%s'; bind and consume it",
                                          oc_type_to_cstr(&ctx->env->res->arena, sty));
                        }
                    }
                    if (seen_null && subj_opt_local != NULL &&
                        subj_opt_local->local_id < ctx->fn.narrow.count) {
                        ctx->fn.narrow.narrowed[subj_opt_local->local_id] = sty->as.optional.inner;
                    }
                    break;

                case OC_PAT_LIT: {
                    OcExprInfo li = oc_sema_check_expr_rvalue(ctx, pat->as.lit_expr, sty);
                    oc_sema_check_coerce(ctx, pat->as.lit_expr, &li, sty, "match pattern");
                    if (pat->as.lit_expr != NULL) {
                        if (pat->as.lit_expr->kind == OC_EXPR_NULL_LIT) {
                            seen_null = true;
                        } else if (pat->as.lit_expr->kind == OC_EXPR_BOOL_LIT) {
                            if (pat->as.lit_expr->as.bool_val) seen_true = true;
                            else seen_false = true;
                        }
                    }
                    break;
                }

                case OC_PAT_PATH: {
                    size_t sc = pat->as.path.segment_count;
                    size_t bc = pat->as.path.binding_count;

                    if (!oc_type_is_error(sty) && sty->kind == OC_TY_ENUM) {
                        const OcEnumInfo *ei = sty->as.enum_info;
                        OcIdent vname = pat->as.path.segments[sc - 1u];
                        if (pat->as.path.generic_arg_count > 0 && sc >= 2u) {
                            OcTypeNode pty_node;
                            memset(&pty_node, 0, sizeof(pty_node));
                            pty_node.kind = OC_TYPE_INSTANCE;
                            pty_node.span = pat->span;
                            pty_node.as.instance.segments = pat->as.path.segments;
                            pty_node.as.instance.segment_count = sc - 1u;
                            pty_node.as.instance.args = pat->as.path.generic_args;
                            pty_node.as.instance.arg_count = pat->as.path.generic_arg_count;
                            OcType *pat_ty = oc_sema_resolve_type(ctx, &pty_node);
                            if (!oc_type_is_error(pat_ty) && !oc_type_eq(pat_ty, sty)) {
                                oc_sema_error(ctx, pat->span,
                                              "pattern enum '%s' does not match subject type '" OC_STR_FMT "'",
                                              oc_type_to_cstr(&ctx->env->res->arena, pat_ty),
                                              OC_STR_ARG(ei->name));
                            }
                        } else if (sc == 2u) {
                            OcStr expected_base = ei->base_name.len > 0 ? ei->base_name : ei->name;
                            if (!oc_str_eq(pat->as.path.segments[0].name, expected_base) &&
                                !oc_str_eq(pat->as.path.segments[0].name, ei->name)) {
                                oc_sema_error(ctx, pat->as.path.segments[0].span,
                                              "pattern enum '" OC_STR_FMT "' does not match subject type '" OC_STR_FMT "'",
                                              OC_STR_ARG(pat->as.path.segments[0].name),
                                              OC_STR_ARG(ei->name));
                            }
                        } else if (sc == 3u) {
                            OcStr expected_base = ei->base_name.len > 0 ? ei->base_name : ei->name;
                            if (!oc_str_eq(pat->as.path.segments[1].name, expected_base)) {
                                oc_sema_error(ctx, pat->as.path.segments[1].span,
                                              "pattern enum '" OC_STR_FMT "' does not match subject type '" OC_STR_FMT "'",
                                              OC_STR_ARG(pat->as.path.segments[1].name),
                                              OC_STR_ARG(ei->name));
                            }
                        } else if (sc > 3u) {
                            oc_sema_error(ctx, pat->span, "invalid enum pattern path");
                        }

                        const OcEnumVariantInfo *v = oc_enum_find_variant(ei, vname.name);
                        if (v == NULL) {
                            OcStr *vnames = NULL;
                            if (ei->variant_count > 0) {
                                vnames = OC_ARENA_NEW_ARRAY(&ctx->env->res->arena, OcStr, ei->variant_count);
                                for (size_t k = 0; k < ei->variant_count; k++) {
                                    vnames[k] = ei->variants[k].name;
                                }
                            }
                            OcStr sug = oc_find_closest_name(vname.name, vnames, ei->variant_count);
                            if (sug.len > 0) {
                                oc_sema_error(ctx, vname.span,
                                              "enum '" OC_STR_FMT "' has no variant '" OC_STR_FMT "'; did you mean '" OC_STR_FMT "'?",
                                              OC_STR_ARG(ei->name), OC_STR_ARG(vname.name), OC_STR_ARG(sug));
                            } else {
                                oc_sema_error(ctx, vname.span,
                                              "enum '" OC_STR_FMT "' has no variant '" OC_STR_FMT "'",
                                              OC_STR_ARG(ei->name), OC_STR_ARG(vname.name));
                            }
                        } else {
                            size_t vpos = (size_t)(v - ei->variants);
                            if (enum_covered != NULL && vpos < enum_vcount) {
                                if (enum_covered[vpos]) {
                                    oc_sema_warning(ctx, pat->span,
                                                    "duplicate match arm for variant '" OC_STR_FMT "." OC_STR_FMT "'",
                                                    OC_STR_ARG(ei->name), OC_STR_ARG(v->name));
                                }
                                enum_covered[vpos] = true;
                            }
                            if (bc != v->payload_count) {
                                oc_sema_error(ctx, pat->span,
                                              "variant '" OC_STR_FMT "." OC_STR_FMT "' has %zu payload%s, but pattern binds %zu",
                                              OC_STR_ARG(ei->name), OC_STR_ARG(v->name),
                                              v->payload_count, v->payload_count == 1u ? "" : "s", bc);
                            }
                            size_t nbind = oc_min_size(bc, v->payload_count);
                            for (size_t b = 0; b < nbind; b++) {
                                OcIdent bid = pat->as.path.bindings[b];
                                if (oc_str_eq_cstr(bid.name, "_")) {
                                    if (oc_type_is_owning(v->payload_types[b])) {
                                        oc_sema_error(ctx, bid.span,
                                                      "cannot discard owning payload of type '%s' with '_'; bind and consume it",
                                                      oc_type_to_cstr(&ctx->env->res->arena, v->payload_types[b]));
                                    }
                                    continue;
                                }
                                OcSymbol *bsym = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, bid.name, bid.span);
                                bsym->type = v->payload_types[b];
                                bsym->is_mut = false;
                                if (!oc_scope_insert(ctx->scope, bsym)) {
                                    oc_sema_error(ctx, bid.span, "duplicate pattern binding '" OC_STR_FMT "'",
                                                  OC_STR_ARG(bid.name));
                                } else {
                                    (void)oc_sema_register_local(ctx, bsym, OC_INIT_INIT);
                                    if (arm_sym_count >= arm_sym_cap) {
                                        size_t nc = arm_sym_cap == 0u ? 8u : arm_sym_cap * 2u;
                                        const OcSymbol **ns = (const OcSymbol **)realloc((void *)arm_syms, nc * sizeof(*ns));
                                        OC_ASSERT(ns != NULL);
                                        arm_syms = ns;
                                        arm_sym_cap = nc;
                                    }
                                    arm_syms[arm_sym_count++] = bsym;
                                }
                            }
                        }
                    } else if (!oc_type_is_error(sty) && sty->kind == OC_TY_ANY_ERROR && sc >= 2u) {
                        /* Any error: name the set (`IoError.NotFound`, `io.IoError.NotFound`);
                         * codes are program-wide, so variants of different sets never collide */
                        OcIdent vname = pat->as.path.segments[sc - 1u];
                        OcTypeNode set_node;
                        memset(&set_node, 0, sizeof(set_node));
                        set_node.kind = OC_TYPE_NAMED;
                        set_node.span = pat->span;
                        set_node.as.named.segments = pat->as.path.segments;
                        set_node.as.named.segment_count = sc - 1u;
                        OcType *set_ty = oc_sema_resolve_type(ctx, &set_node);
                        if (oc_type_is_error(set_ty)) {
                            /* reported */
                        } else if (set_ty->kind != OC_TY_ERROR_SET) {
                            oc_sema_error(ctx, pat->span,
                                          "pattern '%s' is not an error set; a match on 'anyerror' names errors as 'Set.Variant'",
                                          oc_type_to_cstr(&ctx->env->res->arena, set_ty));
                        } else if (bc > 0u) {
                            oc_sema_error(ctx, pat->span, "error set variants carry no payload to bind");
                        } else {
                            const OcErrorSetInfo *ei = set_ty->as.error_set_info;
                            bool found = false;
                            for (size_t k = 0; k < ei->variant_count && !found; k++) {
                                found = oc_str_eq(ei->variants[k].name, vname.name);
                            }
                            if (!found) {
                                oc_sema_error(ctx, vname.span,
                                              "error set '" OC_STR_FMT "' has no variant '" OC_STR_FMT "'",
                                              OC_STR_ARG(ei->name), OC_STR_ARG(vname.name));
                            } else {
                                oc_ptrmap_put(&ctx->env->res->pattern_error_sets, &ctx->env->res->arena, pat, ei);
                            }
                        }
                    } else if (!oc_type_is_error(sty) && sty->kind == OC_TY_ERROR_SET) {
                        const OcErrorSetInfo *ei = sty->as.error_set_info;
                        OcIdent vname = pat->as.path.segments[sc - 1u];
                        if (sc >= 2u && !oc_str_eq(pat->as.path.segments[sc - 2u].name, ei->name)) {
                            oc_sema_error(ctx, pat->as.path.segments[sc - 2u].span,
                                          "pattern error set '" OC_STR_FMT "' does not match subject type '" OC_STR_FMT "'",
                                          OC_STR_ARG(pat->as.path.segments[sc - 2u].name), OC_STR_ARG(ei->name));
                        } else if (bc > 0u) {
                            oc_sema_error(ctx, pat->span, "error set variants carry no payload to bind");
                        }
                        size_t vidx = ei->variant_count;
                        for (size_t k = 0; k < ei->variant_count; k++) {
                            if (oc_str_eq(ei->variants[k].name, vname.name)) {
                                vidx = k;
                                break;
                            }
                        }
                        if (vidx == ei->variant_count) {
                            oc_sema_error(ctx, vname.span,
                                          "error set '" OC_STR_FMT "' has no variant '" OC_STR_FMT "'",
                                          OC_STR_ARG(ei->name), OC_STR_ARG(vname.name));
                        } else if (enum_covered != NULL) {
                            if (enum_covered[vidx]) {
                                oc_sema_warning(ctx, pat->span,
                                                "duplicate match arm for error '" OC_STR_FMT "." OC_STR_FMT "'",
                                                OC_STR_ARG(ei->name), OC_STR_ARG(vname.name));
                            }
                            enum_covered[vidx] = true;
                        }
                    } else if (sc == 1u && bc == 0u) {
                        /* Catch-all variable binding pattern (e.g. `val => ...`) */
                        has_wildcard = true;
                        OcIdent bid = pat->as.path.segments[0];
                        OcType *bind_ty = (seen_null && !oc_type_is_error(sty) && sty->kind == OC_TY_OPTIONAL)
                            ? sty->as.optional.inner
                            : sty;
                        OcSymbol *bsym = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, bid.name, bid.span);
                        bsym->type = bind_ty;
                        bsym->is_mut = false;
                        oc_scope_insert(ctx->scope, bsym);
                        (void)oc_sema_register_local(ctx, bsym, OC_INIT_INIT);
                        if (arm_sym_count >= arm_sym_cap) {
                            size_t nc = arm_sym_cap == 0u ? 8u : arm_sym_cap * 2u;
                            const OcSymbol **ns = (const OcSymbol **)realloc((void *)arm_syms, nc * sizeof(*ns));
                            OC_ASSERT(ns != NULL);
                            arm_syms = ns;
                            arm_sym_cap = nc;
                        }
                        arm_syms[arm_sym_count++] = bsym;
                    } else if (!oc_type_is_error(sty)) {
                        oc_sema_error(ctx, pat->span,
                                      "path pattern cannot match value of type '%s'",
                                      oc_type_to_cstr(&ctx->env->res->arena, sty));
                    }
                    break;
                }
            }
        }

        if (arm->body_block != NULL) {
            oc_sema_check_block_stmts(ctx, arm->body_block, y);
        } else if (arm->body_stmt != NULL) {
            oc_sema_check_stmt(ctx, arm->body_stmt);
        } else if (arm->body_expr != NULL) {
            if (y != NULL) {
                yield_expr(ctx, y, arm->body_expr);
            } else if (arm->body_expr->kind == OC_EXPR_STMT) {
                /* `X => if c { ... }` in a statement `match` is just a statement */
                oc_sema_check_stmt(ctx, arm->body_expr->as.stmt_expr.stmt);
            } else {
                oc_sema_check_expr_rvalue(ctx, arm->body_expr, NULL);
            }
        }

        ctx->scope = prev_scope;

        if (!have_merged) {
            oc_narrow_state_copy(&merged_narrow, &ctx->fn.narrow);
            have_merged = true;
        } else {
            OcNarrowState next_m;
            oc_narrow_state_init(&next_m);
            oc_narrow_state_merge(&next_m, &merged_narrow, &ctx->fn.narrow);
            oc_narrow_state_copy(&merged_narrow, &next_m);
            oc_narrow_state_free(&next_m);
        }
    }
    arm_offsets[arm_count] = arm_sym_count;

    /* Exhaustiveness verification */
    bool exhaustive = has_wildcard;
    if (!oc_type_is_error(sty)) {
        if (sty->kind == OC_TY_ENUM && !has_wildcard) {
            const OcEnumInfo *ei = sty->as.enum_info;
            OcStrBuf missing;
            oc_strbuf_init(&missing);
            size_t miss_count = 0;
            for (size_t v = 0; v < enum_vcount; v++) {
                if (!enum_covered[v]) {
                    if (miss_count > 0) oc_strbuf_push_cstr(&missing, ", ");
                    oc_strbuf_push_str(&missing, ei->name);
                    oc_strbuf_push_char(&missing, '.');
                    oc_strbuf_push_str(&missing, ei->variants[v].name);
                    miss_count++;
                }
            }
            if (miss_count > 0) {
                oc_sema_error(ctx, stmt->span,
                              "non-exhaustive match on enum '" OC_STR_FMT "': missing %s",
                              OC_STR_ARG(ei->name), oc_strbuf_cstr(&missing));
            } else {
                exhaustive = true;
            }
            oc_strbuf_free(&missing);
        } else if (sty->kind == OC_TY_ERROR_SET && !has_wildcard) {
            const OcErrorSetInfo *ei = sty->as.error_set_info;
            OcStrBuf missing;
            oc_strbuf_init(&missing);
            size_t miss_count = 0;
            for (size_t v = 0; v < enum_vcount; v++) {
                if (!enum_covered[v]) {
                    if (miss_count > 0) oc_strbuf_push_cstr(&missing, ", ");
                    oc_strbuf_push_str(&missing, ei->name);
                    oc_strbuf_push_char(&missing, '.');
                    oc_strbuf_push_str(&missing, ei->variants[v].name);
                    miss_count++;
                }
            }
            if (miss_count > 0) {
                oc_sema_error(ctx, stmt->span,
                              "non-exhaustive match on error set '" OC_STR_FMT "': missing %s",
                              OC_STR_ARG(ei->name), oc_strbuf_cstr(&missing));
            } else {
                exhaustive = true;
            }
            oc_strbuf_free(&missing);
        } else if (sty->kind == OC_TY_BOOL && !has_wildcard) {
            if (seen_true && seen_false) {
                exhaustive = true;
            } else {
                oc_sema_error(ctx, stmt->span,
                              "non-exhaustive match on 'bool': missing '%s'",
                              seen_true ? "false" : "true");
            }
        } else if (!has_wildcard) {
            oc_sema_error(ctx, stmt->span,
                          "non-exhaustive match on '%s'; add a '_' wildcard arm",
                          oc_type_to_cstr(&ctx->env->res->arena, sty));
        }
    } else {
        exhaustive = true;
    }

    OcStmtRes *sr = oc_sema_stmt_res_mut(ctx->env->res, stmt);
    sr->scope_depth = arm_depth;
    sr->match_exhaustive = exhaustive;
    sr->match_arm_sym_offsets = arm_offsets;
    sr->match_arm_sym_total = arm_sym_count;
    if (arm_sym_count > 0u) {
        const OcSymbol **arena_syms = OC_ARENA_NEW_ARRAY(&ctx->env->res->arena, const OcSymbol *, arm_sym_count);
        OC_ASSERT(arena_syms != NULL);
        memcpy((void *)arena_syms, (const void *)arm_syms, arm_sym_count * sizeof(const OcSymbol *));
        sr->match_arm_syms = arena_syms;
    }

    if (have_merged && exhaustive) {
        oc_narrow_state_copy(&ctx->fn.narrow, &merged_narrow);
    } else if (have_merged) {
        OcNarrowState next_m;
        oc_narrow_state_init(&next_m);
        oc_narrow_state_merge(&next_m, &base_narrow, &merged_narrow);
        oc_narrow_state_copy(&ctx->fn.narrow, &next_m);
        oc_narrow_state_free(&next_m);
    } else {
        oc_narrow_state_copy(&ctx->fn.narrow, &base_narrow);
    }

    free((void *)arm_syms);
    free(enum_covered);
    oc_narrow_state_free(&base_narrow);
    oc_narrow_state_free(&merged_narrow);
}

void oc_sema_check_block(OcSemaCtx *ctx, const OcStmt *block, OcScopeKind scope_kind) {
    check_scoped_block(ctx, block, scope_kind, NULL);
}

void oc_sema_check_stmt(OcSemaCtx *ctx, const OcStmt *stmt) {
    check_stmt_impl(ctx, stmt, NULL);
}

/* `y` is non-NULL when the statement is used as a value (see check_value_stmt) */
static void check_stmt_impl(OcSemaCtx *ctx, const OcStmt *stmt, OcYield *y) {
    if (stmt == NULL) return;

    if (ctx->fn.narrow.terminated && !ctx->fn.narrow.warned_unreachable) {
        oc_sema_warning(ctx, stmt->span, "unreachable statement");
        ctx->fn.narrow.warned_unreachable = true;
    }

    switch (stmt->kind) {
        case OC_STMT_BLOCK:
            check_scoped_block(ctx, stmt, OC_SCOPE_BLOCK, y);
            break;

        case OC_STMT_LET:
        case OC_STMT_VAR:
        case OC_STMT_CONST:
            check_binding_stmt(ctx, stmt);
            break;

        case OC_STMT_RETURN:
            check_return_stmt(ctx, stmt);
            break;

        case OC_STMT_DEFER:
        case OC_STMT_ERRDEFER: {
            bool is_errdefer = (stmt->kind == OC_STMT_ERRDEFER);
            if (is_errdefer &&
                (!ctx->fn.in_fn || ctx->fn.ret_type == NULL ||
                 ctx->fn.ret_type->kind != OC_TY_ERROR_UNION)) {
                oc_sema_error(ctx, stmt->span,
                              "'errdefer' can only be used in functions returning an error union");
            }
            oc_sema_stmt_res_mut(ctx->env->res, stmt)->scope_depth =
                ctx->scope != NULL ? ctx->scope->depth : 0u;
            ctx->fn.defer_depth++;
            OcNarrowState saved;
            oc_narrow_state_init(&saved);
            oc_narrow_state_copy(&saved, &ctx->fn.narrow);
            oc_sema_check_stmt(ctx, stmt->as.defer_stmt.body);
            oc_narrow_state_copy(&ctx->fn.narrow, &saved);
            oc_narrow_state_free(&saved);
            ctx->fn.defer_depth--;
            break;
        }

        case OC_STMT_BREAK: {
            OcTypeLoopTrack *tr = NULL;
            if (ctx->fn.defer_depth > 0u) {
                oc_sema_error(ctx, stmt->span, "'break' is not allowed inside 'defer' or 'errdefer'");
            } else if (ctx->fn.loop_depth == 0u) {
                oc_sema_error(ctx, stmt->span, "'break' outside of loop");
            } else {
                tr = find_loop_track(ctx, stmt->as.jump.label);
            }
            const OcExpr *bval = stmt->as.jump.value;
            if (bval != NULL) {
                if (tr != NULL && tr->yield != NULL) {
                    yield_expr(ctx, tr->yield, bval);
                } else {
                    if (tr != NULL && !tr->is_loop) {
                        oc_sema_error(ctx, bval->span,
                                      "only 'loop' can produce a value with 'break', not 'for' or 'while'");
                    } else if (tr != NULL) {
                        oc_sema_error(ctx, bval->span,
                                      "'break' has a value, but this 'loop' is not used as a value");
                    }
                    oc_sema_check_expr_rvalue(ctx, bval, NULL);
                }
            } else if (tr != NULL && tr->yield != NULL) {
                oc_sema_error(ctx, stmt->span,
                              "this 'loop' is used as a value, so 'break' needs one: 'break <value>'");
            }
            if (tr != NULL) {
                OcNarrowState cur_copy;
                oc_narrow_state_init(&cur_copy);
                oc_narrow_state_copy(&cur_copy, &ctx->fn.narrow);
                cur_copy.terminated = false;
                if (!tr->has_break) {
                    oc_narrow_state_copy(&tr->break_narrow, &cur_copy);
                    tr->has_break = true;
                } else {
                    OcNarrowState merged;
                    oc_narrow_state_init(&merged);
                    oc_narrow_state_merge(&merged, &tr->break_narrow, &cur_copy);
                    oc_narrow_state_copy(&tr->break_narrow, &merged);
                    oc_narrow_state_free(&merged);
                }
                oc_narrow_state_free(&cur_copy);
            }
            ctx->fn.narrow.terminated = true;
            break;
        }

        case OC_STMT_CONTINUE: {
            if (ctx->fn.defer_depth > 0u) {
                oc_sema_error(ctx, stmt->span, "'continue' is not allowed inside 'defer' or 'errdefer'");
            } else if (ctx->fn.loop_depth == 0u) {
                oc_sema_error(ctx, stmt->span, "'continue' outside of loop");
            } else {
                (void)find_loop_track(ctx, stmt->as.jump.label);
            }
            ctx->fn.narrow.terminated = true;
            break;
        }

        case OC_STMT_ASSERT: {
            OcNarrowList t_facts = { 0 }, f_facts = { 0 };
            OcExprInfo ci = oc_sema_check_cond_with_narrowing(ctx, stmt->as.assert_stmt.cond, &t_facts, &f_facts);
            if (!oc_type_is_error(ci.type) && ci.type->kind != OC_TY_BOOL) {
                oc_sema_report_type_mismatch(ctx, stmt->as.assert_stmt.cond->span, "'assert' condition",
                                             ctx->env->res->types.ty_bool, ci.type);
            }
            if (stmt->as.assert_stmt.msg != NULL) {
                (void)oc_sema_check_panic_message(ctx, stmt->as.assert_stmt.msg);
            }
            if (ci.is_const && ci.const_val.kind == OC_CONST_BOOL && !ci.const_val.bool_val) {
                oc_sema_stmt_res_mut(ctx->env->res, stmt)->assert_diverges = true;
                ctx->fn.narrow.terminated = true; /* `assert(false)` always panics */
            } else {
                oc_sema_apply_narrowing(ctx, &t_facts); /* After `assert(x != null)`, `x` is not null */
            }
            oc_narrow_list_free(&t_facts);
            oc_narrow_list_free(&f_facts);
            break;
        }

        case OC_STMT_IF:
            check_if_stmt(ctx, stmt, y);
            break;

        case OC_STMT_WHILE:
            check_while_stmt(ctx, stmt);
            break;

        case OC_STMT_FOR:
            check_for_stmt(ctx, stmt);
            break;

        case OC_STMT_LOOP:
            check_loop_stmt(ctx, stmt, y);
            break;

        case OC_STMT_MATCH:
            check_match_stmt(ctx, stmt, y);
            break;

        case OC_STMT_UNSAFE: {
            oc_sema_stmt_res_mut(ctx->env->res, stmt)->scope_depth =
                (ctx->scope != NULL ? ctx->scope->depth : 0u) + 1u;
            size_t entry_idx = oc_sema_add_unsafe_entry(ctx, OC_UNSAFE_BLOCK, stmt->span,
                                                        ctx->fn.name, OC_STR_LIT(""));
            size_t prev_idx = ctx->fn.active_unsafe_entry_idx;
            bool prev_has = ctx->fn.has_active_unsafe_entry;
            ctx->fn.active_unsafe_entry_idx = entry_idx;
            ctx->fn.has_active_unsafe_entry = true;
            ctx->fn.unsafe_depth++;

            check_scoped_block(ctx, stmt->as.unsafe_stmt.body, OC_SCOPE_BLOCK, y);

            ctx->fn.unsafe_depth--;
            ctx->fn.active_unsafe_entry_idx = prev_idx;
            ctx->fn.has_active_unsafe_entry = prev_has;
            break;
        }

        case OC_STMT_WITH: {
            OcExprInfo init_info = oc_sema_check_expr_rvalue(ctx, stmt->as.with_stmt.init, NULL);
            OcType *res_ty = oc_sema_default_type(ctx, init_info.type);

            /* If the scoped resource is a struct with `deinit(take self)`, ensure
             * `deinit` is type-checked and lowered for automatic cleanup on scope exit. */
            bool has_valid_deinit = false;
            if (res_ty != NULL && res_ty->kind == OC_TY_STRUCT) {
                const OcStructInfo *si = res_ty->as.struct_info;
                const OcMethodInfo *dm = oc_struct_find_method(si, OC_STR_LIT("deinit"));
                if (dm != NULL && !dm->is_generic && dm->self_kind == OC_SELF_TAKE &&
                    dm->fn_type != NULL && dm->fn_type->as.fn_type.param_count == 0u) {
                    oc_sema_ensure_inst_method_checked(ctx, si, dm, stmt->span);
                    has_valid_deinit = true;
                }
            }
            if (res_ty != NULL && !oc_type_is_error(res_ty) && oc_type_is_owning(res_ty) && !has_valid_deinit) {
                oc_sema_error(ctx, stmt->as.with_stmt.init->span,
                              "'with' requires a struct with 'fn deinit(take self)', but '%s' has none",
                              oc_type_to_cstr(&ctx->env->res->arena, res_ty));
            }

            OcScope *prev_scope = ctx->scope;
            ctx->scope = oc_scope_new(&ctx->env->res->arena, prev_scope, OC_SCOPE_BLOCK);
            OcStmtRes *sr = oc_sema_stmt_res_mut(ctx->env->res, stmt);
            sr->type = res_ty;
            sr->scope_depth = ctx->scope->depth;

            OcIdent bname = stmt->as.with_stmt.binding_name;
            if (!oc_str_eq_cstr(bname.name, "_")) {
                OcSymbol *sym = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, bname.name, bname.span);
                sym->type = res_ty;
                sym->is_mut = true;
                sym->is_scoped_resource = true;
                sym->stmt_decl = stmt;
                sym->is_resolved = true;
                oc_scope_insert(ctx->scope, sym);
                (void)oc_sema_register_local(ctx, sym, OC_INIT_INIT);
                sr->binding_sym = sym;
            }

            if (stmt->as.with_stmt.body != NULL && stmt->as.with_stmt.body->kind == OC_STMT_BLOCK) {
                for (size_t i = 0; i < stmt->as.with_stmt.body->as.block.stmt_count; i++) {
                    oc_sema_check_stmt(ctx, stmt->as.with_stmt.body->as.block.stmts[i]);
                }
            }

            ctx->scope = prev_scope;
            break;
        }

        case OC_STMT_COMPTIME_IF: {
            OcExprInfo ci = oc_sema_check_expr_rvalue(ctx, stmt->as.comptime_if.cond, ctx->env->res->types.ty_bool);
            if (!oc_type_is_error(ci.type) && ci.type->kind != OC_TY_BOOL) {
                oc_sema_report_type_mismatch(ctx, stmt->as.comptime_if.cond->span, "'comptime if' condition",
                                             ctx->env->res->types.ty_bool, ci.type);
            }
            OcConstVal cv;
            memset(&cv, 0, sizeof(cv));
            bool taken = false;
            if (oc_comptime_eval_expr(ctx, stmt->as.comptime_if.cond, &cv)) {
                taken = (cv.kind == OC_CONST_BOOL) ? cv.bool_val : (cv.u64_val != 0u);
            }
            OcStmtRes *sr = oc_sema_stmt_res_mut(ctx->env->res, stmt);
            sr->has_comptime_if = true;
            sr->comptime_if_taken = taken;
            if (taken) {
                if (stmt->as.comptime_if.then_block != NULL) {
                    oc_sema_check_block(ctx, stmt->as.comptime_if.then_block, OC_SCOPE_BLOCK);
                }
            } else if (stmt->as.comptime_if.else_branch != NULL) {
                oc_sema_check_stmt(ctx, stmt->as.comptime_if.else_branch);
            }
            break;
        }

        case OC_STMT_COMPTIME_ASSERT: {
            OcExprInfo ci = oc_sema_check_expr_rvalue(ctx, stmt->as.comptime_assert.cond, ctx->env->res->types.ty_bool);
            if (!oc_type_is_error(ci.type) && ci.type->kind != OC_TY_BOOL) {
                oc_sema_report_type_mismatch(ctx, stmt->as.comptime_assert.cond->span, "'comptime assert' condition",
                                             ctx->env->res->types.ty_bool, ci.type);
                break;
            }
            OcConstVal cv;
            memset(&cv, 0, sizeof(cv));
            if (oc_comptime_eval_expr(ctx, stmt->as.comptime_assert.cond, &cv)) {
                bool ok = (cv.kind == OC_CONST_BOOL) ? cv.bool_val : (cv.u64_val != 0u);
                if (!ok) {
                    if (stmt->as.comptime_assert.has_msg) {
                        oc_sema_error(ctx, stmt->span, "comptime assertion failed: " OC_STR_FMT,
                                      OC_STR_ARG(stmt->as.comptime_assert.msg));
                    } else {
                        oc_sema_error(ctx, stmt->span, "comptime assertion failed");
                    }
                }
            }
            break;
        }

        case OC_STMT_ASSIGN:
            check_assign_stmt(ctx, stmt);
            break;

        case OC_STMT_EXPR:
            (void)oc_sema_check_expr_rvalue(ctx, stmt->as.expr_stmt.expr, NULL);
            break;
    }
}

/* --- Function & Method Body Entry --- */

void oc_sema_check_fn_body(OcSemaCtx *ctx, const OcItem *fn_item, OcType *fn_type,
                           OcStructInfo *owner_struct) {
    if (fn_item == NULL || fn_item->as.fn_decl.body == NULL) {
        return;
    }

    OcScope *prev_scope = ctx->scope;
    ctx->scope = oc_scope_new(&ctx->env->res->arena, prev_scope, OC_SCOPE_FN);
    ctx->fn.scope_depth = ctx->scope->depth;

    /* Reset per-function local table and Pass A narrowing state */
    ctx->fn.local_count = 0;
    ctx->fn.narrow.count = 0;
    ctx->fn.narrow.terminated = false;
    ctx->fn.narrow.warned_unreachable = false;
    ctx->fn.type_loop_count = 0;
    ctx->fn.loop_depth = 0;
    ctx->fn.defer_depth = 0;
    ctx->fn.unsafe_depth = 0;
    ctx->fn.has_active_unsafe_entry = false;

    ctx->fn.in_fn = true;
    ctx->fn.name = fn_item->as.fn_decl.name.name;
    ctx->fn.ret_type = fn_type->as.fn_type.ret_type;
    ctx->fn.owner_struct = owner_struct;
    ctx->fn.self_sym = NULL;
    ctx->fn.is_deinit = (owner_struct != NULL &&
                         oc_str_eq_cstr(fn_item->as.fn_decl.name.name, "deinit"));

    /* Format qualified name for method audit/diagnostics (e.g. Counter.tick) */
    if (owner_struct != NULL) {
        OcStrBuf qname;
        oc_strbuf_init(&qname);
        oc_strbuf_push_str(&qname, owner_struct->name);
        oc_strbuf_push_char(&qname, '.');
        oc_strbuf_push_str(&qname, fn_item->as.fn_decl.name.name);
        char *copy = oc_arena_strdup_n(&ctx->env->res->arena, oc_strbuf_cstr(&qname), qname.len);
        if (copy != NULL) {
            ctx->fn.name = oc_str_from_parts(copy, qname.len);
        }
        oc_strbuf_free(&qname);
    }

    /* Bind parameters into function scope */
    size_t sig_idx = 0;
    for (size_t i = 0; i < fn_item->as.fn_decl.param_count; i++) {
        const OcParam *p = &fn_item->as.fn_decl.params[i];
        if (p->is_self) {
            const OcItemRes *ir = oc_sema_item_res(ctx->env->res, fn_item);
            const OcImplInfo *impl = ir != NULL ? ir->impl_owner : NULL;
            if (owner_struct != NULL || impl != NULL) {
                OcType *self_ty = impl != NULL ? impl->target : owner_struct->self_type;
                if (self_ty == NULL) {
                    OcSymbol *struct_sym = oc_scope_lookup(ctx->mod.scope, owner_struct->name);
                    self_ty = struct_sym != NULL ? struct_sym->type : ctx->env->res->types.ty_error;
                }
                OcSymbol *ss = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, OC_STR_LIT("self"), p->span);
                ss->type = self_ty;
                ss->is_mut = (p->self_kind == OC_SELF_MUT_REF || p->self_kind == OC_SELF_TAKE);
                ss->is_param = true;
                ss->is_self = true;
                ss->self_kind = p->self_kind;
                oc_scope_insert(ctx->scope, ss);
                oc_sema_register_local(ctx, ss, OC_INIT_INIT);
                ctx->fn.self_sym = ss;
            }
            continue;
        }

        OcType *pty = sig_idx < fn_type->as.fn_type.param_count
            ? fn_type->as.fn_type.params[sig_idx]
            : ctx->env->res->types.ty_error;
        sig_idx++;

        if (oc_str_eq_cstr(p->name.name, "_")) {
            if (!oc_type_is_error(pty) && oc_type_is_owning(pty)) {
                oc_sema_error(ctx, p->name.span,
                              "cannot discard owning parameter of type '%s' with '_'",
                              oc_type_to_cstr(&ctx->env->res->arena, pty));
            }
            continue;
        }
        OcSymbol *ps = oc_sema_alloc_symbol(ctx, OC_SYM_VAR, p->name.name, p->name.span);
        ps->type = pty;
        ps->is_mut = false;
        ps->is_param = true;
        if (oc_scope_insert(ctx->scope, ps)) {
            oc_sema_register_local(ctx, ps, OC_INIT_INIT);
        }
    }

    /* Pass A: Type checking, name/method resolution, and flow-sensitive narrowing */
    const OcStmt *body = fn_item->as.fn_decl.body;
    if (body->kind == OC_STMT_BLOCK) {
        for (size_t i = 0; i < body->as.block.stmt_count; i++) {
            oc_sema_check_stmt(ctx, body->as.block.stmts[i]);
        }
    }

    /* Missing return check for non-void functions */
    OcType *ret = ctx->fn.ret_type;
    bool needs_explicit_return = (ret != NULL) &&
                                 !oc_type_is_error(ret) &&
                                 (ret->kind != OC_TY_VOID) &&
                                 !(ret->kind == OC_TY_ERROR_UNION &&
                                   ret->as.error_union.ok_type->kind == OC_TY_VOID);
    if (needs_explicit_return && !ctx->fn.narrow.terminated) {
        oc_sema_error(ctx, fn_item->as.fn_decl.name.span,
                      "function '" OC_STR_FMT "' may exit without returning a value of type '%s'",
                      OC_STR_ARG(ctx->fn.name),
                      oc_type_to_cstr(&ctx->env->res->arena, ret));
    }

    /* Pass B: Post-typecheck safety analysis (definite init, ownership/moves, borrows, escape) */
    oc_sema_check_fn_safety(ctx, fn_item);

    ctx->fn.in_fn = false;
    ctx->fn.owner_struct = NULL;
    ctx->fn.self_sym = NULL;
    ctx->fn.is_deinit = false;
    ctx->scope = prev_scope;
}
