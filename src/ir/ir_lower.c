#include "ir/ir_lower.h"
#include "ir/ir_static.h"
#include "sema/sema_internal.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    OcStr name;
    OcSlotId slot;
    const OcType *type;
    uint32_t scope_depth;
} OcLowerVar;

typedef struct {
    const OcStmt *stmt;
    bool is_errdefer;
    bool is_resource_deinit;
    OcSlotId resource_slot;
    OcStr deinit_fn_name;
    const OcType *resource_type;
    uint32_t scope_depth;
} OcDeferEntry;

/* Where an `if` / `match` / block / `loop` used as a value stores its result */
typedef struct {
    OcSlotId slot;        /* OC_SLOT_INVALID when the value is void or noreturn */
    const OcType *type;
} OcLowerYield;

typedef struct {
    OcBlockId break_bb;
    OcBlockId continue_bb;
    uint32_t scope_depth;
    OcStr label;          /* Loop label, empty if none */
    OcSlotId result_slot; /* `loop` used as a value: where `break value` stores it */
    const OcType *result_ty;
} OcLoopTarget;

typedef struct {
    const OcModule *ast_mod;
    const OcSemaResult *sema;
    const OcTypeTable *types;
    OcScope *cur_module_scope;
    OcStr cur_module_prefix;
    const OcSourceFile *cur_source; /* file of the module being lowered (lines, panic messages) */
    OcDiagEngine *diag;
    OcIrModule *ir;

    OcIrFn *fn;
    OcBlockId cur_bb;
    const OcStructInfo *cur_struct;
    OcSlotId cur_self_slot;
    const OcType *cur_self_type;
    bool cur_self_is_ptr;

    uint32_t scope_depth;

    OcLowerVar *vars;
    size_t var_count;
    size_t var_cap;

    OcDeferEntry *defers;
    size_t defer_count;
    size_t defer_cap;

    OcLoopTarget *loops;
    size_t loop_count;
    size_t loop_cap;

    /* Static data: globals, data constants, and the strings / arrays they point into */
    OcStaticEnv statics;
    OcStr error_names_sym;
    bool next_call_variadic;  /* the next emitted call passes C variadic arguments */ /* `__oc_error_names` once built: [codes + 1]str, by program-wide code */
    /* std.os, when the program loaded it: the entry stores argc / argv there */
    OcScope *os_scope;
    OcStr os_prefix;

    bool lowering_root; /* Lowering the root module (whose `main` is the program entry) */
} OcLowerCtx;

/* --- Scope & Variable Table --- */

static void lower_push_var(OcLowerCtx *c, OcStr name, OcSlotId slot, const OcType *type) {
    if (c->var_count >= c->var_cap) {
        size_t nc = c->var_cap == 0 ? 32u : c->var_cap * 2u;
        OcLowerVar *next = (OcLowerVar *)realloc(c->vars, nc * sizeof(OcLowerVar));
        OC_ASSERT(next != NULL);
        c->vars = next;
        c->var_cap = nc;
    }
    c->vars[c->var_count++] = (OcLowerVar){
        .name = name,
        .slot = slot,
        .type = type,
        .scope_depth = c->scope_depth
    };
}

static const OcLowerVar *lower_find_var(const OcLowerCtx *c, OcStr name) {
    for (size_t i = c->var_count; i > 0; i--) {
        if (oc_str_eq(c->vars[i - 1u].name, name)) {
            return &c->vars[i - 1u];
        }
    }
    return NULL;
}

static void lower_push_defer(OcLowerCtx *c, const OcStmt *stmt, bool is_errdefer) {
    if (c->defer_count >= c->defer_cap) {
        size_t nc = c->defer_cap == 0 ? 16u : c->defer_cap * 2u;
        OcDeferEntry *next = (OcDeferEntry *)realloc(c->defers, nc * sizeof(OcDeferEntry));
        OC_ASSERT(next != NULL);
        c->defers = next;
        c->defer_cap = nc;
    }
    c->defers[c->defer_count++] = (OcDeferEntry){
        .stmt = stmt,
        .is_errdefer = is_errdefer,
        .is_resource_deinit = false,
        .resource_slot = OC_SLOT_INVALID,
        .deinit_fn_name = OC_STR_LIT(""),
        .resource_type = NULL,
        .scope_depth = c->scope_depth
    };
}

static void lower_push_resource_deinit(OcLowerCtx *c, OcSlotId slot, OcStr deinit_fn,
                                       const OcType *res_ty) {
    if (c->defer_count >= c->defer_cap) {
        size_t nc = c->defer_cap == 0 ? 16u : c->defer_cap * 2u;
        OcDeferEntry *next = (OcDeferEntry *)realloc(c->defers, nc * sizeof(OcDeferEntry));
        OC_ASSERT(next != NULL);
        c->defers = next;
        c->defer_cap = nc;
    }
    c->defers[c->defer_count++] = (OcDeferEntry){
        .stmt = NULL,
        .is_errdefer = false,
        .is_resource_deinit = true,
        .resource_slot = slot,
        .deinit_fn_name = deinit_fn,
        .resource_type = res_ty,
        .scope_depth = c->scope_depth
    };
}

static void lower_push_loop(OcLowerCtx *c, OcBlockId break_bb, OcBlockId continue_bb,
                            OcStr label, const OcLowerYield *y) {
    if (c->loop_count >= c->loop_cap) {
        size_t nc = c->loop_cap == 0 ? 8u : c->loop_cap * 2u;
        OcLoopTarget *next = (OcLoopTarget *)realloc(c->loops, nc * sizeof(OcLoopTarget));
        OC_ASSERT(next != NULL);
        c->loops = next;
        c->loop_cap = nc;
    }
    c->loops[c->loop_count++] = (OcLoopTarget){
        .break_bb = break_bb,
        .continue_bb = continue_bb,
        .scope_depth = c->scope_depth,
        .label = label,
        .result_slot = y != NULL ? y->slot : OC_SLOT_INVALID,
        .result_ty = y != NULL ? y->type : NULL
    };
}

/* The loop a `break` / `continue` leaves: the innermost one, or the one with `label` */
static const OcLoopTarget *find_loop_target(const OcLowerCtx *c, OcStr label) {
    if (c->loop_count == 0) return NULL;
    if (label.len == 0) return &c->loops[c->loop_count - 1u];
    for (size_t i = c->loop_count; i > 0; i--) {
        if (oc_str_eq(c->loops[i - 1u].label, label)) return &c->loops[i - 1u];
    }
    return NULL;
}

static void lower_pop_loop(OcLowerCtx *c) {
    OC_ASSERT(c->loop_count > 0);
    c->loop_count--;
}

static void lower_stmt(OcLowerCtx *c, const OcStmt *stmt);
static void lower_stmt_y(OcLowerCtx *c, const OcStmt *stmt, const OcLowerYield *y);
static void lower_block_body_y(OcLowerCtx *c, const OcStmt *blk, const OcLowerYield *y);
static OcValId lower_expr(OcLowerCtx *c, const OcExpr *expr);
static OcValId lower_lvalue_addr(OcLowerCtx *c, const OcExpr *expr, const OcType **out_elem_ty);
static const OcSymbol *static_data_sym(const OcLowerCtx *c, const OcExpr *expr);
static OcValId lower_runtime_builtin(OcLowerCtx *c, const OcExpr *expr, const OcType *ty);
static void lower_entry_wrapper(OcLowerCtx *c, const OcType *fty, OcStr user_name);
static void emit_store_at(OcLowerCtx *c, OcValId addr, OcValId val, const OcType *ty);
static OcValId static_addr(OcLowerCtx *c, const OcSymbol *sym);
static OcValId emit_call_inst(OcLowerCtx *c, OcStr callee_name, const OcType *ret_ty,
                              const OcValId *args, size_t arg_count);
static OcValId lower_call_arg(OcLowerCtx *c, const OcType *fty, size_t i, const OcExpr *arg);
static void emit_br_merge_value(OcLowerCtx *c, OcBlockId merge_bb, OcValId v);

static void emit_defers_down_to(OcLowerCtx *c, uint32_t min_depth, bool include_errdefer) {
    for (size_t i = c->defer_count; i > 0; i--) {
        OcDeferEntry d = c->defers[i - 1u];
        if (d.scope_depth < min_depth) break;
        if (d.is_errdefer && !include_errdefer) continue;
        if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
            if (d.is_resource_deinit) {
                OcValId val = oc_ir_emit_slot_load(c->fn, c->cur_bb, d.resource_type, d.resource_slot);
                emit_call_inst(c, d.deinit_fn_name, c->types->ty_void, &val, 1u);
            } else {
                lower_stmt(c, d.stmt);
            }
        }
    }
}

static void pop_scope(OcLowerCtx *c, bool emit_defers) {
    if (emit_defers && !oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
        emit_defers_down_to(c, c->scope_depth, false);
    }
    while (c->defer_count > 0 && c->defers[c->defer_count - 1u].scope_depth >= c->scope_depth) {
        c->defer_count--;
    }
    while (c->var_count > 0 && c->vars[c->var_count - 1u].scope_depth >= c->scope_depth) {
        c->var_count--;
    }
    OC_ASSERT(c->scope_depth > 0);
    c->scope_depth--;
}

/* --- Type & Constant Helpers --- */

static const OcType *expr_type(const OcLowerCtx *c, const OcExpr *expr) {
    const OcType *t = oc_sema_expr_type(c->sema, expr);
    if (t == NULL) return c->types->ty_i32;
    if (t->kind == OC_TY_UNTYPED_INT) return c->types->ty_i32;
    if (t->kind == OC_TY_UNTYPED_FLOAT) return c->types->ty_f64;
    return t;
}

static OcValId emit_zero_value(OcLowerCtx *c, const OcType *t) {
    if (t == NULL || t->kind == OC_TY_VOID || t->kind == OC_TY_NORETURN) {
        return OC_VAL_INVALID;
    }
    if (oc_type_is_int(t)) {
        return oc_ir_emit_const_int(c->fn, c->cur_bb, t, 0u);
    }
    if (oc_type_is_float(t)) {
        return oc_ir_emit_const_float(c->fn, c->cur_bb, t, 0.0);
    }
    if (t->kind == OC_TY_BOOL) {
        return oc_ir_emit_const_bool(c->fn, c->cur_bb, c->types->ty_bool, false);
    }
    if (t->kind == OC_TY_OPTIONAL) {
        return oc_ir_emit_const_null(c->fn, c->cur_bb, t);
    }
    if (t->kind == OC_TY_STR) {
        return oc_ir_emit_const_str(c->fn, c->cur_bb, c->types->ty_str, OC_STR_LIT("\"\""));
    }
    /* Aggregate / pointer default via zeroed temp slot */
    OcSlotId tmp = oc_ir_slot_new(c->fn, OC_STR_LIT(".zero"), t);
    return oc_ir_emit_slot_load(c->fn, c->cur_bb, t, tmp);
}

static OcValId emit_cast_if_needed(OcLowerCtx *c, OcValId val, const OcType *dst) {
    if (val == OC_VAL_INVALID || dst == NULL || dst->kind == OC_TY_VOID || dst->kind == OC_TY_NORETURN) {
        return val;
    }
    const OcType *src = c->fn->values[val].type;
    if (oc_type_eq(src, dst)) {
        return val;
    }
    /* An enum with a backing type converts through it, so a signed tag sign-extends */
    if (src->kind == OC_TY_ENUM && src->as.enum_info->backing_type != NULL &&
        oc_type_is_int(dst) && !oc_type_eq(dst, src->as.enum_info->backing_type)) {
        OcValId as_backing = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST,
                                              src->as.enum_info->backing_type, val);
        return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, dst, as_backing);
    }
    /* T -> ?T */
    if (dst->kind == OC_TY_OPTIONAL) {
        if (src->kind == OC_TY_NULL) {
            return oc_ir_emit_const_null(c->fn, c->cur_bb, dst);
        }
        OcValId inner = emit_cast_if_needed(c, val, dst->as.optional.inner);
        return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_OPT_SOME, dst, inner);
    }
    /* T / E -> T ! E */
    if (dst->kind == OC_TY_ERROR_UNION) {
        if (src->kind == OC_TY_ERROR_SET || src->kind == OC_TY_ANY_ERROR ||
            src->kind == OC_TY_ERROR_UNION) {
            return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, dst, val);
        }
        if (dst->as.error_union.ok_type->kind == OC_TY_VOID) {
            OcValId z = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_u8, 0u);
            return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_ERR_OK, dst, z);
        }
        OcValId ok_v = emit_cast_if_needed(c, val, dst->as.error_union.ok_type);
        return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_ERR_OK, dst, ok_v);
    }
    /* [N]T -> []T / []mut T */
    if (dst->kind == OC_TY_SLICE && src->kind == OC_TY_ARRAY) {
        OcSlotId tmp = oc_ir_slot_new(c->fn, OC_STR_LIT(".arr_slice"), src);
        oc_ir_emit_slot_store(c->fn, c->cur_bb, tmp, val);
        const OcType *many_ty = oc_type_many_ptr((OcTypeTable *)c->types,
                                                 dst->as.ptr.elem, dst->as.ptr.is_mut);
        OcValId ptr = oc_ir_emit_slot_addr(c->fn, c->cur_bb, many_ty, tmp);
        OcValId len = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, src->as.array.len);
        return oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_SLICE_MAKE, dst, ptr, len);
    }
    /* *[N]T -> []T / *mut [N]T -> []mut T */
    if (dst->kind == OC_TY_SLICE && src->kind == OC_TY_PTR && src->as.ptr.elem->kind == OC_TY_ARRAY) {
        const OcType *many_ty = oc_type_many_ptr((OcTypeTable *)c->types,
                                                 dst->as.ptr.elem, dst->as.ptr.is_mut);
        OcValId ptr = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, many_ty, val);
        OcValId len = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize,
                                           src->as.ptr.elem->as.array.len);
        return oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_SLICE_MAKE, dst, ptr, len);
    }
    /* Mutability weakening or explicit conversion */
    return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, dst, val);
}

static OcValId lower_expr_as(OcLowerCtx *c, const OcExpr *expr, const OcType *dst) {
    const OcVtableInfo *dyn_vt = expr != NULL ? oc_sema_dyn_coercion(c->sema, expr) : NULL;
    if (dyn_vt != NULL && dst != NULL) {
        /* `*T` -> `*dyn I`: a (data pointer, vtable) pair */
        const OcType *dyn_ty = dst->kind == OC_TY_OPTIONAL ? dst->as.optional.inner : dst;
        OcValId data = lower_expr(c, expr);
        OcValId vt = oc_ir_emit_const_fn(c->fn, c->cur_bb, c->types->ty_usize, dyn_vt->label);
        OcValId fat = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_SLICE_MAKE, dyn_ty, data, vt);
        return emit_cast_if_needed(c, fat, dst);
    }
    if (dst != NULL && dst->kind == OC_TY_SLICE && expr != NULL) {
        const OcType *et = expr_type(c, expr);
        const OcSymbol *csym = et->kind == OC_TY_ARRAY ? static_data_sym(c, expr) : NULL;
        if (csym != NULL) {
            const OcType *many_ty = oc_type_many_ptr((OcTypeTable *)c->types,
                                                     dst->as.ptr.elem, dst->as.ptr.is_mut);
            OcValId ptr = emit_cast_if_needed(c, static_addr(c, csym), many_ty);
            OcValId len = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, et->as.array.len);
            return oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_SLICE_MAKE, dst, ptr, len);
        }
        if (et->kind == OC_TY_ARRAY && expr->kind == OC_EXPR_IDENT) {
            const OcLowerVar *v = lower_find_var(c, expr->as.ident.name);
            if (v != NULL) {
                const OcType *many_ty = oc_type_many_ptr((OcTypeTable *)c->types,
                                                         dst->as.ptr.elem, dst->as.ptr.is_mut);
                OcValId ptr = oc_ir_emit_slot_addr(c->fn, c->cur_bb, many_ty, v->slot);
                OcValId len = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize,
                                                   et->as.array.len);
                return oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_SLICE_MAKE, dst, ptr, len);
            }
        }
    }
    OcValId v = lower_expr(c, expr);
    return emit_cast_if_needed(c, v, dst);
}

/* --- Static Data (globals and data constants) --- */

/* The global `var` or data constant (one without a folded scalar value) that `expr` (an
 * identifier or a module member) names, if any. Local `const` bindings are ordinary slots. */
static const OcSymbol *static_data_sym(const OcLowerCtx *c, const OcExpr *expr) {
    if (expr == NULL || (expr->kind != OC_EXPR_IDENT && expr->kind != OC_EXPR_FIELD)) return NULL;
    if (expr->kind == OC_EXPR_IDENT && lower_find_var(c, expr->as.ident.name) != NULL) return NULL;
    const OcSymbol *sym = oc_sema_expr_symbol(c->sema, expr);
    if (oc_static_is_data_const(sym) || oc_static_is_global_var(sym)) return sym;
    return NULL;
}

/* Address of the static storage of `sym` (`*mut T` for a `var`, `*T` for a constant) */
static OcValId static_addr(OcLowerCtx *c, const OcSymbol *sym) {
    OcStr name = oc_static_global_of(&c->statics, sym);
    bool is_mut = oc_static_is_global_var(sym);
    const OcType *pty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)sym->type, is_mut);
    return oc_ir_emit_global_addr(c->fn, c->cur_bb, pty, name);
}

static OcValId load_static(OcLowerCtx *c, const OcSymbol *sym) {
    OcValId addr = static_addr(c, sym);
    return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_LOAD, sym->type, addr);
}

/* --- Error Names --- */

/* The table of error names, indexed by program-wide error code (entry 0 is unused) */
static OcStr error_names_table(OcLowerCtx *c, const OcType **out_ty) {
    const OcSemaResult *sema = c->sema;
    uint64_t n = (uint64_t)sema->error_code_count + 1u;
    const OcType *tty = oc_type_array((OcTypeTable *)c->types, c->types->ty_str, n);
    *out_ty = tty;
    if (c->error_names_sym.len > 0) return c->error_names_sym;
    uint8_t *bytes = (uint8_t *)calloc((size_t)n, 16u);
    OcIrDataReloc *relocs = (OcIrDataReloc *)calloc((size_t)n, sizeof(OcIrDataReloc));
    OC_ASSERT(bytes != NULL && relocs != NULL);
    OcStr empty = oc_static_string(&c->statics, OC_STR_LIT(""));
    for (uint64_t k = 0; k < n; k++) relocs[k] = (OcIrDataReloc){ .offset = 16u * k, .sym = empty, .addend = 0 };
    for (size_t s = 0; s < sema->error_set_count; s++) {
        const OcErrorSetInfo *ei = sema->error_sets[s];
        for (size_t v = 0; v < ei->variant_count; v++) {
            uint64_t code = (uint64_t)ei->first_code + v;
            if (code >= n) continue;
            OcStr nm = ei->variants[v].name;
            relocs[code].sym = oc_static_string(&c->statics, nm);
            uint64_t len = nm.len;
            memcpy(bytes + 16u * code + 8u, &len, sizeof(len));
        }
    }
    c->error_names_sym = oc_static_add_table(&c->statics, OC_STR_LIT("__oc_error_names"), tty, bytes,
                                             16u * n, 8u, relocs, (size_t)n);
    free(bytes);
    free(relocs);
    return c->error_names_sym;
}

/* `@error_name(e)`: the variant name of an error code (out-of-range codes give "") */
static OcValId emit_error_name(OcLowerCtx *c, OcValId err) {
    const OcType *tty = NULL;
    OcStr tbl = error_names_table(c, &tty);
    const OcType *str_ty = c->types->ty_str;
    const OcType *many = oc_type_many_ptr((OcTypeTable *)c->types, (OcType *)str_ty, false);
    const OcType *pty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)tty, false);
    OcValId base = oc_ir_emit_global_addr(c->fn, c->cur_bb, pty, tbl);
    OcValId mp = emit_cast_if_needed(c, base, many);
    OcValId idx = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, c->types->ty_usize, err);
    OcValId cnt = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, tty->as.array.len);
    OcValId ok = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_CMP_LT, c->types->ty_bool, idx, cnt);
    OcValId zero = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, 0u);
    OcBlockId in_bb = oc_ir_block_new(c->fn, OC_STR_LIT("errname.in"));
    OcBlockId out_bb = oc_ir_block_new(c->fn, OC_STR_LIT("errname.out"));
    OcBlockId end_bb = oc_ir_block_new(c->fn, OC_STR_LIT("errname.end"));
    OcValId sel = oc_ir_block_add_param(c->fn, end_bb, c->types->ty_usize);
    OcValId arg_in = idx, arg_out = zero;
    oc_ir_emit_br_cond(c->fn, c->cur_bb, ok, in_bb, NULL, 0, out_bb, NULL, 0);
    c->cur_bb = in_bb;
    oc_ir_emit_br(c->fn, c->cur_bb, end_bb, &arg_in, 1);
    c->cur_bb = out_bb;
    oc_ir_emit_br(c->fn, c->cur_bb, end_bb, &arg_out, 1);
    c->cur_bb = end_bb;
    const OcType *eptr = oc_type_ptr((OcTypeTable *)c->types, (OcType *)str_ty, false);
    OcValId ea = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_INDEX_ADDR, eptr, mp, sel);
    return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_LOAD, str_ty, ea);
}

/* An error value of type `ty` (a set or `anyerror`) with program-wide code `code` */
static OcValId emit_error_code(OcLowerCtx *c, const OcType *ty, uint32_t code) {
    OcValId res = oc_ir_val_new(c->fn, ty, OC_VAL_INST, c->cur_bb, 0);
    OcIrInst inst;
    memset(&inst, 0, sizeof(inst));
    inst.op = OC_IR_ERR_FAIL;
    inst.result = res;
    inst.type = ty;
    inst.op0 = OC_VAL_INVALID;
    inst.op1 = OC_VAL_INVALID;
    inst.slot = OC_SLOT_INVALID;
    inst.field_idx = code;
    inst.br_true.target = OC_BLOCK_INVALID;
    inst.br_false.target = OC_BLOCK_INVALID;
    oc_ir_block_append(c->fn, c->cur_bb, inst);
    return res;
}

/* Error-set variant value: its program-wide error code */
static OcValId emit_error_value(OcLowerCtx *c, const OcType *set_ty, OcStr variant) {
    uint32_t tag = oc_error_code(set_ty->as.error_set_info, variant);
    OcValId res = oc_ir_val_new(c->fn, set_ty, OC_VAL_INST, c->cur_bb, 0);
    OcIrInst inst;
    memset(&inst, 0, sizeof(inst));
    inst.op = OC_IR_ERR_FAIL;
    inst.result = res;
    inst.type = set_ty;
    inst.op0 = OC_VAL_INVALID;
    inst.op1 = OC_VAL_INVALID;
    inst.slot = OC_SLOT_INVALID;
    inst.field_idx = tag;
    inst.br_true.target = OC_BLOCK_INVALID;
    inst.br_false.target = OC_BLOCK_INVALID;
    oc_ir_block_append(c->fn, c->cur_bb, inst);
    return res;
}

/* --- Lvalue Address Lowering --- */

static OcValId lower_lvalue_addr(OcLowerCtx *c, const OcExpr *expr, const OcType **out_elem_ty) {
    if (expr == NULL) return OC_VAL_INVALID;
    if (expr->kind == OC_EXPR_GROUP) {
        return lower_lvalue_addr(c, expr->as.group.inner, out_elem_ty);
    }

    if (expr->kind == OC_EXPR_SELF) {
        if (c->cur_self_is_ptr) {
            OcValId p = oc_ir_emit_slot_load(c->fn, c->cur_bb, c->cur_self_type, c->cur_self_slot);
            if (out_elem_ty != NULL) *out_elem_ty = c->cur_self_type->as.ptr.elem;
            return p;
        }
        const OcType *pty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)c->cur_self_type, false);
        if (out_elem_ty != NULL) *out_elem_ty = c->cur_self_type;
        return oc_ir_emit_slot_addr(c->fn, c->cur_bb, pty, c->cur_self_slot);
    }

    const OcSymbol *csym = static_data_sym(c, expr);
    if (csym != NULL) {
        if (out_elem_ty != NULL) *out_elem_ty = csym->type;
        return static_addr(c, csym);
    }

    if (expr->kind == OC_EXPR_IDENT) {
        const OcLowerVar *v = lower_find_var(c, expr->as.ident.name);
        if (v != NULL) {
            const OcType *ety = expr_type(c, expr);
            const OcType *target_ty = v->type;
            if (v->type->kind == OC_TY_OPTIONAL && ety != NULL &&
                !oc_type_eq(v->type, ety) && oc_type_eq(v->type->as.optional.inner, ety)) {
                /* Narrowed `?T -> T`: payload lives at byte offset 0 of the optional slot */
                OcValId loaded = oc_ir_emit_slot_load(c->fn, c->cur_bb, v->type, v->slot);
                oc_ir_emit_null_check(c->fn, c->cur_bb, loaded);
                target_ty = ety;
            }
            const OcType *pty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)target_ty, true);
            if (out_elem_ty != NULL) *out_elem_ty = target_ty;
            return oc_ir_emit_slot_addr(c->fn, c->cur_bb, pty, v->slot);
        }
    }

    if (expr->kind == OC_EXPR_DEREF) {
        OcValId ptr = lower_expr(c, expr->as.deref.target);
        const OcType *pt = c->fn->values[ptr].type;
        if (out_elem_ty != NULL) {
            *out_elem_ty = oc_type_is_pointer_like(pt) ? pt->as.ptr.elem : expr_type(c, expr);
        }
        return ptr;
    }

    if (expr->kind == OC_EXPR_FIELD) {
        const OcType *t_ty = expr_type(c, expr->as.field.target);
        OcValId base_ptr = OC_VAL_INVALID;
        const OcType *struct_ty = t_ty;
        if (t_ty->kind == OC_TY_PTR) {
            base_ptr = lower_expr(c, expr->as.field.target);
            struct_ty = t_ty->as.ptr.elem;
        } else {
            const OcType *et = NULL;
            base_ptr = lower_lvalue_addr(c, expr->as.field.target, &et);
            if (et != NULL) struct_ty = et;
        }
        if (struct_ty != NULL && struct_ty->kind == OC_TY_STRUCT) {
            const OcStructInfo *si = struct_ty->as.struct_info;
            uint32_t fidx = 0;
            uint64_t foff = 0;
            const OcType *fty = expr_type(c, expr);
            for (size_t i = 0; i < si->field_count; i++) {
                if (oc_str_eq(si->fields[i].name, expr->as.field.field.name)) {
                    fidx = (uint32_t)i;
                    foff = si->fields[i].offset;
                    fty = si->fields[i].type;
                    break;
                }
            }
            const OcType *fpty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)fty, true);
            OcValId res = oc_ir_val_new(c->fn, fpty, OC_VAL_INST, c->cur_bb, 0);
            OcIrInst inst;
            memset(&inst, 0, sizeof(inst));
            inst.op = OC_IR_FIELD_ADDR;
            inst.result = res;
            inst.type = fpty;
            inst.op0 = base_ptr;
            inst.op1 = OC_VAL_INVALID;
            inst.slot = OC_SLOT_INVALID;
            inst.field_idx = fidx;
            inst.imm_u64 = foff;
            inst.br_true.target = OC_BLOCK_INVALID;
            inst.br_false.target = OC_BLOCK_INVALID;
            oc_ir_block_append(c->fn, c->cur_bb, inst);
            if (out_elem_ty != NULL) *out_elem_ty = fty;
            return res;
        }
    }

    if (expr->kind == OC_EXPR_INDEX) {
        const OcType *t_ty = expr_type(c, expr->as.index.target);
        OcValId idx = lower_expr(c, expr->as.index.index);
        OcValId base_ptr = OC_VAL_INVALID;
        const OcType *elem_ty = expr_type(c, expr);

        if (t_ty->kind == OC_TY_SLICE) {
            OcValId sl = lower_expr(c, expr->as.index.target);
            OcValId len = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_SLICE_LEN, c->types->ty_usize, sl);
            oc_ir_emit_bounds_check(c->fn, c->cur_bb, idx, len);
            const OcType *mpty = oc_type_many_ptr((OcTypeTable *)c->types, t_ty->as.ptr.elem, t_ty->as.ptr.is_mut);
            base_ptr = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_SLICE_PTR, mpty, sl);
            elem_ty = t_ty->as.ptr.elem;
        } else if (t_ty->kind == OC_TY_ARRAY) {
            const OcType *et = NULL;
            base_ptr = lower_lvalue_addr(c, expr->as.index.target, &et);
            OcValId len = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, t_ty->as.array.len);
            oc_ir_emit_bounds_check(c->fn, c->cur_bb, idx, len);
            elem_ty = t_ty->as.array.elem;
        } else if (t_ty->kind == OC_TY_MANY_PTR) {
            base_ptr = lower_expr(c, expr->as.index.target);
            elem_ty = t_ty->as.ptr.elem;
        }

        const OcType *epty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)elem_ty, true);
        if (out_elem_ty != NULL) *out_elem_ty = elem_ty;
        return oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_INDEX_ADDR, epty, base_ptr, idx);
    }

    /* Fallback: materialize rvalue into temp slot and take its address */
    OcValId val = lower_expr(c, expr);
    const OcType *vt = val != OC_VAL_INVALID ? c->fn->values[val].type : c->types->ty_i32;
    OcSlotId tmp = oc_ir_slot_new(c->fn, OC_STR_LIT(".tmp"), vt);
    if (val != OC_VAL_INVALID) {
        oc_ir_emit_slot_store(c->fn, c->cur_bb, tmp, val);
    }
    const OcType *pty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)vt, true);
    if (out_elem_ty != NULL) *out_elem_ty = vt;
    return oc_ir_emit_slot_addr(c->fn, c->cur_bb, pty, tmp);
}

/* --- Expression Lowering --- */

static OcIrOp binop_to_ir(OcBinaryOp op) {
    switch (op) {
        case OC_BIN_ADD:      return OC_IR_ADD;
        case OC_BIN_SUB:      return OC_IR_SUB;
        case OC_BIN_MUL:      return OC_IR_MUL;
        case OC_BIN_DIV:      return OC_IR_DIV;
        case OC_BIN_MOD:      return OC_IR_MOD;
        case OC_BIN_WRAP_ADD: return OC_IR_WRAP_ADD;
        case OC_BIN_WRAP_SUB: return OC_IR_WRAP_SUB;
        case OC_BIN_WRAP_MUL: return OC_IR_WRAP_MUL;
        case OC_BIN_SHL:      return OC_IR_SHL;
        case OC_BIN_SHR:      return OC_IR_SHR;
        case OC_BIN_BIT_AND:  return OC_IR_BIT_AND;
        case OC_BIN_BIT_XOR:  return OC_IR_BIT_XOR;
        case OC_BIN_BIT_OR:   return OC_IR_BIT_OR;
        case OC_BIN_EQ:       return OC_IR_CMP_EQ;
        case OC_BIN_NEQ:      return OC_IR_CMP_NE;
        case OC_BIN_LT:       return OC_IR_CMP_LT;
        case OC_BIN_LE:       return OC_IR_CMP_LE;
        case OC_BIN_GT:       return OC_IR_CMP_GT;
        case OC_BIN_GE:       return OC_IR_CMP_GE;
        default:              return OC_IR_ADD;
    }
}

/* `a OP b` on two `str` values: a byte-wise lexicographic comparison (a shorter string that is
 * a prefix of the longer one orders first). Computes an order of -1 / 0 / 1, then `order OP 0`. */
static OcValId lower_str_compare(OcLowerCtx *c, OcIrOp op, OcValId a, OcValId b) {
    OcIrFn *fn = c->fn;
    const OcType *usz = c->types->ty_usize;
    const OcType *u8 = c->types->ty_u8;
    const OcType *i32 = c->types->ty_i32;
    const OcType *bool_ty = c->types->ty_bool;
    const OcType *bytes_ty = oc_type_many_ptr((OcTypeTable *)c->types, (OcType *)u8, false);
    const OcType *byte_ptr = oc_type_ptr((OcTypeTable *)c->types, (OcType *)u8, false);

    OcValId la = oc_ir_emit_unary(fn, c->cur_bb, OC_IR_SLICE_LEN, usz, a);
    OcValId lb = oc_ir_emit_unary(fn, c->cur_bb, OC_IR_SLICE_LEN, usz, b);
    OcValId pa = oc_ir_emit_unary(fn, c->cur_bb, OC_IR_SLICE_PTR, bytes_ty, a);
    OcValId pb = oc_ir_emit_unary(fn, c->cur_bb, OC_IR_SLICE_PTR, bytes_ty, b);

    OcBlockId use_a = oc_ir_block_new(fn, OC_STR_LIT("strcmp.min_a"));
    OcBlockId use_b = oc_ir_block_new(fn, OC_STR_LIT("strcmp.min_b"));
    OcBlockId loop_bb = oc_ir_block_new(fn, OC_STR_LIT("strcmp.loop"));
    OcBlockId body_bb = oc_ir_block_new(fn, OC_STR_LIT("strcmp.body"));
    OcBlockId next_bb = oc_ir_block_new(fn, OC_STR_LIT("strcmp.next"));
    OcBlockId diff_bb = oc_ir_block_new(fn, OC_STR_LIT("strcmp.diff"));
    OcBlockId tail_bb = oc_ir_block_new(fn, OC_STR_LIT("strcmp.tail"));
    OcBlockId tail2_bb = oc_ir_block_new(fn, OC_STR_LIT("strcmp.tail_eq"));
    OcBlockId less_bb = oc_ir_block_new(fn, OC_STR_LIT("strcmp.less"));
    OcBlockId greater_bb = oc_ir_block_new(fn, OC_STR_LIT("strcmp.greater"));
    OcBlockId equal_bb = oc_ir_block_new(fn, OC_STR_LIT("strcmp.equal"));
    OcBlockId merge_bb = oc_ir_block_new(fn, OC_STR_LIT("strcmp.end"));
    OcValId n = oc_ir_block_add_param(fn, loop_bb, usz);
    OcValId i = oc_ir_block_add_param(fn, loop_bb, usz);
    OcValId order = oc_ir_block_add_param(fn, merge_bb, i32);

    OcValId a_shorter = oc_ir_emit_binary(fn, c->cur_bb, OC_IR_CMP_LT, bool_ty, la, lb);
    oc_ir_emit_br_cond(fn, c->cur_bb, a_shorter, use_a, NULL, 0, use_b, NULL, 0);

    OcValId args[2];
    args[0] = la;
    args[1] = oc_ir_emit_const_int(fn, use_a, usz, 0u);
    oc_ir_emit_br(fn, use_a, loop_bb, args, 2u);
    args[0] = lb;
    args[1] = oc_ir_emit_const_int(fn, use_b, usz, 0u);
    oc_ir_emit_br(fn, use_b, loop_bb, args, 2u);

    OcValId more = oc_ir_emit_binary(fn, loop_bb, OC_IR_CMP_LT, bool_ty, i, n);
    oc_ir_emit_br_cond(fn, loop_bb, more, body_bb, NULL, 0, tail_bb, NULL, 0);

    OcValId ea = oc_ir_emit_binary(fn, body_bb, OC_IR_INDEX_ADDR, byte_ptr, pa, i);
    OcValId eb = oc_ir_emit_binary(fn, body_bb, OC_IR_INDEX_ADDR, byte_ptr, pb, i);
    OcValId ca = oc_ir_emit_unary(fn, body_bb, OC_IR_LOAD, u8, ea);
    OcValId cb = oc_ir_emit_unary(fn, body_bb, OC_IR_LOAD, u8, eb);
    OcValId same = oc_ir_emit_binary(fn, body_bb, OC_IR_CMP_EQ, bool_ty, ca, cb);
    oc_ir_emit_br_cond(fn, body_bb, same, next_bb, NULL, 0, diff_bb, NULL, 0);

    args[0] = n;
    args[1] = oc_ir_emit_binary(fn, next_bb, OC_IR_WRAP_ADD, usz, i,
                                oc_ir_emit_const_int(fn, next_bb, usz, 1u));
    oc_ir_emit_br(fn, next_bb, loop_bb, args, 2u);

    OcValId byte_less = oc_ir_emit_binary(fn, diff_bb, OC_IR_CMP_LT, bool_ty, ca, cb);
    oc_ir_emit_br_cond(fn, diff_bb, byte_less, less_bb, NULL, 0, greater_bb, NULL, 0);

    OcValId len_less = oc_ir_emit_binary(fn, tail_bb, OC_IR_CMP_LT, bool_ty, la, lb);
    oc_ir_emit_br_cond(fn, tail_bb, len_less, less_bb, NULL, 0, tail2_bb, NULL, 0);
    OcValId len_eq = oc_ir_emit_binary(fn, tail2_bb, OC_IR_CMP_EQ, bool_ty, la, lb);
    oc_ir_emit_br_cond(fn, tail2_bb, len_eq, equal_bb, NULL, 0, greater_bb, NULL, 0);

    OcValId v = oc_ir_emit_const_int(fn, less_bb, i32, (uint64_t)(int64_t)-1);
    oc_ir_emit_br(fn, less_bb, merge_bb, &v, 1u);
    v = oc_ir_emit_const_int(fn, greater_bb, i32, 1u);
    oc_ir_emit_br(fn, greater_bb, merge_bb, &v, 1u);
    v = oc_ir_emit_const_int(fn, equal_bb, i32, 0u);
    oc_ir_emit_br(fn, equal_bb, merge_bb, &v, 1u);

    c->cur_bb = merge_bb;
    OcValId zero = oc_ir_emit_const_int(fn, merge_bb, i32, 0u);
    return oc_ir_emit_binary(fn, merge_bb, op, bool_ty, order, zero);
}

/* A comparison, with `str` operands compared by content */
static OcValId emit_compare(OcLowerCtx *c, OcIrOp op, OcValId a, OcValId b) {
    const OcType *t = c->fn->values[a].type;
    if (t != NULL && t->kind == OC_TY_STR) {
        return lower_str_compare(c, op, a, b);
    }
    return oc_ir_emit_binary(c->fn, c->cur_bb, op, c->types->ty_bool, a, b);
}

static OcValId lower_short_circuit(OcLowerCtx *c, const OcExpr *expr) {
    bool is_and = (expr->as.binary.op == OC_BIN_LOG_AND);
    OcValId lhs = lower_expr(c, expr->as.binary.lhs);

    OcBlockId rhs_bb = oc_ir_block_new(c->fn, is_and ? OC_STR_LIT("and.rhs") : OC_STR_LIT("or.rhs"));
    OcBlockId merge_bb = oc_ir_block_new(c->fn, is_and ? OC_STR_LIT("and.end") : OC_STR_LIT("or.end"));
    OcValId result = oc_ir_block_add_param(c->fn, merge_bb, c->types->ty_bool);

    OcValId short_val = oc_ir_emit_const_bool(c->fn, c->cur_bb, c->types->ty_bool, !is_and);
    if (is_and) {
        oc_ir_emit_br_cond(c->fn, c->cur_bb, lhs, rhs_bb, NULL, 0, merge_bb, &short_val, 1u);
    } else {
        oc_ir_emit_br_cond(c->fn, c->cur_bb, lhs, merge_bb, &short_val, 1u, rhs_bb, NULL, 0);
    }

    c->cur_bb = rhs_bb;
    OcValId rhs = lower_expr(c, expr->as.binary.rhs);
    if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
        emit_br_merge_value(c, merge_bb, rhs);
    }

    c->cur_bb = merge_bb;
    return result;
}

static OcValId emit_call_inst(OcLowerCtx *c, OcStr callee_name, const OcType *ret_ty,
                              const OcValId *args, size_t arg_count) {
    bool has_res = (ret_ty != NULL && ret_ty->kind != OC_TY_VOID && ret_ty->kind != OC_TY_NORETURN);
    OcValId res = has_res ? oc_ir_val_new(c->fn, ret_ty, OC_VAL_INST, c->cur_bb, 0) : OC_VAL_INVALID;

    OcIrInst inst;
    memset(&inst, 0, sizeof(inst));
    inst.op = OC_IR_CALL;
    inst.imm_bool = c->next_call_variadic;
    c->next_call_variadic = false;
    inst.result = res;
    inst.type = ret_ty;
    inst.op0 = OC_VAL_INVALID;
    inst.op1 = OC_VAL_INVALID;
    inst.slot = OC_SLOT_INVALID;
    inst.str_val = callee_name;
    inst.br_true.target = OC_BLOCK_INVALID;
    inst.br_false.target = OC_BLOCK_INVALID;

    if (arg_count > 0) {
        inst.args = (OcValId *)malloc(arg_count * sizeof(OcValId));
        OC_ASSERT(inst.args != NULL);
        memcpy(inst.args, args, arg_count * sizeof(OcValId));
        inst.arg_count = arg_count;
    }

    oc_ir_block_append(c->fn, c->cur_bb, inst);
    if (ret_ty != NULL && ret_ty->kind == OC_TY_NORETURN) {
        oc_ir_emit_unreachable(c->fn, c->cur_bb);
    }
    return res;
}

static OcStr make_prefixed_symbol_name(OcArena *arena, OcStr prefix, OcStr name) {
    if (prefix.len == 0) return name;
    OcStrBuf buf;
    oc_strbuf_init(&buf);
    oc_strbuf_push_str(&buf, prefix);
    oc_strbuf_push_str(&buf, name);
    char *copy = oc_arena_strdup_n(arena, oc_strbuf_cstr(&buf), buf.len);
    OcStr res = copy != NULL ? oc_str_from_parts(copy, buf.len) : name;
    oc_strbuf_free(&buf);
    return res;
}

static OcStr make_method_symbol_name(OcArena *arena, OcStr mod_prefix, OcStr struct_name, OcStr method_name) {
    OcStrBuf buf;
    oc_strbuf_init(&buf);
    if (mod_prefix.len > 0) {
        oc_strbuf_push_str(&buf, mod_prefix);
    }
    oc_strbuf_push_str(&buf, struct_name);
    oc_strbuf_push_char(&buf, '.');
    oc_strbuf_push_str(&buf, method_name);
    char *copy = oc_arena_strdup_n(arena, oc_strbuf_cstr(&buf), buf.len);
    OcStr res = copy != NULL ? oc_str_from_parts(copy, buf.len) : method_name;
    oc_strbuf_free(&buf);
    return res;
}

static OcStr struct_mangled_name(const OcStructInfo *si) {
    return si->mangled_name.len > 0 ? si->mangled_name : si->name;
}

static OcValId emit_call_indirect(OcLowerCtx *c, OcValId fn_val, const OcType *ret_ty,
                                  OcValId *args, size_t arg_count) {
    bool has_res = (ret_ty != NULL && ret_ty->kind != OC_TY_VOID && ret_ty->kind != OC_TY_NORETURN);
    OcValId res = has_res ? oc_ir_val_new(c->fn, ret_ty, OC_VAL_INST, c->cur_bb, 0) : OC_VAL_INVALID;
    OcIrInst inst;
    memset(&inst, 0, sizeof(inst));
    inst.op = OC_IR_CALL_INDIRECT;
    inst.imm_bool = c->next_call_variadic;
    c->next_call_variadic = false;
    inst.result = res;
    inst.type = ret_ty;
    inst.op0 = fn_val;
    inst.op1 = OC_VAL_INVALID;
    inst.slot = OC_SLOT_INVALID;
    inst.args = args;
    inst.arg_count = arg_count;
    inst.br_true.target = OC_BLOCK_INVALID;
    inst.br_false.target = OC_BLOCK_INVALID;
    oc_ir_block_append(c->fn, c->cur_bb, inst);
    if (ret_ty != NULL && ret_ty->kind == OC_TY_NORETURN) {
        oc_ir_emit_unreachable(c->fn, c->cur_bb);
    }
    return res;
}

/* The receiver argument of an interface method call: a pointer for `self` / `mut self`, the
 * value for `take self`. `recv_ty` is the receiver expression's type. */
static OcValId lower_receiver_arg(OcLowerCtx *c, const OcExpr *recv, const OcType *recv_ty,
                                  OcSelfKind self_kind, const OcType *self_type) {
    bool recv_is_ptr = recv_ty->kind == OC_TY_PTR;
    if (self_kind == OC_SELF_REF || self_kind == OC_SELF_MUT_REF) {
        return recv_is_ptr ? lower_expr(c, recv) : lower_lvalue_addr(c, recv, NULL);
    }
    if (recv_is_ptr) {
        OcValId p = lower_expr(c, recv);
        return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_LOAD, self_type, p);
    }
    return lower_expr(c, recv);
}

/* A call that sema resolved through an interface: `recv.m(...)`, `T.f(...)` or `dyn.m(...)` */
static OcValId lower_iface_call(OcLowerCtx *c, const OcExpr *expr, const OcMethodCall *mc) {
    const OcExpr *callee = expr->as.call.callee;
    size_t argc = expr->as.call.arg_count;
    const OcType *ret_ty = expr_type(c, expr);
    const OcType *fty = mc->fn_type;
    bool has_self = mc->self_kind != OC_SELF_NONE;
    size_t total = argc + (has_self ? 1u : 0u);
    OcValId *args = total > 0 ? (OcValId *)malloc(total * sizeof(OcValId)) : NULL;
    OC_ASSERT(total == 0 || args != NULL);

    OcValId fn_ptr = OC_VAL_INVALID;
    if (has_self) {
        const OcExpr *recv = callee->as.field.target;
        const OcType *recv_ty = expr_type(c, recv);
        if (mc->kind == OC_MCALL_DYN) {
            OcValId fat = lower_expr(c, recv);
            const OcType *bytes_ty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)c->types->ty_u8,
                                                 recv_ty->as.ptr.is_mut);
            args[0] = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_SLICE_PTR, bytes_ty, fat);
            OcValId vt = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_SLICE_LEN, c->types->ty_usize, fat);
            OcValId off = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize,
                                               (uint64_t)mc->vtable_index * 8u);
            OcValId slot = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_ADD, c->types->ty_usize, vt, off);
            fn_ptr = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, fty, slot);
        } else {
            args[0] = lower_receiver_arg(c, recv, recv_ty, mc->self_kind, mc->self_type);
        }
    }
    size_t base = has_self ? 1u : 0u;
    for (size_t i = 0; i < argc; i++) {
        const OcType *pt = (fty != NULL && fty->kind == OC_TY_FN && i < fty->as.fn_type.param_count)
            ? fty->as.fn_type.params[i] : NULL;
        args[base + i] = lower_expr_as(c, expr->as.call.args[i], pt);
    }
    if (mc->kind == OC_MCALL_DYN) {
        return emit_call_indirect(c, fn_ptr, ret_ty, args, total);
    }
    OcValId r = emit_call_inst(c, mc->symbol, ret_ty, args, total);
    free(args);
    return r;
}

/* `a == b` / `a < b` through an `Eq` / `Ord` impl: `eq(&a, &b)` / `cmp(&a, &b)` */
static OcValId lower_op_call(OcLowerCtx *c, const OcExpr *expr, const OcOpCall *opc) {
    OcValId args[2];
    args[0] = lower_lvalue_addr(c, expr->as.binary.lhs, NULL);
    args[1] = lower_lvalue_addr(c, expr->as.binary.rhs, NULL);
    OcBinaryOp op = expr->as.binary.op;
    if (!opc->is_cmp) {
        OcValId r = emit_call_inst(c, opc->call.symbol, c->types->ty_bool, args, 2u);
        if (op == OC_BIN_NEQ) {
            return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_LOG_NOT, c->types->ty_bool, r);
        }
        return r;
    }
    OcValId ord = emit_call_inst(c, opc->call.symbol, opc->ordering, args, 2u);
    const OcEnumInfo *ei = opc->ordering->as.enum_info;
    const OcEnumVariantInfo *v_less = oc_enum_find_variant(ei, OC_STR_LIT("Less"));
    const OcEnumVariantInfo *v_greater = oc_enum_find_variant(ei, OC_STR_LIT("Greater"));
    OC_ASSERT(v_less != NULL && v_greater != NULL);
    /* a < b: Less;  a <= b: not Greater;  a > b: Greater;  a >= b: not Less */
    bool want_less = (op == OC_BIN_LT || op == OC_BIN_GE);
    bool negate = (op == OC_BIN_LE || op == OC_BIN_GE);
    uint32_t tag_v = want_less ? v_less->tag_value : v_greater->tag_value;
    if (op == OC_BIN_LE) tag_v = v_greater->tag_value;
    OcValId tag = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_ENUM_TAG, c->types->ty_u32, ord);
    OcValId want = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_u32, tag_v);
    return oc_ir_emit_binary(c->fn, c->cur_bb, negate ? OC_IR_CMP_NE : OC_IR_CMP_EQ,
                             c->types->ty_bool, tag, want);
}

static OcValId lower_call_expr(OcLowerCtx *c, const OcExpr *expr) {
    const OcExpr *callee = expr->as.call.callee;
    size_t argc = expr->as.call.arg_count;
    const OcType *ret_ty = expr_type(c, expr);

    const OcMethodCall *iface_call = oc_sema_method_call(c->sema, expr);
    if (iface_call != NULL) {
        return lower_iface_call(c, expr, iface_call);
    }

    /* Explicit generic method call: `recv.method[T](...)` or `S.make[T](...)` */
    if (callee != NULL &&
        (callee->kind == OC_EXPR_INDEX || callee->kind == OC_EXPR_GENERIC_INST)) {
        const OcExpr *inst_target = callee->kind == OC_EXPR_INDEX
            ? callee->as.index.target
            : callee->as.generic_inst.target;
        const OcSymbol *inst_msym = oc_sema_expr_symbol(c->sema, callee);
        if (inst_target != NULL && inst_target->kind == OC_EXPR_FIELD &&
            inst_msym != NULL && inst_msym->kind == OC_SYM_FN) {
            const OcExpr *recv = inst_target->as.field.target;
            const OcSymbol *tsym = oc_sema_expr_symbol(c->sema, recv);
            const OcType *tty = expr_type(c, recv);
            const OcType *fty = inst_msym->type;

            if (tsym != NULL && tsym->kind == OC_SYM_TYPE && tty->kind == OC_TY_STRUCT) {
                const OcStructInfo *si = tty->as.struct_info;
                OcValId *args = argc > 0 ? (OcValId *)malloc(argc * sizeof(OcValId)) : NULL;
                for (size_t i = 0; i < argc; i++) {
                    const OcType *pt = (fty != NULL && fty->kind == OC_TY_FN &&
                                        i < fty->as.fn_type.param_count)
                        ? fty->as.fn_type.params[i] : NULL;
                    args[i] = lower_expr_as(c, expr->as.call.args[i], pt);
                }
                OcStr qname = make_method_symbol_name(&c->ir->arena, si->module_prefix,
                                                      struct_mangled_name(si), inst_msym->name);
                OcValId r = emit_call_inst(c, qname, ret_ty, args, argc);
                free(args);
                return r;
            }

            const OcType *struct_ty = tty->kind == OC_TY_PTR ? tty->as.ptr.elem : tty;
            if (struct_ty->kind == OC_TY_STRUCT && inst_msym->is_self) {
                const OcStructInfo *si = struct_ty->as.struct_info;
                size_t total = argc + 1u;
                OcValId *args = (OcValId *)malloc(total * sizeof(OcValId));
                OC_ASSERT(args != NULL);

                if (inst_msym->self_kind == OC_SELF_REF || inst_msym->self_kind == OC_SELF_MUT_REF) {
                    if (tty->kind == OC_TY_PTR) {
                        args[0] = lower_expr(c, recv);
                    } else {
                        args[0] = lower_lvalue_addr(c, recv, NULL);
                    }
                } else {
                    if (tty->kind == OC_TY_PTR) {
                        OcValId p = lower_expr(c, recv);
                        args[0] = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_LOAD, struct_ty, p);
                    } else {
                        args[0] = lower_expr(c, recv);
                    }
                }
                for (size_t i = 0; i < argc; i++) {
                    const OcType *pt = (fty != NULL && fty->kind == OC_TY_FN &&
                                        i < fty->as.fn_type.param_count)
                        ? fty->as.fn_type.params[i] : NULL;
                    args[i + 1u] = lower_expr_as(c, expr->as.call.args[i], pt);
                }
                OcStr qname = make_method_symbol_name(&c->ir->arena, si->module_prefix,
                                                      struct_mangled_name(si), inst_msym->name);
                OcValId r = emit_call_inst(c, qname, ret_ty, args, total);
                free(args);
                return r;
            }
        }
    }

    /* Method call, static method call, or enum variant constructor */
    if (callee != NULL && callee->kind == OC_EXPR_FIELD) {
        const OcSymbol *tsym = oc_sema_expr_symbol(c->sema, callee->as.field.target);
        const OcType *tty = expr_type(c, callee->as.field.target);
        OcStr mname = callee->as.field.field.name;

        if (tsym != NULL && tsym->kind == OC_SYM_TYPE) {
            if (tty->kind == OC_TY_ENUM) {
                const OcEnumInfo *ei = tty->as.enum_info;
                const OcEnumVariantInfo *v = oc_enum_find_variant(ei, mname);
                uint32_t tag = v != NULL ? v->tag_value : 0u;
                OcValId *pargs = NULL;
                if (argc > 0) {
                    pargs = (OcValId *)malloc(argc * sizeof(OcValId));
                    OC_ASSERT(pargs != NULL);
                    for (size_t i = 0; i < argc; i++) {
                        const OcType *pt = (v != NULL && i < v->payload_count) ? v->payload_types[i] : NULL;
                        pargs[i] = lower_expr_as(c, expr->as.call.args[i], pt);
                    }
                }
                OcValId res = oc_ir_val_new(c->fn, tty, OC_VAL_INST, c->cur_bb, 0);
                OcIrInst inst;
                memset(&inst, 0, sizeof(inst));
                inst.op = OC_IR_ENUM_MAKE;
                inst.result = res;
                inst.type = tty;
                inst.op0 = OC_VAL_INVALID;
                inst.op1 = OC_VAL_INVALID;
                inst.slot = OC_SLOT_INVALID;
                inst.field_idx = tag;
                inst.args = pargs;
                inst.arg_count = argc;
                inst.br_true.target = OC_BLOCK_INVALID;
                inst.br_false.target = OC_BLOCK_INVALID;
                oc_ir_block_append(c->fn, c->cur_bb, inst);
                return res;
            }

            if (tty->kind == OC_TY_STRUCT) {
                const OcStructInfo *si = tty->as.struct_info;
                const OcSymbol *inst_msym = oc_sema_expr_symbol(c->sema, callee);
                const OcMethodInfo *m = oc_struct_find_method(si, mname);
                const OcType *fty = (inst_msym != NULL && inst_msym->type != NULL)
                    ? inst_msym->type
                    : (m != NULL ? m->fn_type : NULL);
                OcStr eff_mname = (inst_msym != NULL && inst_msym->kind == OC_SYM_FN)
                    ? inst_msym->name : mname;
                OcValId *args = argc > 0 ? (OcValId *)malloc(argc * sizeof(OcValId)) : NULL;
                for (size_t i = 0; i < argc; i++) {
                    const OcType *pt = (fty != NULL && fty->kind == OC_TY_FN &&
                                        i < fty->as.fn_type.param_count)
                        ? fty->as.fn_type.params[i] : NULL;
                    args[i] = lower_expr_as(c, expr->as.call.args[i], pt);
                }
                OcStr qname = make_method_symbol_name(&c->ir->arena, si->module_prefix,
                                                      struct_mangled_name(si), eff_mname);
                OcValId r = emit_call_inst(c, qname, ret_ty, args, argc);
                free(args);
                return r;
            }
        }

        /* Imported module function call: `mod.fn(...)` */
        if (tsym != NULL && tsym->kind == OC_SYM_IMPORT) {
            const OcSymbol *msym = oc_sema_expr_symbol(c->sema, callee);
            const OcType *mty = expr_type(c, callee);
            OcValId *args = argc > 0 ? (OcValId *)malloc(argc * sizeof(OcValId)) : NULL;
            for (size_t i = 0; i < argc; i++) {
                args[i] = lower_call_arg(c, mty, i, expr->as.call.args[i]);
            }
            OcStr cname = (msym != NULL && !msym->is_extern && !msym->is_export)
                ? make_prefixed_symbol_name(&c->ir->arena, msym->module_prefix, msym->name)
                : (msym != NULL ? msym->name : mname);
            c->next_call_variadic = mty != NULL && mty->kind == OC_TY_FN && mty->as.fn_type.is_variadic;
            OcValId r = emit_call_inst(c, cname, ret_ty, args, argc);
            free(args);
            return r;
        }

        /* Instance method call */
        const OcType *struct_ty = tty->kind == OC_TY_PTR ? tty->as.ptr.elem : tty;
        if (struct_ty->kind == OC_TY_STRUCT) {
            const OcStructInfo *si = struct_ty->as.struct_info;
            const OcMethodInfo *m = oc_struct_find_method(si, mname);
            if (m != NULL) {
                const OcSymbol *inst_msym = oc_sema_expr_symbol(c->sema, callee);
                const OcType *fty = (inst_msym != NULL && inst_msym->type != NULL)
                    ? inst_msym->type : m->fn_type;
                OcStr eff_mname = (inst_msym != NULL && inst_msym->kind == OC_SYM_FN)
                    ? inst_msym->name : mname;

                size_t total = argc + 1u;
                OcValId *args = (OcValId *)malloc(total * sizeof(OcValId));
                OC_ASSERT(args != NULL);

                if (m->self_kind == OC_SELF_REF || m->self_kind == OC_SELF_MUT_REF) {
                    if (tty->kind == OC_TY_PTR) {
                        args[0] = lower_expr(c, callee->as.field.target);
                    } else {
                        args[0] = lower_lvalue_addr(c, callee->as.field.target, NULL);
                    }
                } else {
                    if (tty->kind == OC_TY_PTR) {
                        OcValId p = lower_expr(c, callee->as.field.target);
                        args[0] = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_LOAD, struct_ty, p);
                    } else {
                        args[0] = lower_expr(c, callee->as.field.target);
                    }
                }

                for (size_t i = 0; i < argc; i++) {
                    const OcType *pt = (fty != NULL && fty->kind == OC_TY_FN &&
                                        i < fty->as.fn_type.param_count)
                        ? fty->as.fn_type.params[i] : NULL;
                    args[i + 1u] = lower_expr_as(c, expr->as.call.args[i], pt);
                }
                OcStr qname = make_method_symbol_name(&c->ir->arena, si->module_prefix,
                                                      struct_mangled_name(si), eff_mname);
                OcValId r = emit_call_inst(c, qname, ret_ty, args, total);
                free(args);
                return r;
            }
        }
    }

    /* Direct named function call */
    const OcSymbol *csym = oc_sema_expr_symbol(c->sema, callee);
    const OcType *cty = expr_type(c, callee);
    OcValId *args = argc > 0 ? (OcValId *)malloc(argc * sizeof(OcValId)) : NULL;
    for (size_t i = 0; i < argc; i++) {
        args[i] = lower_call_arg(c, cty, i, expr->as.call.args[i]);
    }
    bool variadic = cty != NULL && cty->kind == OC_TY_FN && cty->as.fn_type.is_variadic;

    if (csym != NULL && csym->kind == OC_SYM_FN) {
        OcStr cname = (csym->is_extern || csym->is_export)
            ? csym->name
            : make_prefixed_symbol_name(&c->ir->arena, csym->module_prefix, csym->name);
        c->next_call_variadic = variadic;
        OcValId r = emit_call_inst(c, cname, ret_ty, args, argc);
        free(args);
        return r;
    }

    /* Indirect function pointer call */
    OcValId fn_val = lower_expr(c, callee);
    c->next_call_variadic = variadic;
    return emit_call_indirect(c, fn_val, ret_ty, args, argc);
}

static OcStr quote_str_for_ir(OcArena *arena, OcStr raw) {
    OcStrBuf sb;
    oc_strbuf_init(&sb);
    oc_strbuf_push_char(&sb, '"');
    for (size_t i = 0; i < raw.len; i++) {
        char ch = raw.data[i];
        if (ch == '\\') oc_strbuf_push_cstr(&sb, "\\\\");
        else if (ch == '"') oc_strbuf_push_cstr(&sb, "\\\"");
        else if (ch == '\n') oc_strbuf_push_cstr(&sb, "\\n");
        else if (ch == '\r') oc_strbuf_push_cstr(&sb, "\\r");
        else if (ch == '\t') oc_strbuf_push_cstr(&sb, "\\t");
        else if (ch == '\0') oc_strbuf_push_cstr(&sb, "\\0");
        else oc_strbuf_push_char(&sb, ch);
    }
    oc_strbuf_push_char(&sb, '"');
    char *copy = (char *)oc_arena_alloc(arena, sb.len + 1u);
    OC_ASSERT(copy != NULL);
    memcpy(copy, oc_strbuf_cstr(&sb), sb.len + 1u);
    OcStr res = oc_str_from_parts(copy, sb.len);
    oc_strbuf_free(&sb);
    return res;
}

/* Panics with `reason` (raw text): a terminator, so the code after it is unreachable */
static void emit_panic(OcLowerCtx *c, OcStr reason) {
    OcStr quoted = quote_str_for_ir(&c->ir->arena, reason);
    oc_ir_emit_panic(c->fn, c->cur_bb, oc_str_from_parts(quoted.data + 1, quoted.len - 2u));
}

/* Continues lowering in a fresh block nothing branches to (after a terminator that an
 * expression ended with), so later code never lands after a block's terminator */
static void start_dead_block(OcLowerCtx *c) {
    c->cur_bb = oc_ir_block_new(c->fn, OC_STR_LIT("dead"));
}

/* Branches to `merge_bb` passing `v`; an arm that ended in a noreturn expression (a panic,
 * which continues in an unreachable block) has no value and ends the block instead */
static void emit_br_merge_value(OcLowerCtx *c, OcBlockId merge_bb, OcValId v) {
    if (v == OC_VAL_INVALID) {
        oc_ir_emit_panic(c->fn, c->cur_bb, OC_STR_LIT(""));
        return;
    }
    oc_ir_emit_br(c->fn, c->cur_bb, merge_bb, &v, 1u);
}

static void emit_store_at(OcLowerCtx *c, OcValId addr, OcValId val, const OcType *ty) {
    OcIrInst st;
    memset(&st, 0, sizeof(st));
    st.op = OC_IR_STORE;
    st.result = OC_VAL_INVALID;
    st.type = ty;
    st.op0 = addr;
    st.op1 = val;
    st.slot = OC_SLOT_INVALID;
    st.br_true.target = OC_BLOCK_INVALID;
    st.br_false.target = OC_BLOCK_INVALID;
    oc_ir_block_append(c->fn, c->cur_bb, st);
}

static void store_struct_field(OcLowerCtx *c, OcValId base, uint32_t fidx, uint64_t foff,
                               const OcType *fty, OcValId fv) {
    const OcType *fpty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)fty, true);
    OcValId fa = oc_ir_val_new(c->fn, fpty, OC_VAL_INST, c->cur_bb, 0);
    OcIrInst fa_inst;
    memset(&fa_inst, 0, sizeof(fa_inst));
    fa_inst.op = OC_IR_FIELD_ADDR;
    fa_inst.result = fa;
    fa_inst.type = fpty;
    fa_inst.op0 = base;
    fa_inst.op1 = OC_VAL_INVALID;
    fa_inst.slot = OC_SLOT_INVALID;
    fa_inst.field_idx = fidx;
    fa_inst.imm_u64 = foff;
    fa_inst.br_true.target = OC_BLOCK_INVALID;
    fa_inst.br_false.target = OC_BLOCK_INVALID;
    oc_ir_block_append(c->fn, c->cur_bb, fa_inst);
    emit_store_at(c, fa, fv, fty);
}

/* Lowers `e` as the value of the construct `y` belongs to, storing it in its result slot */
static void store_yield(OcLowerCtx *c, const OcLowerYield *y, const OcExpr *e) {
    if (oc_ir_block_is_terminated(c->fn, c->cur_bb)) return;
    if (y->slot == OC_SLOT_INVALID) {
        lower_expr(c, e);
        return;
    }
    OcValId v = lower_expr_as(c, e, y->type);
    if (v != OC_VAL_INVALID && !oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
        oc_ir_emit_slot_store(c->fn, c->cur_bb, y->slot, v);
    }
}

static OcValId lower_expr(OcLowerCtx *c, const OcExpr *expr) {
    if (expr == NULL) return OC_VAL_INVALID;
    const OcType *ty = expr_type(c, expr);

    switch (expr->kind) {
        case OC_EXPR_GROUP:
            return lower_expr(c, expr->as.group.inner);

        case OC_EXPR_INT_LIT: {
            uint64_t val = 0;
            oc_parse_int_literal(expr->as.lit_text, &val);
            return oc_ir_emit_const_int(c->fn, c->cur_bb, ty, val);
        }

        case OC_EXPR_FLOAT_LIT: {
            /* Strip underscores before strtod */
            char buf[128];
            size_t k = 0;
            for (size_t i = 0; i < expr->as.lit_text.len && k + 1u < sizeof(buf); i++) {
                if (expr->as.lit_text.data[i] != '_') {
                    buf[k++] = expr->as.lit_text.data[i];
                }
            }
            buf[k] = '\0';
            double fv = strtod(buf, NULL);
            return oc_ir_emit_const_float(c->fn, c->cur_bb, ty, fv);
        }

        case OC_EXPR_CHAR_LIT: {
            uint32_t cp = 0;
            oc_parse_char_literal(expr->as.lit_text, &cp);
            return oc_ir_emit_const_int(c->fn, c->cur_bb, ty, (uint64_t)cp);
        }

        case OC_EXPR_STRING_LIT:
            return oc_ir_emit_const_str(c->fn, c->cur_bb, c->types->ty_str, expr->as.lit_text);

        case OC_EXPR_BOOL_LIT:
            return oc_ir_emit_const_bool(c->fn, c->cur_bb, c->types->ty_bool, expr->as.bool_val);

        case OC_EXPR_NULL_LIT:
            return oc_ir_emit_const_null(c->fn, c->cur_bb, ty);

        case OC_EXPR_SELF: {
            OcValId v = oc_ir_emit_slot_load(c->fn, c->cur_bb, c->cur_self_type, c->cur_self_slot);
            if (c->cur_self_is_ptr && ty->kind != OC_TY_PTR) {
                return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_LOAD, ty, v);
            }
            return v;
        }

        case OC_EXPR_IDENT: {
            const OcSymbol *csym = static_data_sym(c, expr);
            if (csym != NULL) {
                return load_static(c, csym);
            }
            const OcLowerVar *lv = lower_find_var(c, expr->as.ident.name);
            if (lv != NULL) {
                OcValId loaded = oc_ir_emit_slot_load(c->fn, c->cur_bb, lv->type, lv->slot);
                /* If flow-sensitive narrowing unwrapped ?T -> T, emit explicit null_check + unwrap! */
                if (lv->type->kind == OC_TY_OPTIONAL && !oc_type_eq(lv->type, ty) &&
                    oc_type_eq(lv->type->as.optional.inner, ty)) {
                    oc_ir_emit_null_check(c->fn, c->cur_bb, loaded);
                    return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_OPT_UNWRAP, ty, loaded);
                }
                return loaded;
            }
            const OcSymbol *sym = oc_sema_expr_symbol(c->sema, expr);
            if (sym != NULL) {
                if (sym->kind == OC_SYM_CONST && sym->const_val.kind == OC_CONST_INT) {
                    uint64_t v = sym->const_val.is_negative
                        ? (uint64_t)(-(int64_t)sym->const_val.u64_val)
                        : sym->const_val.u64_val;
                    return oc_ir_emit_const_int(c->fn, c->cur_bb, ty, v);
                }
                if (sym->kind == OC_SYM_CONST && sym->const_val.kind == OC_CONST_BOOL) {
                    return oc_ir_emit_const_bool(c->fn, c->cur_bb, c->types->ty_bool, sym->const_val.bool_val);
                }
                if (sym->kind == OC_SYM_CONST && sym->const_val.kind == OC_CONST_STR) {
                    return oc_ir_emit_const_str(c->fn, c->cur_bb, c->types->ty_str,
                                                quote_str_for_ir(&c->ir->arena, sym->const_val.str_val));
                }
                if (sym->kind == OC_SYM_FN) {
                    OcStr cname = (sym->is_extern || sym->is_export)
                        ? sym->name
                        : make_prefixed_symbol_name(&c->ir->arena, sym->module_prefix, sym->name);
                    return oc_ir_emit_const_fn(c->fn, c->cur_bb, ty, cname);
                }
            }
            return emit_zero_value(c, ty);
        }

        case OC_EXPR_UNARY: {
            OcUnaryOp op = expr->as.unary.op;
            if (op == OC_UNARY_NEG && expr->as.unary.operand != NULL &&
                expr->as.unary.operand->kind == OC_EXPR_INT_LIT) {
                uint64_t mag = 0;
                oc_parse_int_literal(expr->as.unary.operand->as.lit_text, &mag);
                uint64_t neg_bits = (uint64_t)(0u - mag);
                return oc_ir_emit_const_int(c->fn, c->cur_bb, ty, neg_bits);
            }
            if (op == OC_UNARY_ADDR || op == OC_UNARY_ADDR_MUT) {
                OcValId addr = lower_lvalue_addr(c, expr->as.unary.operand, NULL);
                return emit_cast_if_needed(c, addr, ty);
            }
            if (op == OC_UNARY_TRY) {
                OcValId eu = lower_expr(c, expr->as.unary.operand);
                OcValId is_err = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_ERR_IS_ERR,
                                                  c->types->ty_bool, eu);
                OcBlockId err_bb = oc_ir_block_new(c->fn, OC_STR_LIT("try.err"));
                OcBlockId ok_bb = oc_ir_block_new(c->fn, OC_STR_LIT("try.ok"));
                oc_ir_emit_br_cond(c->fn, c->cur_bb, is_err, err_bb, NULL, 0, ok_bb, NULL, 0);

                c->cur_bb = err_bb;
                emit_defers_down_to(c, 1u, true);
                if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                    const OcType *eu_ty = c->fn->values[eu].type;
                    if (oc_type_eq(eu_ty, c->fn->ret_type)) {
                        oc_ir_emit_ret(c->fn, c->cur_bb, eu);
                    } else {
                        const OcType *err_ty = (eu_ty->kind == OC_TY_ERROR_UNION &&
                                                eu_ty->as.error_union.err_type != NULL)
                            ? eu_ty->as.error_union.err_type
                            : c->types->ty_any_error;
                        OcValId err_val = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_ERR_UNWRAP_ERR,
                                                           err_ty, eu);
                        OcValId ret_eu = emit_cast_if_needed(c, err_val, c->fn->ret_type);
                        oc_ir_emit_ret(c->fn, c->cur_bb, ret_eu);
                    }
                }

                c->cur_bb = ok_bb;
                if (ty->kind == OC_TY_VOID) {
                    return OC_VAL_INVALID;
                }
                return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_ERR_UNWRAP_OK, ty, eu);
            }
            OcValId operand = lower_expr(c, expr->as.unary.operand);
            if (op == OC_UNARY_POS) return operand;
            OcIrOp irop = (op == OC_UNARY_NEG) ? OC_IR_NEG
                        : (op == OC_UNARY_BIT_NOT) ? OC_IR_BIT_NOT
                        : OC_IR_LOG_NOT;
            return oc_ir_emit_unary(c->fn, c->cur_bb, irop, ty, operand);
        }

        case OC_EXPR_BINARY: {
            OcBinaryOp op = expr->as.binary.op;
            if (op == OC_BIN_LOG_AND || op == OC_BIN_LOG_OR) {
                return lower_short_circuit(c, expr);
            }
            const OcOpCall *opc = oc_sema_op_call(c->sema, expr);
            if (opc != NULL) {
                return lower_op_call(c, expr, opc);
            }

            /* Optional == null / != null -> opt.is_some (clean for Value-Range / Null-Check elision!) */
            if (op == OC_BIN_EQ || op == OC_BIN_NEQ) {
                const OcExpr *le = expr->as.binary.lhs;
                const OcExpr *re = expr->as.binary.rhs;
                while (le != NULL && le->kind == OC_EXPR_GROUP) le = le->as.group.inner;
                while (re != NULL && re->kind == OC_EXPR_GROUP) re = re->as.group.inner;

                const OcExpr *opt_side = NULL;
                if (le != NULL && re != NULL && re->kind == OC_EXPR_NULL_LIT &&
                    expr_type(c, le)->kind == OC_TY_OPTIONAL) {
                    opt_side = le;
                } else if (le != NULL && re != NULL && le->kind == OC_EXPR_NULL_LIT &&
                           expr_type(c, re)->kind == OC_TY_OPTIONAL) {
                    opt_side = re;
                }
                if (opt_side != NULL) {
                    OcValId ov = lower_expr(c, opt_side);
                    OcValId is_some = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_OPT_IS_SOME,
                                                       c->types->ty_bool, ov);
                    if (op == OC_BIN_EQ) {
                        return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_LOG_NOT,
                                                c->types->ty_bool, is_some);
                    }
                    return is_some;
                }
            }

            const OcType *lt = expr_type(c, expr->as.binary.lhs);
            const OcType *rt = expr_type(c, expr->as.binary.rhs);

            /* Raw pointer arithmetic */
            if ((op == OC_BIN_ADD || op == OC_BIN_SUB) && lt->kind == OC_TY_MANY_PTR) {
                OcValId p = lower_expr(c, expr->as.binary.lhs);
                OcValId off = lower_expr(c, expr->as.binary.rhs);
                if (op == OC_BIN_SUB) {
                    off = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_NEG, c->fn->values[off].type, off);
                }
                return oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_PTR_ADD, ty, p, off);
            }

            OcValId lv = lower_expr(c, expr->as.binary.lhs);
            OcValId rv = lower_expr(c, expr->as.binary.rhs);

            /* Ensure matching operand types for comparisons / shifts if untyped literal defaulted differently */
            if (op >= OC_BIN_EQ && op <= OC_BIN_GE) {
                if (!oc_type_eq(c->fn->values[lv].type, c->fn->values[rv].type)) {
                    if (lt->kind == OC_TY_OPTIONAL) {
                        rv = emit_cast_if_needed(c, rv, lt);
                    } else if (rt->kind == OC_TY_OPTIONAL) {
                        lv = emit_cast_if_needed(c, lv, rt);
                    } else {
                        rv = emit_cast_if_needed(c, rv, c->fn->values[lv].type);
                    }
                }
            } else if (op != OC_BIN_SHL && op != OC_BIN_SHR) {
                lv = emit_cast_if_needed(c, lv, ty);
                rv = emit_cast_if_needed(c, rv, ty);
            }

            /* Integer division / modulo safety check */
            if ((op == OC_BIN_DIV || op == OC_BIN_MOD) && oc_type_is_int(ty)) {
                oc_ir_emit_div_zero_check(c->fn, c->cur_bb, rv);
            }

            if (op >= OC_BIN_EQ && op <= OC_BIN_GE) {
                return emit_compare(c, binop_to_ir(op), lv, rv);
            }
            return oc_ir_emit_binary(c->fn, c->cur_bb, binop_to_ir(op), ty, lv, rv);
        }

        case OC_EXPR_CAST: {
            OcValId src = lower_expr(c, expr->as.cast_expr.expr);
            return emit_cast_if_needed(c, src, ty);
        }

        case OC_EXPR_CALL:
            return lower_call_expr(c, expr);

        case OC_EXPR_FIELD: {
            const OcSymbol *tsym = oc_sema_expr_symbol(c->sema, expr->as.field.target);
            const OcType *tty = expr_type(c, expr->as.field.target);
            OcStr fname = expr->as.field.field.name;

            if (tsym != NULL && tsym->kind == OC_SYM_IMPORT) {
                const OcSymbol *msym = oc_sema_expr_symbol(c->sema, expr);
                const OcSymbol *csym = static_data_sym(c, expr);
                if (csym != NULL) {
                    return load_static(c, csym);
                }
                if (msym != NULL) {
                    if (msym->kind == OC_SYM_CONST && msym->const_val.kind == OC_CONST_INT) {
                        uint64_t v = msym->const_val.is_negative
                            ? (uint64_t)(-(int64_t)msym->const_val.u64_val)
                            : msym->const_val.u64_val;
                        return oc_ir_emit_const_int(c->fn, c->cur_bb, ty, v);
                    }
                    if (msym->kind == OC_SYM_CONST && msym->const_val.kind == OC_CONST_BOOL) {
                        return oc_ir_emit_const_bool(c->fn, c->cur_bb, c->types->ty_bool, msym->const_val.bool_val);
                    }
                    if (msym->kind == OC_SYM_CONST && msym->const_val.kind == OC_CONST_STR) {
                        return oc_ir_emit_const_str(c->fn, c->cur_bb, c->types->ty_str,
                                                    quote_str_for_ir(&c->ir->arena, msym->const_val.str_val));
                    }
                    if (msym->kind == OC_SYM_FN) {
                        OcStr cname = (msym->is_extern || msym->is_export)
                            ? msym->name
                            : make_prefixed_symbol_name(&c->ir->arena, msym->module_prefix, msym->name);
                        return oc_ir_emit_const_fn(c->fn, c->cur_bb, ty, cname);
                    }
                }
                return emit_zero_value(c, ty);
            }

            if (tsym != NULL && tsym->kind == OC_SYM_TYPE) {
                if (tty->kind == OC_TY_ENUM) {
                    const OcEnumVariantInfo *v = oc_enum_find_variant(tty->as.enum_info, fname);
                    OcValId res = oc_ir_val_new(c->fn, tty, OC_VAL_INST, c->cur_bb, 0);
                    OcIrInst inst;
                    memset(&inst, 0, sizeof(inst));
                    inst.op = OC_IR_ENUM_MAKE;
                    inst.result = res;
                    inst.type = tty;
                    inst.op0 = OC_VAL_INVALID;
                    inst.op1 = OC_VAL_INVALID;
                    inst.slot = OC_SLOT_INVALID;
                    inst.field_idx = v != NULL ? v->tag_value : 0u;
                    inst.br_true.target = OC_BLOCK_INVALID;
                    inst.br_false.target = OC_BLOCK_INVALID;
                    oc_ir_block_append(c->fn, c->cur_bb, inst);
                    return res;
                }
                if (tty->kind == OC_TY_ERROR_SET) {
                    return emit_error_value(c, tty, fname);
                }
            }

            if (tty->kind == OC_TY_SLICE || tty->kind == OC_TY_STR) {
                OcValId sv = lower_expr(c, expr->as.field.target);
                if (oc_str_eq_cstr(fname, "len")) {
                    return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_SLICE_LEN, c->types->ty_usize, sv);
                }
                return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_SLICE_PTR, ty, sv);
            }

            if (tty->kind == OC_TY_ARRAY && oc_str_eq_cstr(fname, "len")) {
                return oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, tty->as.array.len);
            }

            OcValId faddr = lower_lvalue_addr(c, expr, NULL);
            return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_LOAD, ty, faddr);
        }

        case OC_EXPR_GENERIC_INST: {
            const OcSymbol *sym = oc_sema_expr_symbol(c->sema, expr);
            if (sym != NULL && sym->kind == OC_SYM_FN) {
                OcStr cname = (sym->is_extern || sym->is_export)
                    ? sym->name
                    : make_prefixed_symbol_name(&c->ir->arena, sym->module_prefix, sym->name);
                return oc_ir_emit_const_fn(c->fn, c->cur_bb, ty, cname);
            }
            return emit_zero_value(c, ty);
        }

        case OC_EXPR_INDEX: {
            const OcSymbol *inst_sym = oc_sema_expr_symbol(c->sema, expr);
            if (inst_sym != NULL && inst_sym->kind == OC_SYM_FN) {
                OcStr cname = inst_sym->is_extern
                    ? inst_sym->name
                    : make_prefixed_symbol_name(&c->ir->arena, inst_sym->module_prefix, inst_sym->name);
                return oc_ir_emit_const_fn(c->fn, c->cur_bb, ty, cname);
            }
            const OcType *tty = expr_type(c, expr->as.index.target);
            /* Range slicing: target[start..end] */
            if (expr->as.index.index != NULL && expr->as.index.index->kind == OC_EXPR_RANGE) {
                const OcExpr *rng = expr->as.index.index;
                OcValId start_v = rng->as.range.start != NULL
                    ? lower_expr_as(c, rng->as.range.start, c->types->ty_usize)
                    : oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, 0u);
                OcValId end_v = rng->as.range.end != NULL /* `a[i..]`: the length, once known */
                    ? lower_expr_as(c, rng->as.range.end, c->types->ty_usize)
                    : OC_VAL_INVALID;
                OcValId base_ptr = OC_VAL_INVALID;
                const OcType *elem_ty = c->types->ty_u8;
                bool is_mut = false;

                if (tty->kind == OC_TY_MANY_PTR) {
                    base_ptr = lower_expr(c, expr->as.index.target);
                    elem_ty = tty->as.ptr.elem;
                    is_mut = tty->as.ptr.is_mut;
                } else if (tty->kind == OC_TY_SLICE || tty->kind == OC_TY_STR) {
                    OcValId sv = lower_expr(c, expr->as.index.target);
                    elem_ty = tty->kind == OC_TY_SLICE ? tty->as.ptr.elem : c->types->ty_u8;
                    is_mut = tty->kind == OC_TY_SLICE ? tty->as.ptr.is_mut : false;
                    OcValId slen = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_SLICE_LEN, c->types->ty_usize, sv);
                    if (end_v == OC_VAL_INVALID) end_v = slen;
                    OcValId one = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, 1u);
                    OcValId slen_plus1 = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_ADD, c->types->ty_usize, slen, one);
                    oc_ir_emit_bounds_check(c->fn, c->cur_bb, end_v, slen_plus1);
                    oc_ir_emit_bounds_check(c->fn, c->cur_bb, start_v,
                                            oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_ADD, c->types->ty_usize, end_v, one));
                    const OcType *mpty = oc_type_many_ptr((OcTypeTable *)c->types, (OcType *)elem_ty, is_mut);
                    base_ptr = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_SLICE_PTR, mpty, sv);
                } else if (tty->kind == OC_TY_ARRAY) {
                    elem_ty = tty->as.array.elem;
                    is_mut = (ty->kind == OC_TY_SLICE) ? ty->as.ptr.is_mut : false;
                    base_ptr = lower_lvalue_addr(c, expr->as.index.target, NULL);
                    if (end_v == OC_VAL_INVALID) {
                        end_v = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, tty->as.array.len);
                    }
                    OcValId alen_plus1 = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize,
                                                              tty->as.array.len + 1u);
                    oc_ir_emit_bounds_check(c->fn, c->cur_bb, end_v, alen_plus1);
                }

                const OcType *mpty = oc_type_many_ptr((OcTypeTable *)c->types, (OcType *)elem_ty, is_mut);
                OcValId sub_ptr = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_INDEX_ADDR, mpty, base_ptr, start_v);
                OcValId sub_len = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_SUB, c->types->ty_usize, end_v, start_v);
                return oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_SLICE_MAKE, ty, sub_ptr, sub_len);
            }

            if (tty->kind == OC_TY_STR) {
                OcValId sv = lower_expr(c, expr->as.index.target);
                OcValId idx = lower_expr(c, expr->as.index.index);
                OcValId len = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_SLICE_LEN, c->types->ty_usize, sv);
                oc_ir_emit_bounds_check(c->fn, c->cur_bb, idx, len);
                const OcType *u8p = oc_type_many_ptr((OcTypeTable *)c->types, (OcType *)c->types->ty_u8, false);
                OcValId ptr = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_SLICE_PTR, u8p, sv);
                const OcType *ep = oc_type_ptr((OcTypeTable *)c->types, (OcType *)c->types->ty_u8, false);
                OcValId eaddr = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_INDEX_ADDR, ep, ptr, idx);
                return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_LOAD, c->types->ty_u8, eaddr);
            }
            OcValId addr = lower_lvalue_addr(c, expr, NULL);
            return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_LOAD, ty, addr);
        }

        case OC_EXPR_DEREF: {
            OcValId ptr = lower_expr(c, expr->as.deref.target);
            return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_LOAD, ty, ptr);
        }

        case OC_EXPR_ARRAY_LIT: {
            if (ty->kind == OC_TY_SLICE) {
                /* `[]` as a slice: length 0, so the pointer is never read */
                const OcType *many_ty = oc_type_many_ptr((OcTypeTable *)c->types,
                                                         ty->as.ptr.elem, ty->as.ptr.is_mut);
                OcValId zero = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, 0u);
                OcValId ptr = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, many_ty, zero);
                OcValId len = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, 0u);
                return oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_SLICE_MAKE, ty, ptr, len);
            }
            OcSlotId tmp = oc_ir_slot_new(c->fn, OC_STR_LIT(".arr"), ty);
            const OcType *et = ty->kind == OC_TY_ARRAY ? ty->as.array.elem : c->types->ty_i32;
            const OcType *base_pty = oc_type_many_ptr((OcTypeTable *)c->types, (OcType *)et, true);
            const OcType *elem_pty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)et, true);
            OcValId base = oc_ir_emit_slot_addr(c->fn, c->cur_bb, base_pty, tmp);
            for (size_t i = 0; i < expr->as.array_lit.elem_count; i++) {
                OcValId ev = lower_expr_as(c, expr->as.array_lit.elems[i], et);
                OcValId idx = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, (uint64_t)i);
                OcValId ea = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_INDEX_ADDR, elem_pty, base, idx);
                OcIrInst st;
                memset(&st, 0, sizeof(st));
                st.op = OC_IR_STORE;
                st.result = OC_VAL_INVALID;
                st.type = et;
                st.op0 = ea;
                st.op1 = ev;
                st.slot = OC_SLOT_INVALID;
                st.br_true.target = OC_BLOCK_INVALID;
                st.br_false.target = OC_BLOCK_INVALID;
                oc_ir_block_append(c->fn, c->cur_bb, st);
            }
            return oc_ir_emit_slot_load(c->fn, c->cur_bb, ty, tmp);
        }

        case OC_EXPR_TUPLE: {
            OcSlotId tmp = oc_ir_slot_new(c->fn, OC_STR_LIT(".tuple"), ty);
            const OcType *tpty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)ty, true);
            OcValId base = oc_ir_emit_slot_addr(c->fn, c->cur_bb, tpty, tmp);
            const OcStructInfo *si = ty->kind == OC_TY_STRUCT ? ty->as.struct_info : NULL;
            for (size_t i = 0; si != NULL && i < expr->as.array_lit.elem_count && i < si->field_count; i++) {
                const OcType *fty = si->fields[i].type;
                OcValId fv = lower_expr_as(c, expr->as.array_lit.elems[i], fty);
                if (oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                    start_dead_block(c);
                    return OC_VAL_INVALID;
                }
                store_struct_field(c, base, (uint32_t)i, si->fields[i].offset, fty, fv);
            }
            return oc_ir_emit_slot_load(c->fn, c->cur_bb, ty, tmp);
        }

        case OC_EXPR_STRUCT_LIT: {
            OcSlotId tmp = oc_ir_slot_new(c->fn, OC_STR_LIT(".struct"), ty);
            const OcType *spty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)ty, true);
            OcValId base = oc_ir_emit_slot_addr(c->fn, c->cur_bb, spty, tmp);
            const OcStructInfo *si = ty->kind == OC_TY_STRUCT ? ty->as.struct_info : NULL;

            for (size_t i = 0; i < expr->as.struct_lit.field_count; i++) {
                const OcFieldInit *fi = &expr->as.struct_lit.fields[i];
                uint32_t fidx = (uint32_t)i;
                uint64_t foff = 0;
                const OcType *fty = NULL;
                if (si != NULL) {
                    for (size_t f = 0; f < si->field_count; f++) {
                        if (oc_str_eq(si->fields[f].name, fi->name.name)) {
                            fidx = (uint32_t)f;
                            foff = si->fields[f].offset;
                            fty = si->fields[f].type;
                            break;
                        }
                    }
                }
                OcValId fv = lower_expr_as(c, fi->value, fty);
                if (fty == NULL && fv != OC_VAL_INVALID) fty = c->fn->values[fv].type;
                store_struct_field(c, base, fidx, foff, fty, fv);
            }
            /* Omitted fields take their defaults: constants, so the function's locals are hidden.
             * A union literal sets just its one field. */
            for (size_t f = 0; si != NULL && !si->is_union && f < si->field_count; f++) {
                if (si->fields[f].default_value == NULL) continue;
                bool given = false;
                for (size_t i = 0; i < expr->as.struct_lit.field_count && !given; i++) {
                    given = oc_str_eq(expr->as.struct_lit.fields[i].name.name, si->fields[f].name);
                }
                if (given) continue;
                size_t saved_vars = c->var_count;
                c->var_count = 0;
                OcValId dv = lower_expr_as(c, si->fields[f].default_value, si->fields[f].type);
                c->var_count = saved_vars;
                store_struct_field(c, base, (uint32_t)f, si->fields[f].offset, si->fields[f].type, dv);
            }
            return oc_ir_emit_slot_load(c->fn, c->cur_bb, ty, tmp);
        }

        case OC_EXPR_ORELSE: {
            OcValId opt = lower_expr(c, expr->as.orelse_expr.lhs);
            OcValId is_some = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_OPT_IS_SOME,
                                               c->types->ty_bool, opt);
            OcBlockId some_bb = oc_ir_block_new(c->fn, OC_STR_LIT("orelse.some"));
            OcBlockId none_bb = oc_ir_block_new(c->fn, OC_STR_LIT("orelse.none"));
            OcBlockId merge_bb = oc_ir_block_new(c->fn, OC_STR_LIT("orelse.end"));
            OcValId res = oc_ir_block_add_param(c->fn, merge_bb, ty);

            oc_ir_emit_br_cond(c->fn, c->cur_bb, is_some, some_bb, NULL, 0, none_bb, NULL, 0);

            c->cur_bb = some_bb;
            OcValId unwrapped = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_OPT_UNWRAP, ty, opt);
            emit_br_merge_value(c, merge_bb, unwrapped);

            c->cur_bb = none_bb;
            OcValId fb = lower_expr_as(c, expr->as.orelse_expr.fallback, ty);
            if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                emit_br_merge_value(c, merge_bb, fb);
            }

            c->cur_bb = merge_bb;
            return res;
        }

        case OC_EXPR_CATCH: {
            OcValId eu = lower_expr(c, expr->as.catch_expr.lhs);
            const OcType *eu_ty = c->fn->values[eu].type;
            const OcType *err_ty = (eu_ty->kind == OC_TY_ERROR_UNION && eu_ty->as.error_union.err_type != NULL)
                ? eu_ty->as.error_union.err_type
                : c->types->ty_any_error;
            OcValId is_err = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_ERR_IS_ERR,
                                              c->types->ty_bool, eu);
            OcBlockId err_bb = oc_ir_block_new(c->fn, OC_STR_LIT("catch.err"));
            OcBlockId ok_bb = oc_ir_block_new(c->fn, OC_STR_LIT("catch.ok"));
            OcBlockId merge_bb = oc_ir_block_new(c->fn, OC_STR_LIT("catch.end"));
            bool has_val = (ty->kind != OC_TY_VOID);
            OcValId res = has_val ? oc_ir_block_add_param(c->fn, merge_bb, ty) : OC_VAL_INVALID;

            oc_ir_emit_br_cond(c->fn, c->cur_bb, is_err, err_bb, NULL, 0, ok_bb, NULL, 0);

            c->cur_bb = ok_bb;
            if (has_val) {
                OcValId okv = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_ERR_UNWRAP_OK, ty, eu);
                emit_br_merge_value(c, merge_bb, okv);
            } else {
                oc_ir_emit_br(c->fn, c->cur_bb, merge_bb, NULL, 0);
            }

            c->cur_bb = err_bb;
            c->scope_depth++;
            if (expr->as.catch_expr.has_binding &&
                !oc_str_eq_cstr(expr->as.catch_expr.err_binding.name, "_")) {
                OcValId ev = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_ERR_UNWRAP_ERR, err_ty, eu);
                OcSlotId es = oc_ir_slot_new(c->fn, expr->as.catch_expr.err_binding.name, err_ty);
                oc_ir_emit_slot_store(c->fn, c->cur_bb, es, ev);
                lower_push_var(c, expr->as.catch_expr.err_binding.name, es, err_ty);
            }
            if (expr->as.catch_expr.handler_block != NULL) {
                OcLowerYield hy = { OC_SLOT_INVALID, ty };
                if (has_val) hy.slot = oc_ir_slot_new(c->fn, OC_STR_LIT(".catch"), ty);
                lower_block_body_y(c, expr->as.catch_expr.handler_block, has_val ? &hy : NULL);
                pop_scope(c, true);
                if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                    if (has_val) {
                        OcValId hv = oc_ir_emit_slot_load(c->fn, c->cur_bb, ty, hy.slot);
                        emit_br_merge_value(c, merge_bb, hv);
                    } else {
                        oc_ir_emit_br(c->fn, c->cur_bb, merge_bb, NULL, 0);
                    }
                }
            } else if (expr->as.catch_expr.handler_expr != NULL) {
                OcValId hv = lower_expr_as(c, expr->as.catch_expr.handler_expr, ty);
                pop_scope(c, true);
                if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                    if (has_val) {
                        emit_br_merge_value(c, merge_bb, hv);
                    } else {
                        oc_ir_emit_br(c->fn, c->cur_bb, merge_bb, NULL, 0);
                    }
                }
            } else {
                pop_scope(c, true);
            }

            c->cur_bb = merge_bb;
            return res;
        }

        case OC_EXPR_COMPTIME:
        case OC_EXPR_BUILTIN: {
            if (expr->kind == OC_EXPR_BUILTIN && oc_sema_is_runtime_builtin(expr->as.builtin.name.name)) {
                return lower_runtime_builtin(c, expr, ty);
            }
            if (expr->kind == OC_EXPR_BUILTIN && oc_str_eq_cstr(expr->as.builtin.name.name, "panic")) {
                OcStr msg = { NULL, 0u };
                if (expr->as.builtin.arg_count == 1u &&
                    !oc_sema_expr_const_str(c->sema, expr->as.builtin.args[0], &msg)) {
                    OcValId mv = lower_expr_as(c, expr->as.builtin.args[0], c->types->ty_str);
                    if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                        oc_ir_emit_panic_value(c->fn, c->cur_bb, mv);
                    }
                    start_dead_block(c);
                    return OC_VAL_INVALID;
                }
                emit_panic(c, msg);
                start_dead_block(c);
                return OC_VAL_INVALID;
            }
            if (ty->kind == OC_TY_STR) {
                OcStr sv = { NULL, 0u };
                oc_sema_expr_const_str(c->sema, expr, &sv);
                return oc_ir_emit_const_str(c->fn, c->cur_bb, c->types->ty_str,
                                            quote_str_for_ir(&c->ir->arena, sv));
            }
            uint64_t val = 0;
            oc_sema_expr_const_u64(c->sema, expr, &val);
            if (ty->kind == OC_TY_BOOL) {
                return oc_ir_emit_const_bool(c->fn, c->cur_bb, c->types->ty_bool, val != 0u);
            }
            return oc_ir_emit_const_int(c->fn, c->cur_bb, ty, val);
        }

        case OC_EXPR_SIZEOF:
        case OC_EXPR_ALIGNOF: {
            uint64_t val = 0;
            oc_sema_expr_const_u64(c->sema, expr, &val);
            return oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, val);
        }

        case OC_EXPR_RANGE:
            return OC_VAL_INVALID;

        case OC_EXPR_STMT: {
            OcLowerYield y = { OC_SLOT_INVALID, ty };
            bool has_val = ty->kind != OC_TY_VOID && ty->kind != OC_TY_NORETURN;
            if (has_val) y.slot = oc_ir_slot_new(c->fn, OC_STR_LIT(".val"), ty);
            lower_stmt_y(c, expr->as.stmt_expr.stmt, &y);
            if (oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                start_dead_block(c);
                return OC_VAL_INVALID;
            }
            return has_val ? oc_ir_emit_slot_load(c->fn, c->cur_bb, ty, y.slot) : OC_VAL_INVALID;
        }

        case OC_EXPR_UNREACHABLE:
            oc_ir_emit_unreachable(c->fn, c->cur_bb);
            start_dead_block(c);
            return OC_VAL_INVALID;

        case OC_EXPR_ARRAY_REPEAT: {
            const OcType *et = ty->kind == OC_TY_ARRAY ? ty->as.array.elem : c->types->ty_i32;
            uint64_t n = ty->kind == OC_TY_ARRAY ? ty->as.array.len : 0u;
            OcSlotId tmp = oc_ir_slot_new(c->fn, OC_STR_LIT(".arr"), ty);
            OcValId ev = lower_expr_as(c, expr->as.array_repeat.value, et);
            if (n == 0u || ev == OC_VAL_INVALID || oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                return oc_ir_emit_slot_load(c->fn, c->cur_bb, ty, tmp);
            }
            const OcType *base_pty = oc_type_many_ptr((OcTypeTable *)c->types, (OcType *)et, true);
            const OcType *elem_pty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)et, true);
            OcValId base = oc_ir_emit_slot_addr(c->fn, c->cur_bb, base_pty, tmp);
            if (n <= 8u) {
                for (uint64_t i = 0; i < n; i++) {
                    OcValId idx = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, i);
                    OcValId ea = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_INDEX_ADDR, elem_pty, base, idx);
                    emit_store_at(c, ea, ev, et);
                }
                return oc_ir_emit_slot_load(c->fn, c->cur_bb, ty, tmp);
            }
            /* for i in 0..n { arr[i] = value } */
            OcSlotId i_slot = oc_ir_slot_new(c->fn, OC_STR_LIT(".rep_i"), c->types->ty_usize);
            oc_ir_emit_slot_store(c->fn, c->cur_bb, i_slot,
                                  oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, 0u));
            OcValId n_v = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, n);
            OcValId one = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, 1u);
            OcBlockId cond_bb = oc_ir_block_new(c->fn, OC_STR_LIT("rep.cond"));
            OcBlockId body_bb = oc_ir_block_new(c->fn, OC_STR_LIT("rep.body"));
            OcBlockId exit_bb = oc_ir_block_new(c->fn, OC_STR_LIT("rep.exit"));
            oc_ir_emit_br(c->fn, c->cur_bb, cond_bb, NULL, 0);
            c->cur_bb = cond_bb;
            OcValId cur_i = oc_ir_emit_slot_load(c->fn, c->cur_bb, c->types->ty_usize, i_slot);
            OcValId more = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_CMP_LT, c->types->ty_bool, cur_i, n_v);
            oc_ir_emit_br_cond(c->fn, c->cur_bb, more, body_bb, NULL, 0, exit_bb, NULL, 0);
            c->cur_bb = body_bb;
            OcValId ea = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_INDEX_ADDR, elem_pty, base, cur_i);
            emit_store_at(c, ea, ev, et);
            OcValId next_i = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_WRAP_ADD, c->types->ty_usize, cur_i, one);
            oc_ir_emit_slot_store(c->fn, c->cur_bb, i_slot, next_i);
            oc_ir_emit_br(c->fn, c->cur_bb, cond_bb, NULL, 0);
            c->cur_bb = exit_bb;
            return oc_ir_emit_slot_load(c->fn, c->cur_bb, ty, tmp);
        }
    }

    return OC_VAL_INVALID;
}

/* --- Statement Lowering --- */

static OcIrOp assign_op_to_ir(OcAssignOp op) {
    switch (op) {
        case OC_ASSIGN_ADD:     return OC_IR_ADD;
        case OC_ASSIGN_SUB:     return OC_IR_SUB;
        case OC_ASSIGN_MUL:     return OC_IR_MUL;
        case OC_ASSIGN_DIV:     return OC_IR_DIV;
        case OC_ASSIGN_MOD:     return OC_IR_MOD;
        case OC_ASSIGN_BIT_AND: return OC_IR_BIT_AND;
        case OC_ASSIGN_BIT_OR:  return OC_IR_BIT_OR;
        case OC_ASSIGN_BIT_XOR: return OC_IR_BIT_XOR;
        case OC_ASSIGN_SHL:     return OC_IR_SHL;
        case OC_ASSIGN_SHR:     return OC_IR_SHR;
        default:                return OC_IR_ADD;
    }
}

/* With `y`, the block's last statement gives the value of the construct `y` belongs to */
static void lower_block_body_y(OcLowerCtx *c, const OcStmt *blk, const OcLowerYield *y) {
    if (blk == NULL || blk->kind != OC_STMT_BLOCK) return;
    size_t n = blk->as.block.stmt_count;
    for (size_t i = 0; i < n; i++) {
        if (oc_ir_block_is_terminated(c->fn, c->cur_bb)) break;
        lower_stmt_y(c, blk->as.block.stmts[i], i + 1u == n ? y : NULL);
    }
}

static void lower_block_body(OcLowerCtx *c, const OcStmt *blk) {
    lower_block_body_y(c, blk, NULL);
}

/* `for x in it` over an `Iterator[T]`: call `it.next()` until it returns null */
static void lower_for_iterator(OcLowerCtx *c, const OcStmt *stmt, const OcForIter *fit) {
    const OcExpr *iterable = stmt->as.for_stmt.iterable;
    OcIdent iv = stmt->as.for_stmt.iter_var;
    bool bind_iv = !oc_str_eq_cstr(iv.name, "_");
    OcIdent ix = stmt->as.for_stmt.index_var;
    bool bind_ix = stmt->as.for_stmt.has_index && !oc_str_eq_cstr(ix.name, "_");
    const OcType *opt_ty = fit->item_type;
    const OcType *elem_ty = opt_ty->as.optional.inner;

    /* The iterator is evaluated once; the loop works on its address */
    OcValId it_ptr = lower_receiver_arg(c, iterable, fit->iter_type, fit->next.self_kind,
                                        fit->next.self_type);
    OcSlotId count_slot = OC_SLOT_INVALID;
    if (bind_ix) {
        count_slot = oc_ir_slot_new(c->fn, ix.name, c->types->ty_usize);
        oc_ir_emit_slot_store(c->fn, c->cur_bb, count_slot,
                              oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, 0u));
    }

    OcBlockId cond_bb = oc_ir_block_new(c->fn, OC_STR_LIT("for.next"));
    OcBlockId body_bb = oc_ir_block_new(c->fn, OC_STR_LIT("for.body"));
    OcBlockId step_bb = oc_ir_block_new(c->fn, OC_STR_LIT("for.step"));
    OcBlockId exit_bb = oc_ir_block_new(c->fn, OC_STR_LIT("for.exit"));
    oc_ir_emit_br(c->fn, c->cur_bb, cond_bb, NULL, 0);

    c->cur_bb = cond_bb;
    OcValId opt = emit_call_inst(c, fit->next.symbol, opt_ty, &it_ptr, 1u);
    OcValId is_some = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_OPT_IS_SOME, c->types->ty_bool, opt);
    oc_ir_emit_br_cond(c->fn, c->cur_bb, is_some, body_bb, NULL, 0, exit_bb, NULL, 0);

    c->cur_bb = body_bb;
    c->scope_depth++;
    if (bind_ix) {
        lower_push_var(c, ix.name, count_slot, c->types->ty_usize);
    }
    if (bind_iv) {
        OcValId elem = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_OPT_UNWRAP, elem_ty, opt);
        OcSlotId elem_slot = oc_ir_slot_new(c->fn, iv.name, elem_ty);
        oc_ir_emit_slot_store(c->fn, c->cur_bb, elem_slot, elem);
        lower_push_var(c, iv.name, elem_slot, elem_ty);
    }
    lower_push_loop(c, exit_bb, step_bb, stmt->label.name, NULL);
    lower_block_body(c, stmt->as.for_stmt.body);
    lower_pop_loop(c);
    pop_scope(c, true);
    if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
        oc_ir_emit_br(c->fn, c->cur_bb, step_bb, NULL, 0);
    }

    c->cur_bb = step_bb;
    if (bind_ix) {
        OcValId n_cur = oc_ir_emit_slot_load(c->fn, c->cur_bb, c->types->ty_usize, count_slot);
        OcValId n_one = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, 1u);
        oc_ir_emit_slot_store(c->fn, c->cur_bb, count_slot,
                              oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_WRAP_ADD, c->types->ty_usize,
                                                n_cur, n_one));
    }
    oc_ir_emit_br(c->fn, c->cur_bb, cond_bb, NULL, 0);
    c->cur_bb = exit_bb;
}

static void lower_for_stmt(OcLowerCtx *c, const OcStmt *stmt) {
    const OcExpr *iterable = stmt->as.for_stmt.iterable;
    const OcType *iter_ty = expr_type(c, iterable);
    OcIdent iv = stmt->as.for_stmt.iter_var;
    bool bind_iv = !oc_str_eq_cstr(iv.name, "_");
    OcIdent ix = stmt->as.for_stmt.index_var;
    bool bind_ix = stmt->as.for_stmt.has_index && !oc_str_eq_cstr(ix.name, "_");

    if (iterable != NULL && iterable->kind == OC_EXPR_RANGE) {
        const OcType *elem_ty = iter_ty->kind == OC_TY_RANGE ? iter_ty->as.range.elem : c->types->ty_i32;
        OcValId start_v = lower_expr_as(c, iterable->as.range.start, elem_ty);
        OcValId end_v = lower_expr_as(c, iterable->as.range.end, elem_ty);
        OcValId one = oc_ir_emit_const_int(c->fn, c->cur_bb, elem_ty, 1u);

        OcSlotId idx_slot = oc_ir_slot_new(c->fn, bind_iv ? iv.name : OC_STR_LIT(".for_i"), elem_ty);
        oc_ir_emit_slot_store(c->fn, c->cur_bb, idx_slot, start_v);
        OcSlotId count_slot = OC_SLOT_INVALID; /* `for n, i in a..b`: n counts from 0 */
        if (bind_ix) {
            count_slot = oc_ir_slot_new(c->fn, ix.name, c->types->ty_usize);
            oc_ir_emit_slot_store(c->fn, c->cur_bb, count_slot,
                                  oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, 0u));
        }

        OcBlockId cond_bb = oc_ir_block_new(c->fn, OC_STR_LIT("for.cond"));
        OcBlockId body_bb = oc_ir_block_new(c->fn, OC_STR_LIT("for.body"));
        OcBlockId step_bb = oc_ir_block_new(c->fn, OC_STR_LIT("for.step"));
        OcBlockId exit_bb = oc_ir_block_new(c->fn, OC_STR_LIT("for.exit"));

        oc_ir_emit_br(c->fn, c->cur_bb, cond_bb, NULL, 0);

        c->cur_bb = cond_bb;
        OcValId cur_i = oc_ir_emit_slot_load(c->fn, c->cur_bb, elem_ty, idx_slot);
        OcIrOp cmp_op = iterable->as.range.inclusive ? OC_IR_CMP_LE : OC_IR_CMP_LT;
        OcValId cond = oc_ir_emit_binary(c->fn, c->cur_bb, cmp_op, c->types->ty_bool, cur_i, end_v);
        oc_ir_emit_br_cond(c->fn, c->cur_bb, cond, body_bb, NULL, 0, exit_bb, NULL, 0);

        c->cur_bb = body_bb;
        c->scope_depth++;
        if (bind_ix) {
            lower_push_var(c, ix.name, count_slot, c->types->ty_usize);
        }
        if (bind_iv) {
            lower_push_var(c, iv.name, idx_slot, elem_ty);
        }
        lower_push_loop(c, exit_bb, step_bb, stmt->label.name, NULL);
        lower_block_body(c, stmt->as.for_stmt.body);
        lower_pop_loop(c);
        pop_scope(c, true);
        if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
            oc_ir_emit_br(c->fn, c->cur_bb, step_bb, NULL, 0);
        }

        /* The step can't overflow: `a..b` only steps while i < b. `a..=b` would step past
         * b == MAX, so it leaves the loop at i == b instead of stepping. */
        c->cur_bb = step_bb;
        if (bind_ix) {
            OcValId n_cur = oc_ir_emit_slot_load(c->fn, c->cur_bb, c->types->ty_usize, count_slot);
            OcValId n_one = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, 1u);
            oc_ir_emit_slot_store(c->fn, c->cur_bb, count_slot,
                                  oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_WRAP_ADD, c->types->ty_usize,
                                                    n_cur, n_one));
        }
        OcValId step_i = oc_ir_emit_slot_load(c->fn, c->cur_bb, elem_ty, idx_slot);
        if (iterable->as.range.inclusive) {
            OcBlockId incr_bb = oc_ir_block_new(c->fn, OC_STR_LIT("for.incr"));
            OcValId at_end = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_CMP_EQ, c->types->ty_bool, step_i, end_v);
            oc_ir_emit_br_cond(c->fn, c->cur_bb, at_end, exit_bb, NULL, 0, incr_bb, NULL, 0);
            c->cur_bb = incr_bb;
        }
        OcValId next_i = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_WRAP_ADD, elem_ty, step_i, one);
        oc_ir_emit_slot_store(c->fn, c->cur_bb, idx_slot, next_i);
        oc_ir_emit_br(c->fn, c->cur_bb, cond_bb, NULL, 0);

        c->cur_bb = exit_bb;
        return;
    }

    const OcForIter *fit = oc_sema_for_iter(c->sema, stmt);
    if (fit != NULL) {
        lower_for_iterator(c, stmt, fit);
        return;
    }

    /* Slice / array / str iteration */
    OcValId base_ptr = OC_VAL_INVALID;
    OcValId len_val = OC_VAL_INVALID;
    const OcType *elem_ty = c->types->ty_i32;

    if (iter_ty->kind == OC_TY_SLICE || iter_ty->kind == OC_TY_STR) {
        OcValId sv = lower_expr(c, iterable);
        elem_ty = iter_ty->kind == OC_TY_SLICE ? iter_ty->as.ptr.elem : c->types->ty_u8;
        bool is_mut = iter_ty->kind == OC_TY_SLICE ? iter_ty->as.ptr.is_mut : false;
        const OcType *mpty = oc_type_many_ptr((OcTypeTable *)c->types, (OcType *)elem_ty, is_mut);
        len_val = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_SLICE_LEN, c->types->ty_usize, sv);
        base_ptr = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_SLICE_PTR, mpty, sv);
    } else if (iter_ty->kind == OC_TY_ARRAY) {
        elem_ty = iter_ty->as.array.elem;
        base_ptr = lower_lvalue_addr(c, iterable, NULL);
        len_val = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, iter_ty->as.array.len);
    } else {
        return;
    }

    OcValId zero = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, 0u);
    OcValId one = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_usize, 1u);
    OcSlotId idx_slot = oc_ir_slot_new(c->fn, OC_STR_LIT(".iter_idx"), c->types->ty_usize);
    oc_ir_emit_slot_store(c->fn, c->cur_bb, idx_slot, zero);

    OcBlockId cond_bb = oc_ir_block_new(c->fn, OC_STR_LIT("for.cond"));
    OcBlockId body_bb = oc_ir_block_new(c->fn, OC_STR_LIT("for.body"));
    OcBlockId step_bb = oc_ir_block_new(c->fn, OC_STR_LIT("for.step"));
    OcBlockId exit_bb = oc_ir_block_new(c->fn, OC_STR_LIT("for.exit"));

    oc_ir_emit_br(c->fn, c->cur_bb, cond_bb, NULL, 0);

    c->cur_bb = cond_bb;
    OcValId cur_i = oc_ir_emit_slot_load(c->fn, c->cur_bb, c->types->ty_usize, idx_slot);
    OcValId cond = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_CMP_LT, c->types->ty_bool, cur_i, len_val);
    oc_ir_emit_br_cond(c->fn, c->cur_bb, cond, body_bb, NULL, 0, exit_bb, NULL, 0);

    c->cur_bb = body_bb;
    oc_ir_emit_bounds_check(c->fn, c->cur_bb, cur_i, len_val);
    const OcType *epty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)elem_ty, false);
    OcValId ea = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_INDEX_ADDR, epty, base_ptr, cur_i);
    OcValId elem = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_LOAD, elem_ty, ea);

    c->scope_depth++;
    if (bind_ix) {
        /* The index is the loop counter itself (immutable in the body) */
        lower_push_var(c, ix.name, idx_slot, c->types->ty_usize);
    }
    if (bind_iv) {
        OcSlotId elem_slot = oc_ir_slot_new(c->fn, iv.name, elem_ty);
        oc_ir_emit_slot_store(c->fn, c->cur_bb, elem_slot, elem);
        lower_push_var(c, iv.name, elem_slot, elem_ty);
    }
    lower_push_loop(c, exit_bb, step_bb, stmt->label.name, NULL);
    lower_block_body(c, stmt->as.for_stmt.body);
    lower_pop_loop(c);
    pop_scope(c, true);
    if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
        oc_ir_emit_br(c->fn, c->cur_bb, step_bb, NULL, 0);
    }

    c->cur_bb = step_bb;
    OcValId step_i = oc_ir_emit_slot_load(c->fn, c->cur_bb, c->types->ty_usize, idx_slot);
    OcValId next_i = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_WRAP_ADD, c->types->ty_usize, step_i, one); /* i < len */
    oc_ir_emit_slot_store(c->fn, c->cur_bb, idx_slot, next_i);
    oc_ir_emit_br(c->fn, c->cur_bb, cond_bb, NULL, 0);

    c->cur_bb = exit_bb;
}

static void lower_match_stmt(OcLowerCtx *c, const OcStmt *stmt, const OcLowerYield *y) {
    OcValId subj = lower_expr(c, stmt->as.match_stmt.subject);
    const OcType *sty = subj != OC_VAL_INVALID ? c->fn->values[subj].type : c->types->ty_i32;
    OcBlockId merge_bb = oc_ir_block_new(c->fn, OC_STR_LIT("match.end"));
    bool merge_reachable = false;

    for (size_t i = 0; i < stmt->as.match_stmt.arm_count; i++) {
        if (oc_ir_block_is_terminated(c->fn, c->cur_bb)) break;
        const OcMatchArm *arm = &stmt->as.match_stmt.arms[i];
        const OcPattern *pat = arm->pattern;
        bool is_catchall = (pat == NULL || pat->kind == OC_PAT_WILDCARD ||
                            (pat->kind == OC_PAT_PATH && sty->kind != OC_TY_ENUM &&
                             sty->kind != OC_TY_ERROR_SET && pat->as.path.segment_count == 1u &&
                             pat->as.path.binding_count == 0u));

        OcBlockId arm_bb = oc_ir_block_new(c->fn, OC_STR_LIT("match.arm"));
        OcBlockId next_bb = OC_BLOCK_INVALID;
        const OcEnumVariantInfo *matched_variant = NULL;

        if (is_catchall) {
            oc_ir_emit_br(c->fn, c->cur_bb, arm_bb, NULL, 0);
        } else {
            next_bb = oc_ir_block_new(c->fn, OC_STR_LIT("match.next"));
            OcValId cond = OC_VAL_INVALID;

            if (pat->kind == OC_PAT_LIT) {
                if (pat->as.lit_expr->kind == OC_EXPR_NULL_LIT && sty->kind == OC_TY_OPTIONAL) {
                    OcValId is_some = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_OPT_IS_SOME,
                                                       c->types->ty_bool, subj);
                    cond = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_LOG_NOT,
                                            c->types->ty_bool, is_some);
                } else {
                    OcValId lv = lower_expr_as(c, pat->as.lit_expr, sty);
                    cond = emit_compare(c, OC_IR_CMP_EQ, subj, lv);
                }
            } else if (pat->kind == OC_PAT_PATH && sty->kind == OC_TY_ENUM) {
                OcIdent vname = pat->as.path.segments[pat->as.path.segment_count - 1u];
                matched_variant = oc_enum_find_variant(sty->as.enum_info, vname.name);
                uint32_t tag_v = matched_variant != NULL ? matched_variant->tag_value : 0u;
                OcValId tag = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_ENUM_TAG,
                                               c->types->ty_u32, subj);
                OcValId expected_tag = oc_ir_emit_const_int(c->fn, c->cur_bb,
                                                            c->types->ty_u32, tag_v);
                cond = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_CMP_EQ,
                                         c->types->ty_bool, tag, expected_tag);
            } else if (pat->kind == OC_PAT_PATH && sty->kind == OC_TY_ANY_ERROR) {
                const OcErrorSetInfo *pset = (const OcErrorSetInfo *)oc_ptrmap_get(&c->sema->pattern_error_sets, pat);
                OcIdent vname = pat->as.path.segments[pat->as.path.segment_count - 1u];
                uint32_t code = pset != NULL ? oc_error_code(pset, vname.name) : 0u;
                OcValId expected_err = emit_error_code(c, sty, code);
                cond = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_CMP_EQ,
                                         c->types->ty_bool, subj, expected_err);
            } else if (pat->kind == OC_PAT_PATH && sty->kind == OC_TY_ERROR_SET) {
                OcIdent vname = pat->as.path.segments[pat->as.path.segment_count - 1u];
                OcValId expected_err = emit_error_value(c, sty, vname.name);
                cond = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_CMP_EQ,
                                         c->types->ty_bool, subj, expected_err);
            } else {
                cond = oc_ir_emit_const_bool(c->fn, c->cur_bb, c->types->ty_bool, true);
            }

            oc_ir_emit_br_cond(c->fn, c->cur_bb, cond, arm_bb, NULL, 0, next_bb, NULL, 0);
        }

        c->cur_bb = arm_bb;
        c->scope_depth++;

        if (matched_variant != NULL && pat->kind == OC_PAT_PATH) {
            size_t nb = oc_min_size(pat->as.path.binding_count, matched_variant->payload_count);
            for (size_t b = 0; b < nb; b++) {
                OcIdent bid = pat->as.path.bindings[b];
                if (oc_str_eq_cstr(bid.name, "_")) continue;
                const OcType *pty = matched_variant->payload_types[b];
                OcValId pval = oc_ir_val_new(c->fn, pty, OC_VAL_INST, c->cur_bb, 0);
                OcIrInst pi;
                memset(&pi, 0, sizeof(pi));
                pi.op = OC_IR_ENUM_PAYLOAD;
                pi.result = pval;
                pi.type = pty;
                pi.op0 = subj;
                pi.op1 = OC_VAL_INVALID;
                pi.slot = OC_SLOT_INVALID;
                pi.field_idx = (uint32_t)b;
                pi.imm_u64 = matched_variant->tag_value;
                pi.br_true.target = OC_BLOCK_INVALID;
                pi.br_false.target = OC_BLOCK_INVALID;
                oc_ir_block_append(c->fn, c->cur_bb, pi);

                OcSlotId pslot = oc_ir_slot_new(c->fn, bid.name, pty);
                oc_ir_emit_slot_store(c->fn, c->cur_bb, pslot, pval);
                lower_push_var(c, bid.name, pslot, pty);
            }
        } else if (pat != NULL && pat->kind == OC_PAT_PATH && is_catchall) {
            OcIdent bid = pat->as.path.segments[0];
            if (!oc_str_eq_cstr(bid.name, "_")) {
                OcSlotId bslot = oc_ir_slot_new(c->fn, bid.name, sty);
                oc_ir_emit_slot_store(c->fn, c->cur_bb, bslot, subj);
                lower_push_var(c, bid.name, bslot, sty);
            }
        }

        if (arm->body_block != NULL) {
            lower_block_body_y(c, arm->body_block, y);
        } else if (arm->body_stmt != NULL) {
            lower_stmt(c, arm->body_stmt);
        } else if (arm->body_expr != NULL) {
            if (y != NULL) {
                store_yield(c, y, arm->body_expr);
            } else if (arm->body_expr->kind == OC_EXPR_STMT) {
                lower_stmt(c, arm->body_expr->as.stmt_expr.stmt);
            } else {
                lower_expr(c, arm->body_expr);
            }
        }

        pop_scope(c, true);
        if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
            oc_ir_emit_br(c->fn, c->cur_bb, merge_bb, NULL, 0);
            merge_reachable = true;
        }

        if (next_bb != OC_BLOCK_INVALID) {
            c->cur_bb = next_bb;
        }
    }

    if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
        oc_ir_emit_br(c->fn, c->cur_bb, merge_bb, NULL, 0);
        merge_reachable = true;
    }

    c->cur_bb = merge_bb;
    if (!merge_reachable) {
        oc_ir_emit_unreachable(c->fn, c->cur_bb);
    }
}

static void lower_stmt(OcLowerCtx *c, const OcStmt *stmt) {
    lower_stmt_y(c, stmt, NULL);
}

/* `y` is non-NULL when the statement gives the value of an enclosing construct */
static void lower_stmt_y(OcLowerCtx *c, const OcStmt *stmt, const OcLowerYield *y) {
    if (stmt == NULL || oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
        return;
    }

    OcBlockId start_bb = c->cur_bb;
    size_t start_inst = c->fn->blocks[start_bb].inst_count;
    size_t first_new_block = c->fn->block_count;
    uint32_t stmt_line = 0;
    if (c->cur_source != NULL) {
        stmt_line = oc_source_line_col(c->cur_source, stmt->span.start).line;
    }

    switch (stmt->kind) {
        case OC_STMT_BLOCK:
            c->scope_depth++;
            lower_block_body_y(c, stmt, y);
            pop_scope(c, true);
            break;

        case OC_STMT_LET:
        case OC_STMT_VAR:
        case OC_STMT_CONST: {
            OcIdent name = stmt->as.binding.name;
            bool is_discard = oc_str_eq_cstr(name.name, "_");
            const OcType *var_ty = oc_sema_stmt_type(c->sema, stmt);
            if (var_ty == NULL && stmt->as.binding.init != NULL) {
                var_ty = expr_type(c, stmt->as.binding.init);
            }
            if (var_ty == NULL) {
                var_ty = c->types->ty_i32;
            }

            if (is_discard) {
                if (stmt->as.binding.init != NULL) {
                    lower_expr(c, stmt->as.binding.init);
                }
                break;
            }

            OcSlotId slot = oc_ir_slot_new(c->fn, name.name, var_ty);
            if (stmt->as.binding.init != NULL) {
                OcValId iv = lower_expr_as(c, stmt->as.binding.init, var_ty);
                if (iv != OC_VAL_INVALID && !oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                    oc_ir_emit_slot_store(c->fn, c->cur_bb, slot, iv);
                }
            }
            lower_push_var(c, name.name, slot, var_ty);
            break;
        }

        case OC_STMT_ASSIGN: {
            const OcExpr *lhs = stmt->as.assign.lhs;
            const OcExpr *rhs = stmt->as.assign.rhs;
            OcAssignOp op = stmt->as.assign.op;
            while (lhs != NULL && lhs->kind == OC_EXPR_GROUP) lhs = lhs->as.group.inner;

            if (lhs != NULL && lhs->kind == OC_EXPR_IDENT) {
                if (oc_str_eq_cstr(lhs->as.ident.name, "_")) {
                    lower_expr(c, rhs);
                    break;
                }
                const OcLowerVar *lv = lower_find_var(c, lhs->as.ident.name);
                if (lv != NULL) {
                    if (op == OC_ASSIGN_EQ) {
                        OcValId rv = lower_expr_as(c, rhs, lv->type);
                        if (rv != OC_VAL_INVALID && !oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                            oc_ir_emit_slot_store(c->fn, c->cur_bb, lv->slot, rv);
                        }
                    } else {
                        OcValId cur = oc_ir_emit_slot_load(c->fn, c->cur_bb, lv->type, lv->slot);
                        OcValId rv = lower_expr_as(c, rhs, (op == OC_ASSIGN_SHL || op == OC_ASSIGN_SHR)
                                                   ? NULL : lv->type);
                        if ((op == OC_ASSIGN_DIV || op == OC_ASSIGN_MOD) && oc_type_is_int(lv->type)) {
                            oc_ir_emit_div_zero_check(c->fn, c->cur_bb, rv);
                        }
                        OcValId updated = oc_ir_emit_binary(c->fn, c->cur_bb, assign_op_to_ir(op),
                                                            lv->type, cur, rv);
                        oc_ir_emit_slot_store(c->fn, c->cur_bb, lv->slot, updated);
                    }
                    break;
                }
            }

            const OcType *elem_ty = NULL;
            OcValId addr = lower_lvalue_addr(c, lhs, &elem_ty);
            if (elem_ty == NULL) elem_ty = expr_type(c, lhs);
            OcValId val = OC_VAL_INVALID;
            if (op == OC_ASSIGN_EQ) {
                val = lower_expr_as(c, rhs, elem_ty);
            } else {
                OcValId cur = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_LOAD, elem_ty, addr);
                OcValId rv = lower_expr_as(c, rhs, (op == OC_ASSIGN_SHL || op == OC_ASSIGN_SHR)
                                           ? NULL : elem_ty);
                if ((op == OC_ASSIGN_DIV || op == OC_ASSIGN_MOD) && oc_type_is_int(elem_ty)) {
                    oc_ir_emit_div_zero_check(c->fn, c->cur_bb, rv);
                }
                val = oc_ir_emit_binary(c->fn, c->cur_bb, assign_op_to_ir(op), elem_ty, cur, rv);
            }
            if (val != OC_VAL_INVALID && !oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                OcIrInst st;
                memset(&st, 0, sizeof(st));
                st.op = OC_IR_STORE;
                st.result = OC_VAL_INVALID;
                st.type = elem_ty;
                st.op0 = addr;
                st.op1 = val;
                st.slot = OC_SLOT_INVALID;
                st.br_true.target = OC_BLOCK_INVALID;
                st.br_false.target = OC_BLOCK_INVALID;
                oc_ir_block_append(c->fn, c->cur_bb, st);
            }
            break;
        }

        case OC_STMT_RETURN: {
            OcValId rv = OC_VAL_INVALID;
            bool is_err_return = false;
            if (stmt->as.ret.value != NULL) {
                const OcType *vt = expr_type(c, stmt->as.ret.value);
                if (vt->kind == OC_TY_ERROR_SET || vt->kind == OC_TY_ANY_ERROR) {
                    is_err_return = true;
                }
                rv = lower_expr_as(c, stmt->as.ret.value, c->fn->ret_type);
            } else if (c->fn->ret_type->kind == OC_TY_ERROR_UNION &&
                       c->fn->ret_type->as.error_union.ok_type->kind == OC_TY_VOID) {
                OcValId z = oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_u8, 0u);
                rv = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_ERR_OK, c->fn->ret_type, z);
            }
            emit_defers_down_to(c, 1u, is_err_return);
            if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                oc_ir_emit_ret(c->fn, c->cur_bb, rv);
            }
            break;
        }

        case OC_STMT_DEFER:
            lower_push_defer(c, stmt->as.defer_stmt.body, false);
            break;

        case OC_STMT_ERRDEFER:
            lower_push_defer(c, stmt->as.defer_stmt.body, true);
            break;

        case OC_STMT_BREAK:
        case OC_STMT_CONTINUE: {
            const OcLoopTarget *ltp = find_loop_target(c, stmt->as.jump.label.name);
            if (ltp == NULL) break;
            OcLoopTarget lt = *ltp; /* the loop stack may grow while lowering the value */
            bool is_break = (stmt->kind == OC_STMT_BREAK);
            if (is_break && stmt->as.jump.value != NULL) {
                OcLowerYield ly = { lt.result_slot, lt.result_ty };
                store_yield(c, &ly, stmt->as.jump.value);
            }
            emit_defers_down_to(c, lt.scope_depth, false);
            if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                oc_ir_emit_br(c->fn, c->cur_bb, is_break ? lt.break_bb : lt.continue_bb, NULL, 0);
            }
            break;
        }

        case OC_STMT_ASSERT: {
            OcValId cond = lower_expr(c, stmt->as.assert_stmt.cond);
            if (cond == OC_VAL_INVALID || oc_ir_block_is_terminated(c->fn, c->cur_bb)) break;
            OcBlockId fail_bb = oc_ir_block_new(c->fn, OC_STR_LIT("assert.fail"));
            OcBlockId ok_bb = oc_ir_block_new(c->fn, OC_STR_LIT("assert.ok"));
            oc_ir_emit_br_cond(c->fn, c->cur_bb, cond, ok_bb, NULL, 0, fail_bb, NULL, 0);
            c->cur_bb = fail_bb;
            OcStrBuf reason;
            oc_strbuf_init(&reason);
            oc_strbuf_push_cstr(&reason, "assertion failed");
            OcStr msg = { NULL, 0u };
            if (stmt->as.assert_stmt.msg != NULL &&
                oc_sema_expr_const_str(c->sema, stmt->as.assert_stmt.msg, &msg) && msg.len > 0) {
                oc_strbuf_push_cstr(&reason, ": ");
                oc_strbuf_push_str(&reason, msg);
            }
            emit_panic(c, oc_strbuf_as_str(&reason));
            oc_strbuf_free(&reason);
            c->cur_bb = ok_bb;
            break;
        }

        case OC_STMT_IF: {
            OcBlockId then_bb = oc_ir_block_new(c->fn, OC_STR_LIT("if.then"));
            OcBlockId else_bb = stmt->as.if_stmt.else_branch != NULL
                ? oc_ir_block_new(c->fn, OC_STR_LIT("if.else"))
                : OC_BLOCK_INVALID;
            OcBlockId merge_bb = oc_ir_block_new(c->fn, OC_STR_LIT("if.end"));
            OcBlockId false_target = else_bb != OC_BLOCK_INVALID ? else_bb : merge_bb;

            OcValId opt_val = OC_VAL_INVALID;
            const OcType *unwrapped_ty = NULL;

            if (stmt->as.if_stmt.is_if_let) {
                opt_val = lower_expr(c, stmt->as.if_stmt.cond);
                const OcType *ot = c->fn->values[opt_val].type;
                unwrapped_ty = (ot->kind == OC_TY_OPTIONAL) ? ot->as.optional.inner : c->types->ty_i32;
                OcValId is_some = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_OPT_IS_SOME,
                                                   c->types->ty_bool, opt_val);
                oc_ir_emit_br_cond(c->fn, c->cur_bb, is_some, then_bb, NULL, 0, false_target, NULL, 0);
            } else {
                OcValId cond = lower_expr(c, stmt->as.if_stmt.cond);
                oc_ir_emit_br_cond(c->fn, c->cur_bb, cond, then_bb, NULL, 0, false_target, NULL, 0);
            }

            bool merge_reachable = (else_bb == OC_BLOCK_INVALID);

            c->cur_bb = then_bb;
            c->scope_depth++;
            if (stmt->as.if_stmt.is_if_let &&
                !oc_str_eq_cstr(stmt->as.if_stmt.binding_name.name, "_")) {
                OcValId uv = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_OPT_UNWRAP, unwrapped_ty, opt_val);
                OcSlotId s = oc_ir_slot_new(c->fn, stmt->as.if_stmt.binding_name.name, unwrapped_ty);
                oc_ir_emit_slot_store(c->fn, c->cur_bb, s, uv);
                lower_push_var(c, stmt->as.if_stmt.binding_name.name, s, unwrapped_ty);
            }
            lower_block_body_y(c, stmt->as.if_stmt.then_block, y);
            pop_scope(c, true);
            if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                oc_ir_emit_br(c->fn, c->cur_bb, merge_bb, NULL, 0);
                merge_reachable = true;
            }

            if (else_bb != OC_BLOCK_INVALID) {
                c->cur_bb = else_bb;
                lower_stmt_y(c, stmt->as.if_stmt.else_branch, y);
                if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                    oc_ir_emit_br(c->fn, c->cur_bb, merge_bb, NULL, 0);
                    merge_reachable = true;
                }
            }

            c->cur_bb = merge_bb;
            if (!merge_reachable) {
                oc_ir_emit_unreachable(c->fn, c->cur_bb);
            }
            break;
        }

        case OC_STMT_WHILE: {
            OcBlockId cond_bb = oc_ir_block_new(c->fn, OC_STR_LIT("while.cond"));
            OcBlockId body_bb = oc_ir_block_new(c->fn, OC_STR_LIT("while.body"));
            OcBlockId exit_bb = oc_ir_block_new(c->fn, OC_STR_LIT("while.exit"));

            oc_ir_emit_br(c->fn, c->cur_bb, cond_bb, NULL, 0);

            c->cur_bb = cond_bb;
            OcValId opt_val = OC_VAL_INVALID;
            if (stmt->as.while_stmt.is_while_let) {
                opt_val = lower_expr(c, stmt->as.while_stmt.cond);
                OcValId is_some = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_OPT_IS_SOME,
                                                   c->types->ty_bool, opt_val);
                oc_ir_emit_br_cond(c->fn, c->cur_bb, is_some, body_bb, NULL, 0, exit_bb, NULL, 0);
            } else {
                OcValId cond = lower_expr(c, stmt->as.while_stmt.cond);
                oc_ir_emit_br_cond(c->fn, c->cur_bb, cond, body_bb, NULL, 0, exit_bb, NULL, 0);
            }

            c->cur_bb = body_bb;
            c->scope_depth++;
            OcIdent wb = stmt->as.while_stmt.binding_name;
            if (stmt->as.while_stmt.is_while_let && !oc_str_eq_cstr(wb.name, "_")) {
                const OcType *ot = c->fn->values[opt_val].type;
                const OcType *inner = ot->kind == OC_TY_OPTIONAL ? ot->as.optional.inner : c->types->ty_i32;
                OcValId uv = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_OPT_UNWRAP, inner, opt_val);
                OcSlotId s = oc_ir_slot_new(c->fn, wb.name, inner);
                oc_ir_emit_slot_store(c->fn, c->cur_bb, s, uv);
                lower_push_var(c, wb.name, s, inner);
            }
            lower_push_loop(c, exit_bb, cond_bb, stmt->label.name, NULL);
            lower_block_body(c, stmt->as.while_stmt.body);
            lower_pop_loop(c);
            pop_scope(c, true);
            if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                oc_ir_emit_br(c->fn, c->cur_bb, cond_bb, NULL, 0);
            }

            c->cur_bb = exit_bb;
            break;
        }

        case OC_STMT_FOR:
            lower_for_stmt(c, stmt);
            break;

        case OC_STMT_LOOP: {
            OcBlockId body_bb = oc_ir_block_new(c->fn, OC_STR_LIT("loop.body"));
            OcBlockId exit_bb = oc_ir_block_new(c->fn, OC_STR_LIT("loop.exit"));

            oc_ir_emit_br(c->fn, c->cur_bb, body_bb, NULL, 0);

            c->cur_bb = body_bb;
            c->scope_depth++;
            lower_push_loop(c, exit_bb, body_bb, stmt->label.name, y);
            lower_block_body(c, stmt->as.loop_stmt.body);
            lower_pop_loop(c);
            pop_scope(c, true);
            if (!oc_ir_block_is_terminated(c->fn, c->cur_bb)) {
                oc_ir_emit_br(c->fn, c->cur_bb, body_bb, NULL, 0);
            }

            c->cur_bb = exit_bb;
            break;
        }

        case OC_STMT_MATCH:
            lower_match_stmt(c, stmt, y);
            break;

        case OC_STMT_UNSAFE:
            c->scope_depth++;
            lower_block_body_y(c, stmt->as.unsafe_stmt.body, y);
            pop_scope(c, true);
            break;

        case OC_STMT_WITH: {
            const OcType *res_ty = oc_sema_stmt_type(c->sema, stmt);
            if (res_ty == NULL) res_ty = expr_type(c, stmt->as.with_stmt.init);
            OcValId iv = lower_expr_as(c, stmt->as.with_stmt.init, res_ty);

            c->scope_depth++;
            OcSlotId slot = oc_ir_slot_new(c->fn, stmt->as.with_stmt.binding_name.name, res_ty);
            if (iv != OC_VAL_INVALID) {
                oc_ir_emit_slot_store(c->fn, c->cur_bb, slot, iv);
            }
            if (!oc_str_eq_cstr(stmt->as.with_stmt.binding_name.name, "_")) {
                lower_push_var(c, stmt->as.with_stmt.binding_name.name, slot, res_ty);
            }

            /* Register automatic `deinit(take self)` cleanup on scope exit if present */
            if (res_ty != NULL && res_ty->kind == OC_TY_STRUCT) {
                const OcStructInfo *si = res_ty->as.struct_info;
                const OcMethodInfo *dm = oc_struct_find_method(si, OC_STR_LIT("deinit"));
                if (dm != NULL && !dm->is_generic && dm->self_kind == OC_SELF_TAKE &&
                    dm->fn_type != NULL && dm->fn_type->as.fn_type.param_count == 0u) {
                    OcStr qname = make_method_symbol_name(&c->ir->arena, si->module_prefix,
                                                          struct_mangled_name(si), dm->name);
                    lower_push_resource_deinit(c, slot, qname, res_ty);
                }
            }

            lower_block_body(c, stmt->as.with_stmt.body);
            pop_scope(c, true);
            break;
        }

        case OC_STMT_COMPTIME_IF:
            if (oc_sema_comptime_if_taken(c->sema, stmt)) {
                c->scope_depth++;
                lower_block_body(c, stmt->as.comptime_if.then_block);
                pop_scope(c, true);
            } else if (stmt->as.comptime_if.else_branch != NULL) {
                lower_stmt(c, stmt->as.comptime_if.else_branch);
            }
            break;

        case OC_STMT_COMPTIME_ASSERT:
            break;

        case OC_STMT_EXPR:
            if (y != NULL) {
                store_yield(c, y, stmt->as.expr_stmt.expr);
            } else {
                lower_expr(c, stmt->as.expr_stmt.expr);
            }
            break;
    }

    /* Instructions this statement emitted that no nested statement claimed (loop steps,
     * match fallbacks, ...) take the statement's line, so every runtime check can name it */
    if (stmt_line > 0 && start_bb < c->fn->block_count) {
        OcIrBlock *blk = &c->fn->blocks[start_bb];
        for (size_t k = start_inst; k < blk->inst_count; k++) {
            if (blk->insts[k].debug_line == 0) {
                blk->insts[k].debug_line = stmt_line;
            }
        }
        for (size_t b = first_new_block; b < c->fn->block_count; b++) {
            OcIrBlock *nb = &c->fn->blocks[b];
            for (size_t k = 0; k < nb->inst_count; k++) {
                if (nb->insts[k].debug_line == 0) {
                    nb->insts[k].debug_line = stmt_line;
                }
            }
        }
    }
}

/* --- Runtime Builtins --- */

static uint32_t type_bytes(const OcType *t) {
    uint64_t sz = 0, al = 0;
    if (!oc_type_layout((OcType *)t, &sz, &al)) return 0u;
    return (uint32_t)sz;
}

static OcValId bin(OcLowerCtx *c, OcIrOp op, const OcType *ty, OcValId a, OcValId b) {
    return oc_ir_emit_binary(c->fn, c->cur_bb, op, ty, a, b);
}

static OcValId k64(OcLowerCtx *c, uint64_t v) {
    return oc_ir_emit_const_int(c->fn, c->cur_bb, c->types->ty_u64, v);
}

static const OcType *unsigned_of_width(const OcLowerCtx *c, uint32_t bytes) {
    switch (bytes) {
        case 1u: return c->types->ty_u8;
        case 2u: return c->types->ty_u16;
        case 4u: return c->types->ty_u32;
        default: return c->types->ty_u64;
    }
}

/* Integer operand as a zero-extended u64 (its bits reinterpreted as unsigned first) */
static OcValId lower_int_bits_u64(OcLowerCtx *c, const OcExpr *arg, const OcType **out_ty, uint32_t *out_bits) {
    const OcType *at = expr_type(c, arg);
    OcValId v = lower_expr_as(c, arg, at);
    uint32_t bytes = type_bytes(at);
    if (bytes == 0u || bytes > 8u) bytes = 8u;
    *out_ty = at;
    *out_bits = bytes * 8u;
    const OcType *ut = unsigned_of_width(c, bytes);
    if (ut != at) v = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, ut, v);
    if (ut != c->types->ty_u64) v = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, c->types->ty_u64, v);
    return v;
}

/* Number of set bits of a u64 (SWAR; portable, no POPCNT needed) */
static OcValId emit_popcount64(OcLowerCtx *c, OcValId x) {
    const OcType *u = c->types->ty_u64;
    OcValId t = bin(c, OC_IR_BIT_AND, u, bin(c, OC_IR_SHR, u, x, k64(c, 1)), k64(c, 0x5555555555555555ull));
    x = bin(c, OC_IR_WRAP_SUB, u, x, t);
    OcValId lo = bin(c, OC_IR_BIT_AND, u, x, k64(c, 0x3333333333333333ull));
    OcValId hi = bin(c, OC_IR_BIT_AND, u, bin(c, OC_IR_SHR, u, x, k64(c, 2)), k64(c, 0x3333333333333333ull));
    x = bin(c, OC_IR_WRAP_ADD, u, lo, hi);
    x = bin(c, OC_IR_BIT_AND, u, bin(c, OC_IR_WRAP_ADD, u, x, bin(c, OC_IR_SHR, u, x, k64(c, 4))),
            k64(c, 0x0F0F0F0F0F0F0F0Full));
    x = bin(c, OC_IR_WRAP_MUL, u, x, k64(c, 0x0101010101010101ull));
    return bin(c, OC_IR_SHR, u, x, k64(c, 56));
}

static OcValId to_u32(OcLowerCtx *c, OcValId v) {
    return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, c->types->ty_u32, v);
}

/* Declares C function `name` in the module once */
static void ensure_c_extern(OcLowerCtx *c, const char *name, const OcType *const *params, size_t n,
                            const OcType *ret) {
    OcStr nm = oc_str_from_cstr(name);
    for (size_t i = 0; i < c->ir->fn_count; i++) {
        if (c->ir->fns[i]->is_extern && oc_str_eq(c->ir->fns[i]->name, nm)) return;
    }
    OcIrFn *saved = c->fn;
    (void)oc_ir_fn_new(c->ir, nm, params, n, ret, true, OC_STR_LIT("C"));
    c->fn = saved;
}

static OcValId lower_overflow_op(OcLowerCtx *c, const OcExpr *expr, const OcType *tup_ty) {
    OcStr name = expr->as.builtin.name.name;
    const OcStructInfo *si = tup_ty->as.struct_info;
    const OcType *t = si->fields[0].type;
    const OcType *b = c->types->ty_bool;
    OcValId x = lower_expr_as(c, expr->as.builtin.args[0], t);
    OcValId y = lower_expr_as(c, expr->as.builtin.args[1], t);
    bool sgn = oc_type_is_signed_int(t);
    uint32_t bits = type_bytes(t) * 8u;
    OcValId r = OC_VAL_INVALID, ovf = OC_VAL_INVALID;
    if (oc_str_eq_cstr(name, "add_overflow") || oc_str_eq_cstr(name, "sub_overflow")) {
        bool add = oc_str_eq_cstr(name, "add_overflow");
        r = bin(c, add ? OC_IR_WRAP_ADD : OC_IR_WRAP_SUB, t, x, y);
        if (!sgn) {
            ovf = add ? bin(c, OC_IR_CMP_LT, b, r, x) : bin(c, OC_IR_CMP_LT, b, x, y);
        } else {
            OcValId m = add ? bin(c, OC_IR_BIT_AND, t, bin(c, OC_IR_BIT_XOR, t, x, r), bin(c, OC_IR_BIT_XOR, t, y, r))
                            : bin(c, OC_IR_BIT_AND, t, bin(c, OC_IR_BIT_XOR, t, x, y), bin(c, OC_IR_BIT_XOR, t, x, r));
            ovf = bin(c, OC_IR_CMP_LT, b, m, oc_ir_emit_const_int(c->fn, c->cur_bb, t, 0u));
        }
    } else if (bits < 64u) {
        /* Multiply in 64 bits, where the exact product fits, and compare after narrowing */
        const OcType *w = sgn ? c->types->ty_i64 : c->types->ty_u64;
        OcValId wx = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, w, x);
        OcValId wy = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, w, y);
        OcValId wp = bin(c, OC_IR_WRAP_MUL, w, wx, wy);
        r = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, t, wp);
        OcValId back = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, w, r);
        ovf = bin(c, OC_IR_CMP_NE, b, back, wp);
    } else {
        /* 64-bit: r = x *% y overflowed unless x == 0 or r / x == y (x == -1 is special) */
        r = bin(c, OC_IR_WRAP_MUL, t, x, y);
        OcSlotId os = oc_ir_slot_new(c->fn, OC_STR_LIT(".ovf"), b);
        oc_ir_emit_slot_store(c->fn, c->cur_bb, os, oc_ir_emit_const_bool(c->fn, c->cur_bb, b, false));
        OcBlockId nz_bb = oc_ir_block_new(c->fn, OC_STR_LIT("mulovf.nz"));
        OcBlockId div_bb = oc_ir_block_new(c->fn, OC_STR_LIT("mulovf.div"));
        OcBlockId m1_bb = oc_ir_block_new(c->fn, OC_STR_LIT("mulovf.m1"));
        OcBlockId end_bb = oc_ir_block_new(c->fn, OC_STR_LIT("mulovf.end"));
        OcValId zero = oc_ir_emit_const_int(c->fn, c->cur_bb, t, 0u);
        oc_ir_emit_br_cond(c->fn, c->cur_bb, bin(c, OC_IR_CMP_NE, b, x, zero), nz_bb, NULL, 0, end_bb, NULL, 0);
        c->cur_bb = nz_bb;
        if (sgn) {
            OcValId m1 = oc_ir_emit_const_int(c->fn, c->cur_bb, t, UINT64_MAX);
            oc_ir_emit_br_cond(c->fn, c->cur_bb, bin(c, OC_IR_CMP_EQ, b, x, m1), m1_bb, NULL, 0, div_bb, NULL, 0);
            c->cur_bb = m1_bb;
            OcValId mn = oc_ir_emit_const_int(c->fn, c->cur_bb, t, 0x8000000000000000ull);
            oc_ir_emit_slot_store(c->fn, c->cur_bb, os, bin(c, OC_IR_CMP_EQ, b, y, mn));
            oc_ir_emit_br(c->fn, c->cur_bb, end_bb, NULL, 0);
        } else {
            oc_ir_emit_br(c->fn, c->cur_bb, div_bb, NULL, 0);
            c->cur_bb = m1_bb;
            oc_ir_emit_br(c->fn, c->cur_bb, end_bb, NULL, 0);
        }
        c->cur_bb = div_bb;
        OcValId q = bin(c, OC_IR_DIV, t, r, x);
        oc_ir_emit_slot_store(c->fn, c->cur_bb, os, bin(c, OC_IR_CMP_NE, b, q, y));
        oc_ir_emit_br(c->fn, c->cur_bb, end_bb, NULL, 0);
        c->cur_bb = end_bb;
        ovf = oc_ir_emit_slot_load(c->fn, c->cur_bb, b, os);
    }
    OcSlotId tmp = oc_ir_slot_new(c->fn, OC_STR_LIT(".tuple"), tup_ty);
    const OcType *tpty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)tup_ty, true);
    OcValId base = oc_ir_emit_slot_addr(c->fn, c->cur_bb, tpty, tmp);
    store_struct_field(c, base, 0u, si->fields[0].offset, t, r);
    store_struct_field(c, base, 1u, si->fields[1].offset, b, ovf);
    return oc_ir_emit_slot_load(c->fn, c->cur_bb, tup_ty, tmp);
}

/* `@format(w, f, args)`: the literal piece of `f` before each `{}` (std.fmt.write_until), then
 * the element's `format(w)` call that sema built; the result is whether every element wrote */
static OcValId lower_format_builtin(OcLowerCtx *c, const OcExpr *expr) {
    const OcExprRes *er = oc_sema_expr_res(c->sema, expr);
    const OcType *bool_ty = c->types->ty_bool;
    const OcType *usize_ty = c->types->ty_usize;
    OcStr until = make_prefixed_symbol_name(&c->ir->arena, c->cur_module_prefix, OC_STR_LIT("write_until"));
    OcValId ok = oc_ir_emit_const_bool(c->fn, c->cur_bb, bool_ty, true);
    OcValId pos = oc_ir_emit_const_int(c->fn, c->cur_bb, usize_ty, 0u);
    size_t n = er != NULL ? er->format_part_count : 0u;
    for (size_t i = 0; i <= n; i++) {
        OcValId cargs[3];
        cargs[0] = lower_expr(c, expr->as.builtin.args[0]);
        cargs[1] = lower_expr_as(c, expr->as.builtin.args[1], c->types->ty_str);
        cargs[2] = pos;
        pos = emit_call_inst(c, until, usize_ty, cargs, 3u);
        if (i == n) break;
        OcValId r = lower_expr(c, er->format_parts[i]);
        if (r == OC_VAL_INVALID) break;
        ok = oc_ir_emit_binary(c->fn, c->cur_bb, OC_IR_BIT_AND, bool_ty, ok, r);
    }
    return ok;
}

static OcValId lower_runtime_builtin(OcLowerCtx *c, const OcExpr *expr, const OcType *ty) {
    if (oc_str_eq_cstr(expr->as.builtin.name.name, "format")) {
        return lower_format_builtin(c, expr);
    }
    OcStr name = expr->as.builtin.name.name;
    OcExpr *const *args = expr->as.builtin.args;
    const OcType *u64t = c->types->ty_u64;

    if (oc_str_eq_cstr(name, "trap")) {
        emit_panic(c, OC_STR_LIT("trap"));
        start_dead_block(c);
        return OC_VAL_INVALID;
    }
    if (oc_str_eq_cstr(name, "likely") || oc_str_eq_cstr(name, "unlikely")) {
        return lower_expr_as(c, args[0], c->types->ty_bool);
    }
    if (oc_str_eq_cstr(name, "error_name")) {
        OcValId e = lower_expr(c, args[0]);
        return emit_error_name(c, e);
    }
    if (oc_str_eq_cstr(name, "popcount")) {
        const OcType *at;
        uint32_t bits;
        OcValId x = lower_int_bits_u64(c, args[0], &at, &bits);
        return to_u32(c, emit_popcount64(c, x));
    }
    if (oc_str_eq_cstr(name, "ctz")) {
        const OcType *at;
        uint32_t bits;
        OcValId x = lower_int_bits_u64(c, args[0], &at, &bits);
        /* A guard bit just above the operand makes ctz(0) the bit width */
        if (bits < 64u) x = bin(c, OC_IR_BIT_OR, u64t, x, k64(c, 1ull << bits));
        OcValId low = bin(c, OC_IR_BIT_AND, u64t, oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_BIT_NOT, u64t, x),
                          bin(c, OC_IR_WRAP_SUB, u64t, x, k64(c, 1)));
        return to_u32(c, emit_popcount64(c, low));
    }
    if (oc_str_eq_cstr(name, "clz")) {
        const OcType *at;
        uint32_t bits;
        OcValId x = lower_int_bits_u64(c, args[0], &at, &bits);
        for (uint64_t sh = 1; sh < 64u; sh <<= 1u) {
            x = bin(c, OC_IR_BIT_OR, u64t, x, bin(c, OC_IR_SHR, u64t, x, k64(c, sh)));
        }
        OcValId pc = emit_popcount64(c, x);
        return to_u32(c, bin(c, OC_IR_WRAP_SUB, u64t, k64(c, bits), pc));
    }
    if (oc_str_eq_cstr(name, "bswap")) {
        const OcType *at;
        uint32_t bits;
        OcValId x = lower_int_bits_u64(c, args[0], &at, &bits);
        if (bits >= 16u) {
            x = bin(c, OC_IR_BIT_OR, u64t,
                    bin(c, OC_IR_BIT_AND, u64t, bin(c, OC_IR_SHL, u64t, x, k64(c, 8)), k64(c, 0xFF00FF00FF00FF00ull)),
                    bin(c, OC_IR_BIT_AND, u64t, bin(c, OC_IR_SHR, u64t, x, k64(c, 8)), k64(c, 0x00FF00FF00FF00FFull)));
        }
        if (bits >= 32u) {
            x = bin(c, OC_IR_BIT_OR, u64t,
                    bin(c, OC_IR_BIT_AND, u64t, bin(c, OC_IR_SHL, u64t, x, k64(c, 16)), k64(c, 0xFFFF0000FFFF0000ull)),
                    bin(c, OC_IR_BIT_AND, u64t, bin(c, OC_IR_SHR, u64t, x, k64(c, 16)), k64(c, 0x0000FFFF0000FFFFull)));
        }
        if (bits >= 64u) {
            x = bin(c, OC_IR_BIT_OR, u64t, bin(c, OC_IR_SHL, u64t, x, k64(c, 32)), bin(c, OC_IR_SHR, u64t, x, k64(c, 32)));
        }
        const OcType *ut = unsigned_of_width(c, bits / 8u);
        OcValId r = ut == u64t ? x : oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, ut, x);
        return ut == at ? r : oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, at, r);
    }
    if (oc_str_eq_cstr(name, "add_overflow") || oc_str_eq_cstr(name, "sub_overflow") ||
        oc_str_eq_cstr(name, "mul_overflow")) {
        return lower_overflow_op(c, expr, ty);
    }
    if (oc_str_eq_cstr(name, "bit_cast")) {
        const OcType *from = expr_type(c, args[0]);
        OcValId v = lower_expr_as(c, args[0], from);
        OcSlotId tmp = oc_ir_slot_new(c->fn, OC_STR_LIT(".bits"), from);
        oc_ir_emit_slot_store(c->fn, c->cur_bb, tmp, v);
        const OcType *fpty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)from, true);
        const OcType *tpty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)ty, false);
        OcValId a = oc_ir_emit_slot_addr(c->fn, c->cur_bb, fpty, tmp);
        a = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, tpty, a);
        return oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_LOAD, ty, a);
    }
    if (oc_str_eq_cstr(name, "memcpy") || oc_str_eq_cstr(name, "memset")) {
        bool cpy = oc_str_eq_cstr(name, "memcpy");
        const OcType *dty = expr_type(c, args[0]);
        if (dty->kind == OC_TY_PTR && dty->as.ptr.elem->kind == OC_TY_ARRAY) {
            dty = oc_type_slice((OcTypeTable *)c->types, dty->as.ptr.elem->as.array.elem, true);
        }
        const OcType *elem = dty->as.ptr.elem;
        uint64_t es = 0, ea = 0;
        (void)oc_type_layout((OcType *)elem, &es, &ea);
        OcValId d = lower_expr_as(c, args[0], dty);
        OcValId dptr = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_SLICE_PTR,
                                        oc_type_many_ptr((OcTypeTable *)c->types, (OcType *)elem, true), d);
        OcValId dlen = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_SLICE_LEN, c->types->ty_usize, d);
        const OcType *bytes_mut = oc_type_many_ptr((OcTypeTable *)c->types, c->types->ty_u8, true);
        const OcType *bytes = oc_type_many_ptr((OcTypeTable *)c->types, c->types->ty_u8, false);
        const OcType *usz = c->types->ty_usize;
        if (cpy) {
            const OcType *sty = oc_type_slice((OcTypeTable *)c->types, (OcType *)elem, false);
            OcValId s = lower_expr_as(c, args[1], sty);
            OcValId sptr = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_SLICE_PTR,
                                            oc_type_many_ptr((OcTypeTable *)c->types, (OcType *)elem, false), s);
            OcValId slen = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_SLICE_LEN, usz, s);
            OcBlockId bad = oc_ir_block_new(c->fn, OC_STR_LIT("memcpy.len"));
            OcBlockId go = oc_ir_block_new(c->fn, OC_STR_LIT("memcpy.go"));
            oc_ir_emit_br_cond(c->fn, c->cur_bb, bin(c, OC_IR_CMP_NE, c->types->ty_bool, dlen, slen),
                               bad, NULL, 0, go, NULL, 0);
            c->cur_bb = bad;
            emit_panic(c, OC_STR_LIT("'@memcpy' slices have different lengths"));
            c->cur_bb = go;
            const OcType *ps[3] = { bytes_mut, bytes, usz };
            ensure_c_extern(c, "memmove", ps, 3u, bytes_mut);
            OcValId nb = bin(c, OC_IR_WRAP_MUL, usz, dlen, oc_ir_emit_const_int(c->fn, c->cur_bb, usz, es));
            OcBlockId do_copy = oc_ir_block_new(c->fn, OC_STR_LIT("memcpy.run"));
            OcBlockId copy_done = oc_ir_block_new(c->fn, OC_STR_LIT("memcpy.done"));
            OcValId z = oc_ir_emit_const_int(c->fn, c->cur_bb, usz, 0u);
            oc_ir_emit_br_cond(c->fn, c->cur_bb, bin(c, OC_IR_CMP_NE, c->types->ty_bool, nb, z),
                               do_copy, NULL, 0, copy_done, NULL, 0);
            c->cur_bb = do_copy;
            OcValId cargs[3] = { oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, bytes_mut, dptr),
                                 oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, bytes, sptr), nb };
            (void)emit_call_inst(c, OC_STR_LIT("memmove"), bytes_mut, cargs, 3u);
            oc_ir_emit_br(c->fn, c->cur_bb, copy_done, NULL, 0);
            c->cur_bb = copy_done;
            return OC_VAL_INVALID;
        }
        OcValId v = lower_expr_as(c, args[1], elem);
        if (es == 1u && (oc_type_is_int(elem) || elem->kind == OC_TY_BOOL)) {
            const OcType *ps[3] = { bytes_mut, c->types->ty_i32, usz };
            ensure_c_extern(c, "memset", ps, 3u, bytes_mut);
            OcBlockId do_set = oc_ir_block_new(c->fn, OC_STR_LIT("memset.run"));
            OcBlockId set_done = oc_ir_block_new(c->fn, OC_STR_LIT("memset.done"));
            OcValId z = oc_ir_emit_const_int(c->fn, c->cur_bb, usz, 0u);
            oc_ir_emit_br_cond(c->fn, c->cur_bb, bin(c, OC_IR_CMP_NE, c->types->ty_bool, dlen, z),
                               do_set, NULL, 0, set_done, NULL, 0);
            c->cur_bb = do_set;
            OcValId bv = oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, c->types->ty_u8, v);
            OcValId cargs[3] = { oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, bytes_mut, dptr),
                                 oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, c->types->ty_i32, bv), dlen };
            (void)emit_call_inst(c, OC_STR_LIT("memset"), bytes_mut, cargs, 3u);
            oc_ir_emit_br(c->fn, c->cur_bb, set_done, NULL, 0);
            c->cur_bb = set_done;
            return OC_VAL_INVALID;
        }
        /* Other element types: store `v` into each element */
        OcSlotId islot = oc_ir_slot_new(c->fn, OC_STR_LIT(".i"), usz);
        oc_ir_emit_slot_store(c->fn, c->cur_bb, islot, oc_ir_emit_const_int(c->fn, c->cur_bb, usz, 0u));
        OcBlockId cond_bb = oc_ir_block_new(c->fn, OC_STR_LIT("memset.cond"));
        OcBlockId body_bb = oc_ir_block_new(c->fn, OC_STR_LIT("memset.body"));
        OcBlockId exit_bb = oc_ir_block_new(c->fn, OC_STR_LIT("memset.end"));
        oc_ir_emit_br(c->fn, c->cur_bb, cond_bb, NULL, 0);
        c->cur_bb = cond_bb;
        OcValId i = oc_ir_emit_slot_load(c->fn, c->cur_bb, usz, islot);
        oc_ir_emit_br_cond(c->fn, c->cur_bb, bin(c, OC_IR_CMP_LT, c->types->ty_bool, i, dlen),
                           body_bb, NULL, 0, exit_bb, NULL, 0);
        c->cur_bb = body_bb;
        const OcType *eptr = oc_type_ptr((OcTypeTable *)c->types, (OcType *)elem, true);
        OcValId ad = bin(c, OC_IR_INDEX_ADDR, eptr, dptr, i);
        emit_store_at(c, ad, v, elem);
        oc_ir_emit_slot_store(c->fn, c->cur_bb, islot,
                              bin(c, OC_IR_WRAP_ADD, usz, i, oc_ir_emit_const_int(c->fn, c->cur_bb, usz, 1u)));
        oc_ir_emit_br(c->fn, c->cur_bb, cond_bb, NULL, 0);
        c->cur_bb = exit_bb;
        return OC_VAL_INVALID;
    }
    return OC_VAL_INVALID;
}

/* --- Program Entry --- */

static OcValId call_os_fn(OcLowerCtx *c, const char *name, const OcType *ret, const OcValId *args, size_t n) {
    OcStr sym = make_prefixed_symbol_name(&c->ir->arena, c->os_prefix, oc_str_from_cstr(name));
    return emit_call_inst(c, sym, ret, args, n);
}

static void store_os_global(OcLowerCtx *c, const char *name, OcValId v) {
    const OcSymbol *g = oc_scope_lookup_local(c->os_scope, oc_str_from_cstr(name));
    if (g == NULL || !oc_static_is_global_var(g)) return;
    emit_store_at(c, static_addr(c, g), v, g->type);
}

/* `main(argc: i32, argv: ?[*][*]u8) -> i32`, calling the user's `main` lowered as `user_name` */
static void lower_entry_wrapper(OcLowerCtx *c, const OcType *fty, OcStr user_name) {
    const OcTypeTable *tt = c->types;
    const OcType *argv_ty = oc_type_optional((OcTypeTable *)tt,
        oc_type_many_ptr((OcTypeTable *)tt, oc_type_many_ptr((OcTypeTable *)tt, tt->ty_u8, false), false));
    const OcType *ptypes[2] = { tt->ty_i32, argv_ty };
    OcIrFn *w = oc_ir_fn_new(c->ir, OC_STR_LIT("main"), ptypes, 2u, tt->ty_i32, false, OC_STR_LIT(""));
    w->source = c->cur_source;
    OcBlockId entry = oc_ir_block_new(w, OC_STR_LIT("entry"));
    OcValId argc = oc_ir_block_add_param(w, entry, tt->ty_i32);
    OcValId argv = oc_ir_block_add_param(w, entry, argv_ty);
    c->fn = w;
    c->cur_bb = entry;
    if (c->os_scope != NULL) {
        store_os_global(c, "entry_argc", argc);
        store_os_global(c, "entry_argv", argv);
    }
    OcValId uargs[1];
    size_t un = 0;
    if (fty->as.fn_type.param_count == 1u && c->os_scope != NULL) {
        uargs[un++] = call_os_fn(c, "args", fty->as.fn_type.params[0], NULL, 0u);
    }
    const OcType *ret = fty->as.fn_type.ret_type;
    OcValId r = emit_call_inst(c, user_name, ret, uargs, un);
    OcValId zero = oc_ir_emit_const_int(w, c->cur_bb, tt->ty_i32, 0u);
    if (ret->kind == OC_TY_VOID) {
        oc_ir_emit_ret(w, c->cur_bb, zero);
        return;
    }
    if (ret->kind != OC_TY_ERROR_UNION) {
        oc_ir_emit_ret(w, c->cur_bb, r);
        return;
    }
    OcValId is_err = oc_ir_emit_unary(w, c->cur_bb, OC_IR_ERR_IS_ERR, tt->ty_bool, r);
    OcBlockId err_bb = oc_ir_block_new(w, OC_STR_LIT("entry.err"));
    OcBlockId ok_bb = oc_ir_block_new(w, OC_STR_LIT("entry.ok"));
    oc_ir_emit_br_cond(w, c->cur_bb, is_err, err_bb, NULL, 0, ok_bb, NULL, 0);
    c->cur_bb = err_bb;
    OcValId e = oc_ir_emit_unary(w, c->cur_bb, OC_IR_ERR_UNWRAP_ERR, tt->ty_any_error, r);
    OcValId status = c->os_scope != NULL ? call_os_fn(c, "report_main_error", tt->ty_i32, &e, 1u)
                                         : oc_ir_emit_const_int(w, c->cur_bb, tt->ty_i32, 1u);
    oc_ir_emit_ret(w, c->cur_bb, status);
    c->cur_bb = ok_bb;
    if (ret->as.error_union.ok_type->kind == OC_TY_VOID) {
        oc_ir_emit_ret(w, c->cur_bb, oc_ir_emit_const_int(w, c->cur_bb, tt->ty_i32, 0u));
    } else {
        OcValId v = oc_ir_emit_unary(w, c->cur_bb, OC_IR_ERR_UNWRAP_OK, tt->ty_i32, r);
        oc_ir_emit_ret(w, c->cur_bb, v);
    }
}

/* --- Function & Module Lowering --- */

/* `@link("name")` on an extern declaration: the program links `-lname` */
static void collect_link_attrs(OcLowerCtx *c, const OcItem *item) {
    for (size_t a = 0; a < item->attr_count; a++) {
        const OcAttr *attr = &item->attrs[a];
        if (!oc_str_eq_cstr(attr->name.name, "link") || attr->arg_count != 1 ||
            attr->args[0]->kind != OC_EXPR_STRING_LIT) {
            continue;
        }
        OcStr text = attr->args[0]->as.lit_text; /* quoted; sema checked it has no escapes */
        if (text.len < 2u) continue;
        OcStr lib = oc_str_from_parts(text.data + 1, text.len - 2u);
        bool seen = false;
        for (size_t i = 0; i < c->ir->link_lib_count; i++) {
            if (oc_str_eq_cstr(lib, c->ir->link_libs[i])) seen = true;
        }
        if (seen) continue;
        if (c->ir->link_lib_count == c->ir->link_lib_cap) {
            size_t cap = c->ir->link_lib_cap == 0 ? 4u : c->ir->link_lib_cap * 2u;
            const char **grown = (const char **)realloc((void *)c->ir->link_libs, cap * sizeof(char *));
            OC_ASSERT(grown != NULL);
            c->ir->link_libs = grown;
            c->ir->link_lib_cap = cap;
        }
        c->ir->link_libs[c->ir->link_lib_count++] = oc_arena_strdup_n(&c->ir->arena, lib.data, lib.len);
    }
}

/* One call argument, converted to its parameter type; past the fixed parameters of a C
 * variadic function, C's default promotions apply (small integers and bool to 32 bits, f32
 * to f64) */
static OcValId lower_call_arg(OcLowerCtx *c, const OcType *fty, size_t i, const OcExpr *arg) {
    bool is_fn = fty != NULL && fty->kind == OC_TY_FN;
    if (is_fn && i < fty->as.fn_type.param_count) {
        return lower_expr_as(c, arg, fty->as.fn_type.params[i]);
    }
    OcValId v = lower_expr_as(c, arg, NULL);
    if (!is_fn || !fty->as.fn_type.is_variadic || v == OC_VAL_INVALID) return v;
    const OcType *t = c->fn->values[v].type;
    const OcType *promoted = NULL;
    if (t->kind == OC_TY_F32) {
        promoted = c->types->ty_f64;
    } else if (t->kind == OC_TY_BOOL || t->kind == OC_TY_I8 || t->kind == OC_TY_I16 ||
               t->kind == OC_TY_U8 || t->kind == OC_TY_U16) {
        promoted = (t->kind == OC_TY_U8 || t->kind == OC_TY_U16) ? c->types->ty_u32 : c->types->ty_i32;
    }
    return promoted != NULL ? oc_ir_emit_unary(c->fn, c->cur_bb, OC_IR_CAST, promoted, v) : v;
}

static void lower_fn_item_ex(OcLowerCtx *c, const OcItem *item, const OcStructInfo *owner_struct,
                             OcStr symbol_name, const OcType *impl_self_type) {
    const OcType *fty = oc_sema_item_type(c->sema, item);
    if (fty == NULL || fty->kind != OC_TY_FN) return;

    OcStr fn_name = item->as.fn_decl.name.name;
    /* The C runtime calls `main(argc, argv)` and reads an exit status. Unless the user's `main`
     * is exactly `fn main() -> i32` in a program without std.os, lower it under another name
     * and add an entry that records argc / argv, passes `args`, and turns the result into a
     * status (see lower_entry_wrapper) */
    bool void_main = c->lowering_root && owner_struct == NULL && item->kind == OC_ITEM_FN &&
                     symbol_name.len == 0 && oc_str_eq_cstr(fn_name, "main") &&
                     (fty->as.fn_type.param_count > 0u || fty->as.fn_type.ret_type->kind != OC_TY_I32 ||
                      c->os_scope != NULL);
    if (symbol_name.len > 0) {
        fn_name = symbol_name;
    } else if (void_main) {
        fn_name = OC_STR_LIT("__oc_main");
    } else if (owner_struct != NULL) {
        fn_name = make_method_symbol_name(&c->ir->arena, owner_struct->module_prefix,
                                          struct_mangled_name(owner_struct), fn_name);
    } else if (item->kind != OC_ITEM_EXTERN_FN && !item->as.fn_decl.is_export) {
        fn_name = make_prefixed_symbol_name(&c->ir->arena, c->cur_module_prefix, fn_name);
    }
    if (item->kind == OC_ITEM_EXTERN_FN) {
        collect_link_attrs(c, item);
    }

    /* Deduplicate extern C declarations shared across multiple modules */
    if (item->kind == OC_ITEM_EXTERN_FN) {
        for (size_t i = 0; i < c->ir->fn_count; i++) {
            if (c->ir->fns[i]->is_extern && oc_str_eq(c->ir->fns[i]->name, fn_name)) {
                return;
            }
        }
    }

    OcSelfKind self_kind = OC_SELF_NONE;
    if ((owner_struct != NULL || impl_self_type != NULL) && item->as.fn_decl.param_count > 0 &&
        item->as.fn_decl.params[0].is_self) {
        self_kind = item->as.fn_decl.params[0].self_kind;
    }
    bool has_self = (self_kind != OC_SELF_NONE);
    bool self_is_ptr = (self_kind == OC_SELF_REF || self_kind == OC_SELF_MUT_REF);

    size_t sig_pc = fty->as.fn_type.param_count;
    size_t total_pc = sig_pc + (has_self ? 1u : 0u);
    const OcType **ptypes = NULL;
    const OcType *self_param_ty = NULL;

    if (total_pc > 0) {
        ptypes = (const OcType **)malloc(total_pc * sizeof(const OcType *));
        OC_ASSERT(ptypes != NULL);
        size_t dst = 0;
        if (has_self) {
            const OcType *st = impl_self_type != NULL ? impl_self_type : owner_struct->self_type;
            if (st == NULL) {
                OcSymbol *ssym = oc_scope_lookup(c->cur_module_scope, owner_struct->name);
                st = ssym != NULL ? ssym->type : c->types->ty_i32;
            }
            if (self_kind == OC_SELF_MUT_REF) {
                self_param_ty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)st, true);
            } else if (self_kind == OC_SELF_REF) {
                self_param_ty = oc_type_ptr((OcTypeTable *)c->types, (OcType *)st, false);
            } else {
                self_param_ty = st;
            }
            ptypes[dst++] = self_param_ty;
        }
        for (size_t i = 0; i < sig_pc; i++) {
            ptypes[dst++] = fty->as.fn_type.params[i];
        }
    }

    OcIrFn *fn = oc_ir_fn_new(c->ir, fn_name, ptypes, total_pc,
                              fty->as.fn_type.ret_type,
                              item->kind == OC_ITEM_EXTERN_FN,
                              item->as.fn_decl.abi);
    free(ptypes);
    fn->source = c->cur_source;

    if (item->kind == OC_ITEM_EXTERN_FN || item->as.fn_decl.body == NULL) {
        return;
    }

    c->fn = fn;
    c->cur_struct = owner_struct;
    c->cur_self_slot = OC_SLOT_INVALID;
    c->cur_self_type = NULL;
    c->cur_self_is_ptr = false;
    c->var_count = 0;
    c->defer_count = 0;
    c->loop_count = 0;
    c->scope_depth = 1u;

    OcBlockId entry = oc_ir_block_new(fn, OC_STR_LIT("entry"));
    c->cur_bb = entry;

    /* Add entry block parameters and store into initial parameter slots (promoted by mem2reg at -O1) */
    size_t p_idx = 0;
    for (size_t i = 0; i < item->as.fn_decl.param_count; i++) {
        const OcParam *p = &item->as.fn_decl.params[i];
        const OcType *pt = fn->param_types[p_idx];
        OcValId pval = oc_ir_block_add_param(fn, entry, pt);
        p_idx++;

        if (p->is_self) {
            OcSlotId slot = oc_ir_slot_new(fn, OC_STR_LIT("self"), pt);
            oc_ir_emit_slot_store(fn, entry, slot, pval);
            c->cur_self_slot = slot;
            c->cur_self_type = pt;
            c->cur_self_is_ptr = self_is_ptr;
            lower_push_var(c, OC_STR_LIT("self"), slot, pt);
        } else if (!oc_str_eq_cstr(p->name.name, "_")) {
            OcSlotId slot = oc_ir_slot_new(fn, p->name.name, pt);
            oc_ir_emit_slot_store(fn, entry, slot, pval);
            lower_push_var(c, p->name.name, slot, pt);
        }
    }

    lower_block_body(c, item->as.fn_decl.body);

    /* Ensure trailing block is terminated */
    if (!oc_ir_block_is_terminated(fn, c->cur_bb)) {
        emit_defers_down_to(c, 1u, false);
        if (!oc_ir_block_is_terminated(fn, c->cur_bb)) {
            if (fn->ret_type->kind == OC_TY_VOID) {
                oc_ir_emit_ret(fn, c->cur_bb, OC_VAL_INVALID);
            } else if (fn->ret_type->kind == OC_TY_ERROR_UNION &&
                       fn->ret_type->as.error_union.ok_type->kind == OC_TY_VOID) {
                OcValId z = oc_ir_emit_const_int(fn, c->cur_bb, c->types->ty_u8, 0u);
                OcValId okv = oc_ir_emit_unary(fn, c->cur_bb, OC_IR_ERR_OK, fn->ret_type, z);
                oc_ir_emit_ret(fn, c->cur_bb, okv);
            } else {
                oc_ir_emit_unreachable(fn, c->cur_bb);
            }
        }
    }


    c->var_count = 0;
    c->defer_count = 0;
    c->loop_count = 0;
    c->scope_depth = 0;

    if (void_main) {
        lower_entry_wrapper(c, fty, fn_name);
        c->fn = fn;
    }
}

static void lower_fn_item(OcLowerCtx *c, const OcItem *item, const OcStructInfo *owner_struct) {
    lower_fn_item_ex(c, item, owner_struct, OC_STR_LIT(""), NULL);
}

static void lower_ast_items(OcLowerCtx *ctx, const OcModule *ast_mod,
                            OcScope *mod_scope, OcStr mod_prefix) {
    ctx->ast_mod = ast_mod;
    ctx->cur_module_scope = mod_scope;
    ctx->cur_module_prefix = mod_prefix;

    for (size_t i = 0; i < ast_mod->item_count; i++) {
        const OcItem *item = ast_mod->items[i];
        if ((item->kind == OC_ITEM_FN || item->kind == OC_ITEM_EXTERN_FN) &&
            item->as.fn_decl.generic_param_count == 0) {
            lower_fn_item(ctx, item, NULL);
        } else if (item->kind == OC_ITEM_STRUCT &&
                   item->as.struct_decl.generic_param_count == 0) {
            const OcType *st = oc_sema_item_type(ctx->sema, item);
            if (st != NULL && st->kind == OC_TY_STRUCT) {
                const OcStructInfo *si = st->as.struct_info;
                for (size_t m = 0; m < si->method_count; m++) {
                    if (si->methods[m].is_generic) continue;
                    lower_fn_item(ctx, si->methods[m].item, si);
                }
            }
        }
    }
}

static void lower_instantiated_fns(OcLowerCtx *ctx, const OcSemaResult *sema) {
    for (size_t i = 0; i < sema->inst_fn_count; i++) {
        const OcInstFnEntry *e = &sema->inst_fns[i];
        ctx->cur_source = e->source;
        ctx->cur_module_scope = e->mod_scope;
        ctx->cur_module_prefix = e->mod_prefix;
        lower_fn_item_ex(ctx, e->item, e->owner_struct, e->symbol_name, e->self_type);
    }
    /* Vtables of the `*dyn` coercions the program makes */
    if (sema->vtable_count > 0) {
        ctx->ir->vtables = OC_ARENA_NEW_ARRAY(&ctx->ir->arena, OcIrVtable, sema->vtable_count);
        OC_ASSERT(ctx->ir->vtables != NULL);
        for (size_t i = 0; i < sema->vtable_count; i++) {
            const OcVtableInfo *vt = sema->vtables[i];
            ctx->ir->vtables[i] = (OcIrVtable){
                .label = vt->label, .entries = vt->entries, .entry_count = vt->entry_count
            };
        }
        ctx->ir->vtable_count = sema->vtable_count;
    }
}

bool oc_ir_lower_module(const OcModule *ast_mod, const OcSemaResult *sema,
                        OcDiagEngine *diag, OcIrModule *out_ir) {
    OC_ASSERT(ast_mod != NULL && sema != NULL && out_ir != NULL);
    oc_ir_module_init(out_ir, ast_mod->source, &sema->types);

    OcLowerCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.sema = sema;
    ctx.types = &sema->types;
    ctx.diag = diag;
    ctx.ir = out_ir;
    ctx.cur_source = ast_mod->source;
    oc_static_env_init(&ctx.statics, out_ir, sema, diag);

    ctx.lowering_root = true;
    lower_ast_items(&ctx, ast_mod, sema->module_scope, OC_STR_LIT(""));
    ctx.lowering_root = false;
    lower_instantiated_fns(&ctx, sema);

    oc_static_env_finish(&ctx.statics);
    free(ctx.vars);
    free(ctx.defers);
    free(ctx.loops);

    return oc_ir_verify_module(out_ir, diag);
}

bool oc_ir_lower_program(const OcProgram *prog, const OcSemaResult *sema,
                         OcDiagEngine *diag, OcIrModule *out_ir) {
    OC_ASSERT(prog != NULL && prog->module_count > 0 && sema != NULL && out_ir != NULL);
    const OcLoadedModule *root = &prog->modules[prog->root_index];
    oc_ir_module_init(out_ir, root->source, &sema->types);

    OcLowerCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.sema = sema;
    ctx.types = &sema->types;
    ctx.diag = diag;
    ctx.ir = out_ir;
    oc_static_env_init(&ctx.statics, out_ir, sema, diag);
    for (size_t m = 0; m < prog->module_count; m++) {
        if (strcmp(prog->modules[m].module_name, "std.os") == 0) {
            ctx.os_scope = sema->module_scopes[m];
            ctx.os_prefix = oc_str_from_cstr(prog->modules[m].symbol_prefix);
        }
    }

    for (size_t m = 0; m < prog->module_count; m++) {
        OcScope *ms = (sema->module_scopes != NULL && m < sema->module_scope_count)
            ? sema->module_scopes[m]
            : sema->module_scope;
        ctx.cur_source = prog->modules[m].source;
        ctx.lowering_root = (m == prog->root_index);
        lower_ast_items(&ctx, &prog->modules[m].ast, ms,
                        oc_str_from_cstr(prog->modules[m].symbol_prefix));
    }
    ctx.lowering_root = false;
    lower_instantiated_fns(&ctx, sema);

    oc_static_env_finish(&ctx.statics);
    free(ctx.vars);
    free(ctx.defers);
    free(ctx.loops);

    return oc_ir_verify_module(out_ir, diag);
}
