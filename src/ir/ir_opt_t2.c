#include "ir/ir_opt.h"

#include <limits.h>
#include <string.h>

/* =========================================================================
 * Tier 2 Pass A: Sparse Conditional Constant Propagation (SCCP)
 *   Wegman-Zadeck optimistic lattice over CFG edges + block parameters.
 * ========================================================================= */

typedef enum {
    SCCP_TOP = 0,
    SCCP_CONST_INT,
    SCCP_CONST_BOOL,
    SCCP_BOTTOM
} SccpState;

typedef struct {
    SccpState state;
    uint64_t int_val;
    bool bool_val;
} SccpLattice;

typedef struct {
    OcBlockId from;
    bool is_false_edge;
    OcBlockId to;
} SccpEdge;

typedef struct {
    OcIrFn *fn;
    SccpLattice *lat;
    bool *block_exec;
    bool *edge_true_exec;
    bool *edge_false_exec;

    SccpEdge *cfg_wl;
    size_t cfg_head;
    size_t cfg_tail;
    size_t cfg_cap;

    OcValId *ssa_wl;
    size_t ssa_head;
    size_t ssa_tail;
    size_t ssa_cap;
    bool *in_ssa_wl;
} SccpCtx;

static void sccp_push_edge(SccpCtx *s, OcBlockId from, bool is_false, OcBlockId to) {
    if (to >= s->fn->block_count || s->fn->blocks[to].removed) return;
    bool *flag = is_false ? &s->edge_false_exec[from] : &s->edge_true_exec[from];
    if (*flag) return;
    *flag = true;
    if (s->cfg_tail >= s->cfg_cap) {
        size_t nc = s->cfg_cap == 0 ? 32u : s->cfg_cap * 2u;
        s->cfg_wl = (SccpEdge *)realloc(s->cfg_wl, nc * sizeof(SccpEdge));
        OC_ASSERT(s->cfg_wl != NULL);
        s->cfg_cap = nc;
    }
    s->cfg_wl[s->cfg_tail++] = (SccpEdge){ .from = from, .is_false_edge = is_false, .to = to };
}

static void sccp_push_val(SccpCtx *s, OcValId v) {
    if (v == OC_VAL_INVALID || v >= s->fn->val_count || s->in_ssa_wl[v]) return;
    s->in_ssa_wl[v] = true;
    if (s->ssa_tail >= s->ssa_cap) {
        size_t nc = s->ssa_cap == 0 ? 64u : s->ssa_cap * 2u;
        s->ssa_wl = (OcValId *)realloc(s->ssa_wl, nc * sizeof(OcValId));
        OC_ASSERT(s->ssa_wl != NULL);
        s->ssa_cap = nc;
    }
    s->ssa_wl[s->ssa_tail++] = v;
}

static SccpLattice sccp_meet(SccpLattice a, SccpLattice b) {
    if (a.state == SCCP_TOP) return b;
    if (b.state == SCCP_TOP) return a;
    if (a.state == SCCP_BOTTOM || b.state == SCCP_BOTTOM) {
        return (SccpLattice){ .state = SCCP_BOTTOM };
    }
    if (a.state == b.state) {
        if (a.state == SCCP_CONST_INT && a.int_val == b.int_val) return a;
        if (a.state == SCCP_CONST_BOOL && a.bool_val == b.bool_val) return a;
    }
    return (SccpLattice){ .state = SCCP_BOTTOM };
}

static bool sccp_lat_eq(SccpLattice a, SccpLattice b) {
    if (a.state != b.state) return false;
    if (a.state == SCCP_CONST_INT) return a.int_val == b.int_val;
    if (a.state == SCCP_CONST_BOOL) return a.bool_val == b.bool_val;
    return true;
}

static void sccp_update_val(SccpCtx *s, OcValId v, SccpLattice next) {
    if (v == OC_VAL_INVALID || v >= s->fn->val_count) return;
    SccpLattice merged = sccp_meet(s->lat[v], next);
    if (!sccp_lat_eq(s->lat[v], merged)) {
        s->lat[v] = merged;
        sccp_push_val(s, v);
    }
}

static SccpLattice sccp_eval_inst(const SccpCtx *s, const OcIrInst *inst) {
    switch (inst->op) {
        case OC_IR_CONST_INT:
            return (SccpLattice){
                .state = SCCP_CONST_INT,
                .int_val = oc_ir_opt_mask_int(inst->type, inst->imm_u64)
            };
        case OC_IR_CONST_BOOL:
            return (SccpLattice){
                .state = SCCP_CONST_BOOL,
                .bool_val = inst->imm_bool
            };
        case OC_IR_COPY:
            return s->lat[inst->op0];

        case OC_IR_LOG_NOT: {
            SccpLattice a = s->lat[inst->op0];
            if (a.state == SCCP_CONST_BOOL) {
                return (SccpLattice){ .state = SCCP_CONST_BOOL, .bool_val = !a.bool_val };
            }
            return a.state == SCCP_TOP ? a : (SccpLattice){ .state = SCCP_BOTTOM };
        }

        case OC_IR_NEG:
        case OC_IR_BIT_NOT: {
            if (!oc_type_is_int(inst->type)) return (SccpLattice){ .state = SCCP_BOTTOM };
            SccpLattice a = s->lat[inst->op0];
            if (a.state == SCCP_TOP) return a;
            if (a.state != SCCP_CONST_INT) return (SccpLattice){ .state = SCCP_BOTTOM };
            uint64_t r = (inst->op == OC_IR_NEG) ? (uint64_t)(0u - a.int_val) : (~a.int_val);
            return (SccpLattice){
                .state = SCCP_CONST_INT,
                .int_val = oc_ir_opt_mask_int(inst->type, r)
            };
        }

        case OC_IR_CAST: {
            SccpLattice a = s->lat[inst->op0];
            if (a.state == SCCP_TOP) return a;
            if (a.state == SCCP_CONST_INT && oc_type_is_int(inst->type)) {
                const OcType *src_ty = s->fn->values[inst->op0].type;
                uint64_t v = oc_type_is_signed_int(src_ty)
                    ? (uint64_t)oc_ir_opt_sext_int(src_ty, a.int_val)
                    : oc_ir_opt_mask_int(src_ty, a.int_val);
                return (SccpLattice){
                    .state = SCCP_CONST_INT,
                    .int_val = oc_ir_opt_mask_int(inst->type, v)
                };
            }
            if (a.state == SCCP_CONST_BOOL && oc_type_is_int(inst->type)) {
                return (SccpLattice){
                    .state = SCCP_CONST_INT,
                    .int_val = a.bool_val ? 1u : 0u
                };
            }
            return (SccpLattice){ .state = SCCP_BOTTOM };
        }

        case OC_IR_ADD:
        case OC_IR_SUB:
        case OC_IR_MUL:
        case OC_IR_DIV:
        case OC_IR_MOD:
        case OC_IR_WRAP_ADD:
        case OC_IR_WRAP_SUB:
        case OC_IR_WRAP_MUL:
        case OC_IR_BIT_AND:
        case OC_IR_BIT_OR:
        case OC_IR_BIT_XOR:
        case OC_IR_SHL:
        case OC_IR_SHR: {
            if (!oc_type_is_int(inst->type)) return (SccpLattice){ .state = SCCP_BOTTOM };
            SccpLattice a = s->lat[inst->op0];
            SccpLattice b = s->lat[inst->op1];
            /* Absorbing elements: x * 0 == 0, x & 0 == 0 even if x is BOTTOM */
            if ((inst->op == OC_IR_MUL || inst->op == OC_IR_WRAP_MUL || inst->op == OC_IR_BIT_AND) &&
                ((a.state == SCCP_CONST_INT && a.int_val == 0u) ||
                 (b.state == SCCP_CONST_INT && b.int_val == 0u))) {
                return (SccpLattice){ .state = SCCP_CONST_INT, .int_val = 0u };
            }
            if (a.state == SCCP_BOTTOM || b.state == SCCP_BOTTOM) {
                return (SccpLattice){ .state = SCCP_BOTTOM };
            }
            if (a.state == SCCP_TOP || b.state == SCCP_TOP) {
                return (SccpLattice){ .state = SCCP_TOP };
            }
            if (a.state != SCCP_CONST_INT || b.state != SCCP_CONST_INT) {
                return (SccpLattice){ .state = SCCP_BOTTOM };
            }

            bool is_signed = oc_type_is_signed_int(inst->type);
            int64_t sa = oc_ir_opt_sext_int(inst->type, a.int_val);
            int64_t sb = oc_ir_opt_sext_int(inst->type, b.int_val);
            uint64_t ua = oc_ir_opt_mask_int(inst->type, a.int_val);
            uint64_t ub = oc_ir_opt_mask_int(inst->type, b.int_val);
            uint64_t out = 0;

            switch (inst->op) {
                case OC_IR_ADD:
                case OC_IR_WRAP_ADD: out = ua + ub; break;
                case OC_IR_SUB:
                case OC_IR_WRAP_SUB: out = ua - ub; break;
                case OC_IR_MUL:
                case OC_IR_WRAP_MUL: out = ua * ub; break;
                case OC_IR_DIV:
                    if (ub == 0 || (is_signed && sa == INT64_MIN && sb == -1)) {
                        return (SccpLattice){ .state = SCCP_BOTTOM };
                    }
                    out = is_signed ? (uint64_t)(sa / sb) : (ua / ub);
                    break;
                case OC_IR_MOD:
                    if (ub == 0 || (is_signed && sa == INT64_MIN && sb == -1)) {
                        return (SccpLattice){ .state = SCCP_BOTTOM };
                    }
                    out = is_signed ? (uint64_t)(sa % sb) : (ua % ub);
                    break;
                case OC_IR_BIT_AND: out = ua & ub; break;
                case OC_IR_BIT_OR:  out = ua | ub; break;
                case OC_IR_BIT_XOR: out = ua ^ ub; break;
                case OC_IR_SHL:
                    if (ub >= 64u) return (SccpLattice){ .state = SCCP_BOTTOM };
                    out = ua << ub;
                    break;
                case OC_IR_SHR:
                    if (ub >= 64u) return (SccpLattice){ .state = SCCP_BOTTOM };
                    out = is_signed ? (uint64_t)(sa >> ub) : (ua >> ub);
                    break;
                default:
                    return (SccpLattice){ .state = SCCP_BOTTOM };
            }
            return (SccpLattice){
                .state = SCCP_CONST_INT,
                .int_val = oc_ir_opt_mask_int(inst->type, out)
            };
        }

        case OC_IR_CMP_EQ:
        case OC_IR_CMP_NE:
        case OC_IR_CMP_LT:
        case OC_IR_CMP_LE:
        case OC_IR_CMP_GT:
        case OC_IR_CMP_GE: {
            SccpLattice a = s->lat[inst->op0];
            SccpLattice b = s->lat[inst->op1];
            if (a.state == SCCP_BOTTOM || b.state == SCCP_BOTTOM) {
                return (SccpLattice){ .state = SCCP_BOTTOM };
            }
            if (a.state == SCCP_TOP || b.state == SCCP_TOP) {
                return (SccpLattice){ .state = SCCP_TOP };
            }
            if (a.state == SCCP_CONST_BOOL && b.state == SCCP_CONST_BOOL) {
                bool r = (inst->op == OC_IR_CMP_EQ) ? (a.bool_val == b.bool_val)
                                                    : (a.bool_val != b.bool_val);
                return (SccpLattice){ .state = SCCP_CONST_BOOL, .bool_val = r };
            }
            if (a.state == SCCP_CONST_INT && b.state == SCCP_CONST_INT) {
                const OcType *op_ty = s->fn->values[inst->op0].type;
                bool r = false;
                if (oc_type_is_signed_int(op_ty)) {
                    int64_t sa = oc_ir_opt_sext_int(op_ty, a.int_val);
                    int64_t sb = oc_ir_opt_sext_int(op_ty, b.int_val);
                    switch (inst->op) {
                        case OC_IR_CMP_EQ: r = (sa == sb); break;
                        case OC_IR_CMP_NE: r = (sa != sb); break;
                        case OC_IR_CMP_LT: r = (sa < sb); break;
                        case OC_IR_CMP_LE: r = (sa <= sb); break;
                        case OC_IR_CMP_GT: r = (sa > sb); break;
                        case OC_IR_CMP_GE: r = (sa >= sb); break;
                        default: break;
                    }
                } else {
                    uint64_t ua = oc_ir_opt_mask_int(op_ty, a.int_val);
                    uint64_t ub = oc_ir_opt_mask_int(op_ty, b.int_val);
                    switch (inst->op) {
                        case OC_IR_CMP_EQ: r = (ua == ub); break;
                        case OC_IR_CMP_NE: r = (ua != ub); break;
                        case OC_IR_CMP_LT: r = (ua < ub); break;
                        case OC_IR_CMP_LE: r = (ua <= ub); break;
                        case OC_IR_CMP_GT: r = (ua > ub); break;
                        case OC_IR_CMP_GE: r = (ua >= ub); break;
                        default: break;
                    }
                }
                return (SccpLattice){ .state = SCCP_CONST_BOOL, .bool_val = r };
            }
            return (SccpLattice){ .state = SCCP_BOTTOM };
        }

        default:
            return (SccpLattice){ .state = SCCP_BOTTOM };
    }
}

static void sccp_visit_inst(SccpCtx *s, OcBlockId bid, const OcIrInst *inst) {
    if (inst->is_dead) return;
    if (inst->op == OC_IR_BR) {
        sccp_push_edge(s, bid, false, inst->br_true.target);
        /* Also re-propagate branch args if target is already executable */
        if (s->edge_true_exec[bid]) {
            const OcIrBlock *dst = &s->fn->blocks[inst->br_true.target];
            for (size_t i = 0; i < inst->br_true.arg_count && i < dst->param_count; i++) {
                sccp_update_val(s, dst->params[i], s->lat[inst->br_true.args[i]]);
            }
        }
        return;
    }
    if (inst->op == OC_IR_BR_COND) {
        SccpLattice c = s->lat[inst->op0];
        if (c.state == SCCP_CONST_BOOL) {
            if (c.bool_val) {
                sccp_push_edge(s, bid, false, inst->br_true.target);
                const OcIrBlock *dst = &s->fn->blocks[inst->br_true.target];
                for (size_t i = 0; i < inst->br_true.arg_count && i < dst->param_count; i++) {
                    sccp_update_val(s, dst->params[i], s->lat[inst->br_true.args[i]]);
                }
            } else {
                sccp_push_edge(s, bid, true, inst->br_false.target);
                const OcIrBlock *dst = &s->fn->blocks[inst->br_false.target];
                for (size_t i = 0; i < inst->br_false.arg_count && i < dst->param_count; i++) {
                    sccp_update_val(s, dst->params[i], s->lat[inst->br_false.args[i]]);
                }
            }
        } else if (c.state == SCCP_BOTTOM) {
            sccp_push_edge(s, bid, false, inst->br_true.target);
            sccp_push_edge(s, bid, true, inst->br_false.target);
            const OcIrBlock *dt = &s->fn->blocks[inst->br_true.target];
            for (size_t i = 0; i < inst->br_true.arg_count && i < dt->param_count; i++) {
                sccp_update_val(s, dt->params[i], s->lat[inst->br_true.args[i]]);
            }
            const OcIrBlock *df = &s->fn->blocks[inst->br_false.target];
            for (size_t i = 0; i < inst->br_false.arg_count && i < df->param_count; i++) {
                sccp_update_val(s, df->params[i], s->lat[inst->br_false.args[i]]);
            }
        }
        return;
    }
    if (inst->result != OC_VAL_INVALID) {
        SccpLattice res = sccp_eval_inst(s, inst);
        sccp_update_val(s, inst->result, res);
    }
}

bool oc_ir_pass_sccp(OcIrFn *fn, const OcTypeTable *types, OcIrOptStats *stats) {
    if (fn == NULL || fn->is_extern || fn->block_count == 0 || fn->val_count == 0) {
        return false;
    }

    SccpCtx s;
    memset(&s, 0, sizeof(s));
    s.fn = fn;
    s.lat = (SccpLattice *)calloc(fn->val_count, sizeof(SccpLattice));
    s.block_exec = (bool *)calloc(fn->block_count, sizeof(bool));
    s.edge_true_exec = (bool *)calloc(fn->block_count, sizeof(bool));
    s.edge_false_exec = (bool *)calloc(fn->block_count, sizeof(bool));
    s.in_ssa_wl = (bool *)calloc(fn->val_count, sizeof(bool));
    OC_ASSERT(s.lat && s.block_exec && s.edge_true_exec && s.edge_false_exec && s.in_ssa_wl);

    /* Entry block is executable; function parameters are BOTTOM (unknown caller args) */
    s.block_exec[0] = true;
    for (size_t p = 0; p < fn->blocks[0].param_count; p++) {
        OcValId pv = fn->blocks[0].params[p];
        s.lat[pv].state = SCCP_BOTTOM;
    }
    for (size_t i = 0; i < fn->blocks[0].inst_count; i++) {
        sccp_visit_inst(&s, 0u, &fn->blocks[0].insts[i]);
    }

    /* Fixed-point worklist propagation */
    while (s.cfg_head < s.cfg_tail || s.ssa_head < s.ssa_tail) {
        while (s.cfg_head < s.cfg_tail) {
            SccpEdge e = s.cfg_wl[s.cfg_head++];
            const OcIrBlock *from_blk = &fn->blocks[e.from];
            const OcIrInst *term = &from_blk->insts[from_blk->inst_count - 1u];
            const OcIrBranch *br = e.is_false_edge ? &term->br_false : &term->br_true;
            const OcIrBlock *dst = &fn->blocks[e.to];

            for (size_t i = 0; i < br->arg_count && i < dst->param_count; i++) {
                sccp_update_val(&s, dst->params[i], s.lat[br->args[i]]);
            }

            if (!s.block_exec[e.to]) {
                s.block_exec[e.to] = true;
                for (size_t i = 0; i < dst->inst_count; i++) {
                    sccp_visit_inst(&s, e.to, &dst->insts[i]);
                }
            }
        }

        while (s.ssa_head < s.ssa_tail) {
            OcValId v = s.ssa_wl[s.ssa_head++];
            s.in_ssa_wl[v] = false;

            /* Re-evaluate all executable instructions that use `v` */
            for (size_t b = 0; b < fn->block_count; b++) {
                if (!s.block_exec[b] || fn->blocks[b].removed) continue;
                const OcIrBlock *blk = &fn->blocks[b];
                for (size_t i = 0; i < blk->inst_count; i++) {
                    const OcIrInst *inst = &blk->insts[i];
                    if (inst->is_dead) continue;
                    bool uses_v = (inst->op0 == v || inst->op1 == v);
                    if (!uses_v) {
                        for (size_t a = 0; a < inst->br_true.arg_count; a++) {
                            if (inst->br_true.args[a] == v) { uses_v = true; break; }
                        }
                    }
                    if (!uses_v) {
                        for (size_t a = 0; a < inst->br_false.arg_count; a++) {
                            if (inst->br_false.args[a] == v) { uses_v = true; break; }
                        }
                    }
                    if (uses_v) {
                        sccp_visit_inst(&s, (OcBlockId)b, inst);
                    }
                }
            }
        }
    }

    /* Apply discovered constants & branch simplifications */
    bool changed = false;
    size_t orig_val_count = fn->val_count;
    OcValId *repl = (OcValId *)malloc((orig_val_count + 64u) * sizeof(OcValId));
    size_t repl_cap = orig_val_count + 64u;
    OC_ASSERT(repl != NULL);
    for (size_t v = 0; v < repl_cap; v++) repl[v] = (OcValId)v;

    for (size_t v = 0; v < orig_val_count; v++) {
        if (fn->values[v].is_dead) continue;
        if (s.lat[v].state != SCCP_CONST_INT && s.lat[v].state != SCCP_CONST_BOOL) continue;

        /* Skip instructions that are already literal constants */
        if (fn->values[v].def_kind == OC_VAL_INST) {
            const OcIrBlock *db = &fn->blocks[fn->values[v].def_block];
            if (db->removed) continue;
            OcIrOp dop = db->insts[fn->values[v].def_index].op;
            if (dop == OC_IR_CONST_INT || dop == OC_IR_CONST_BOOL) continue;
        } else if (fn->values[v].def_block == 0u) {
            continue;
        }

        OcValId cval = (s.lat[v].state == SCCP_CONST_INT)
            ? oc_ir_opt_insert_entry_const_int(fn, fn->values[v].type, s.lat[v].int_val)
            : oc_ir_opt_insert_entry_const_bool(fn, types->ty_bool, s.lat[v].bool_val);

        if (fn->val_count > repl_cap) {
            size_t old_cap = repl_cap;
            repl_cap = fn->val_count + 32u;
            repl = (OcValId *)realloc(repl, repl_cap * sizeof(OcValId));
            for (size_t k = old_cap; k < repl_cap; k++) repl[k] = (OcValId)k;
        }
        repl[v] = cval;
        changed = true;
        if (stats != NULL) stats->sccp_constants++;
    }

    /* Fold constant br_cond terminators */
    for (size_t b = 0; b < fn->block_count; b++) {
        OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed || !s.block_exec[b] || blk->inst_count == 0) continue;
        OcIrInst *term = &blk->insts[blk->inst_count - 1u];
        if (term->op == OC_IR_BR_COND && term->op0 < orig_val_count &&
            s.lat[term->op0].state == SCCP_CONST_BOOL) {
            bool take_true = s.lat[term->op0].bool_val;
            term->op = OC_IR_BR;
            term->op0 = OC_VAL_INVALID;
            if (take_true) {
                oc_ir_branch_free(&term->br_false);
            } else {
                oc_ir_branch_free(&term->br_true);
                term->br_true = term->br_false;
                oc_ir_branch_init(&term->br_false, OC_BLOCK_INVALID);
            }
            changed = true;
        }
    }

    if (changed) {
        oc_ir_opt_rewrite_uses(fn, repl);
        oc_ir_fn_reindex_defs(fn);
    }

    free(repl);
    free(s.lat);
    free(s.block_exec);
    free(s.edge_true_exec);
    free(s.edge_false_exec);
    free(s.cfg_wl);
    free(s.ssa_wl);
    free(s.in_ssa_wl);
    return changed;
}

/* =========================================================================
 * Tier 2 Pass B: Value-Range / Interval Analysis & Static Check Elision
 *   Tracks integer intervals [lo, hi], non-negativity, non-zero, non-null,
 *   and symbolic upper bounds (a < b) across CFG edges and loops to elide
 *   provably safe BOUNDS_CHECK, NULL_CHECK, and DIV_ZERO_CHECK instructions.
 * ========================================================================= */

#define OC_VR_MAX_REL 64u

typedef struct {
    bool has_lo;
    bool has_hi;
    int64_t lo;
    int64_t hi;
    bool non_neg;
    bool non_zero;
    bool non_null;
} VrValFact;

typedef struct {
    OcValId lhs;
    OcValId rhs; /* Proves lhs < rhs (strict) */
} VrLtRel;

typedef struct {
    VrValFact *vals;
    size_t val_count;
    VrLtRel rels[OC_VR_MAX_REL];
    size_t rel_count;
} VrEnv;

static void vr_env_init(VrEnv *env, const OcIrFn *fn) {
    env->val_count = fn->val_count;
    env->vals = (VrValFact *)calloc(fn->val_count > 0 ? fn->val_count : 1u, sizeof(VrValFact));
    OC_ASSERT(env->vals != NULL);
    env->rel_count = 0;

    for (size_t v = 0; v < fn->val_count; v++) {
        const OcType *t = fn->values[v].type;
        if (t != NULL && oc_type_is_unsigned_int(t)) {
            env->vals[v].non_neg = true;
            env->vals[v].has_lo = true;
            env->vals[v].lo = 0;
            if (t->kind == OC_TY_U8)  { env->vals[v].has_hi = true; env->vals[v].hi = 255; }
            if (t->kind == OC_TY_U16) { env->vals[v].has_hi = true; env->vals[v].hi = 65535; }
            if (t->kind == OC_TY_U32) { env->vals[v].has_hi = true; env->vals[v].hi = INT64_C(4294967295); }
        }
    }
}

static void vr_env_free(VrEnv *env) {
    free(env->vals);
    env->vals = NULL;
    env->val_count = 0;
    env->rel_count = 0;
}

static void vr_env_copy(VrEnv *dst, const VrEnv *src) {
    if (dst->val_count != src->val_count) {
        free(dst->vals);
        dst->val_count = src->val_count;
        dst->vals = (VrValFact *)malloc((src->val_count > 0 ? src->val_count : 1u) * sizeof(VrValFact));
        OC_ASSERT(dst->vals != NULL);
    }
    if (src->val_count > 0) {
        memcpy(dst->vals, src->vals, src->val_count * sizeof(VrValFact));
    }
    dst->rel_count = src->rel_count;
    if (src->rel_count > 0) {
        memcpy(dst->rels, src->rels, src->rel_count * sizeof(VrLtRel));
    }
}

static void vr_add_lt(VrEnv *env, OcValId lhs, OcValId rhs) {
    if (lhs == OC_VAL_INVALID || rhs == OC_VAL_INVALID) return;
    for (size_t i = 0; i < env->rel_count; i++) {
        if (env->rels[i].lhs == lhs && env->rels[i].rhs == rhs) return;
    }
    if (env->rel_count < OC_VR_MAX_REL) {
        env->rels[env->rel_count++] = (VrLtRel){ .lhs = lhs, .rhs = rhs };
    }
}

static const OcIrInst *vr_def_inst(const OcIrFn *fn, OcValId v);

static bool vr_vals_equiv(const OcIrFn *fn, OcValId a, OcValId b) {
    if (a == b) return true;
    const OcIrInst *da = vr_def_inst(fn, a);
    const OcIrInst *db = vr_def_inst(fn, b);
    if (da == NULL || db == NULL || da->op != db->op) return false;
    if (da->op == OC_IR_SLICE_LEN && da->op0 == db->op0) return true;
    if (da->op == OC_IR_CONST_INT && da->imm_u64 == db->imm_u64) return true;
    return false;
}

static bool vr_has_lt(const OcIrFn *fn, const VrEnv *env, OcValId lhs, OcValId rhs) {
    for (size_t i = 0; i < env->rel_count; i++) {
        if (vr_vals_equiv(fn, env->rels[i].lhs, lhs) &&
            vr_vals_equiv(fn, env->rels[i].rhs, rhs)) {
            return true;
        }
    }
    return false;
}

static void vr_tighten_lo(VrValFact *f, int64_t lo) {
    if (!f->has_lo || lo > f->lo) {
        f->has_lo = true;
        f->lo = lo;
    }
    if (f->lo >= 0) f->non_neg = true;
    if (f->lo > 0) f->non_zero = true;
}

static void vr_tighten_hi(VrValFact *f, int64_t hi) {
    if (!f->has_hi || hi < f->hi) {
        f->has_hi = true;
        f->hi = hi;
    }
    if (f->hi < 0) f->non_zero = true;
}

static const OcIrInst *vr_def_inst(const OcIrFn *fn, OcValId v) {
    if (v == OC_VAL_INVALID || v >= fn->val_count) return NULL;
    const OcIrValue *val = &fn->values[v];
    if (val->is_dead || val->def_kind != OC_VAL_INST) return NULL;
    const OcIrBlock *blk = &fn->blocks[val->def_block];
    if (blk->removed || val->def_index >= blk->inst_count) return NULL;
    const OcIrInst *inst = &blk->insts[val->def_index];
    return inst->is_dead ? NULL : inst;
}

/* Refine `env` along branch edge where `cond_val` evaluates to `is_true`. */
static void vr_refine_edge(const OcIrFn *fn, VrEnv *env, OcValId cond_val, bool is_true) {
    const OcIrInst *c = vr_def_inst(fn, cond_val);
    if (c == NULL) return;

    /* Unwrap LOG_NOT by flipping `is_true` */
    while (c != NULL && c->op == OC_IR_LOG_NOT) {
        is_true = !is_true;
        cond_val = c->op0;
        c = vr_def_inst(fn, cond_val);
    }
    if (c == NULL) return;

    /* Optional null guard: `opt.is_some p` */
    if (c->op == OC_IR_OPT_IS_SOME && is_true && c->op0 < env->val_count) {
        env->vals[c->op0].non_null = true;
        return;
    }

    /* Comparisons */
    if (c->op >= OC_IR_CMP_EQ && c->op <= OC_IR_CMP_GE &&
        c->op0 < env->val_count && c->op1 < env->val_count) {
        OcIrOp eff_op = c->op;
        if (!is_true) {
            switch (c->op) {
                case OC_IR_CMP_EQ: eff_op = OC_IR_CMP_NE; break;
                case OC_IR_CMP_NE: eff_op = OC_IR_CMP_EQ; break;
                case OC_IR_CMP_LT: eff_op = OC_IR_CMP_GE; break;
                case OC_IR_CMP_LE: eff_op = OC_IR_CMP_GT; break;
                case OC_IR_CMP_GT: eff_op = OC_IR_CMP_LE; break;
                case OC_IR_CMP_GE: eff_op = OC_IR_CMP_LT; break;
                default: break;
            }
        }

        OcValId a = c->op0;
        OcValId b = c->op1;
        VrValFact fa = env->vals[a];
        VrValFact fb = env->vals[b];

        switch (eff_op) {
            case OC_IR_CMP_LT: /* a < b */
                vr_add_lt(env, a, b);
                if (fb.has_hi && fb.hi > INT64_MIN) vr_tighten_hi(&env->vals[a], fb.hi - 1);
                if (fa.has_lo && fa.lo < INT64_MAX) vr_tighten_lo(&env->vals[b], fa.lo + 1);
                break;
            case OC_IR_CMP_LE: /* a <= b */
                if (fb.has_hi) vr_tighten_hi(&env->vals[a], fb.hi);
                if (fa.has_lo) vr_tighten_lo(&env->vals[b], fa.lo);
                break;
            case OC_IR_CMP_GT: /* a > b  <=>  b < a */
                vr_add_lt(env, b, a);
                if (fb.has_lo && fb.lo < INT64_MAX) vr_tighten_lo(&env->vals[a], fb.lo + 1);
                if (fa.has_hi && fa.hi > INT64_MIN) vr_tighten_hi(&env->vals[b], fa.hi - 1);
                break;
            case OC_IR_CMP_GE: /* a >= b */
                if (fb.has_lo) vr_tighten_lo(&env->vals[a], fb.lo);
                if (fa.has_hi) vr_tighten_hi(&env->vals[b], fa.hi);
                break;
            case OC_IR_CMP_NE: /* a != b */
                if (fb.has_lo && fb.has_hi && fb.lo == 0 && fb.hi == 0) {
                    env->vals[a].non_zero = true;
                }
                if (fa.has_lo && fa.has_hi && fa.lo == 0 && fa.hi == 0) {
                    env->vals[b].non_zero = true;
                }
                break;
            case OC_IR_CMP_EQ: /* a == b */
                if (fb.has_lo && fb.has_hi && fb.lo == fb.hi) {
                    vr_tighten_lo(&env->vals[a], fb.lo);
                    vr_tighten_hi(&env->vals[a], fb.hi);
                }
                if (fa.has_lo && fa.has_hi && fa.lo == fa.hi) {
                    vr_tighten_lo(&env->vals[b], fa.lo);
                    vr_tighten_hi(&env->vals[b], fa.hi);
                }
                break;
            default:
                break;
        }
    }
}

/* Intersect two predecessor environments (sound join for merge blocks). */
static void vr_env_join(const OcIrFn *fn, VrEnv *dst, const VrEnv *a, const VrEnv *b) {
    for (size_t v = 0; v < dst->val_count; v++) {
        VrValFact fa = a->vals[v];
        VrValFact fb = b->vals[v];
        VrValFact r;
        memset(&r, 0, sizeof(r));
        if (fa.has_lo && fb.has_lo) {
            r.has_lo = true;
            r.lo = fa.lo < fb.lo ? fa.lo : fb.lo;
        }
        if (fa.has_hi && fb.has_hi) {
            r.has_hi = true;
            r.hi = fa.hi > fb.hi ? fa.hi : fb.hi;
        }
        r.non_neg = fa.non_neg && fb.non_neg;
        r.non_zero = fa.non_zero && fb.non_zero;
        r.non_null = fa.non_null && fb.non_null;
        dst->vals[v] = r;
    }
    dst->rel_count = 0;
    for (size_t i = 0; i < a->rel_count; i++) {
        if (vr_has_lt(fn, b, a->rels[i].lhs, a->rels[i].rhs)) {
            vr_add_lt(dst, a->rels[i].lhs, a->rels[i].rhs);
        }
    }
}

/* Transfer an instruction's known value-range / non-null properties into `env`. */
static void vr_transfer_inst(const OcIrFn *fn, VrEnv *env, const OcIrInst *inst) {
    if (inst->is_dead || inst->result == OC_VAL_INVALID || inst->result >= env->val_count) return;
    VrValFact *rf = &env->vals[inst->result];

    switch (inst->op) {
        case OC_IR_CONST_INT: {
            const OcType *t = inst->type;
            if (oc_type_is_signed_int(t)) {
                int64_t sv = oc_ir_opt_sext_int(t, inst->imm_u64);
                rf->has_lo = true; rf->lo = sv;
                rf->has_hi = true; rf->hi = sv;
                rf->non_neg = (sv >= 0);
                rf->non_zero = (sv != 0);
            } else {
                uint64_t uv = oc_ir_opt_mask_int(t, inst->imm_u64);
                rf->non_neg = true;
                rf->non_zero = (uv != 0u);
                if (uv <= (uint64_t)INT64_MAX) {
                    rf->has_lo = true; rf->lo = (int64_t)uv;
                    rf->has_hi = true; rf->hi = (int64_t)uv;
                }
            }
            break;
        }
        case OC_IR_COPY:
            if (inst->op0 < env->val_count) {
                *rf = env->vals[inst->op0];
            }
            break;
        case OC_IR_OPT_SOME:
            rf->non_null = true;
            break;
        case OC_IR_SLICE_LEN:
            rf->non_neg = true;
            rf->has_lo = true;
            rf->lo = 0;
            break;
        case OC_IR_BIT_AND:
            if (inst->op0 < env->val_count && inst->op1 < env->val_count) {
                VrValFact f0 = env->vals[inst->op0];
                VrValFact f1 = env->vals[inst->op1];
                if (f1.has_lo && f1.has_hi && f1.lo == f1.hi && f1.lo >= 0) {
                    vr_tighten_lo(rf, 0);
                    vr_tighten_hi(rf, f1.hi);
                } else if (f0.has_lo && f0.has_hi && f0.lo == f0.hi && f0.lo >= 0) {
                    vr_tighten_lo(rf, 0);
                    vr_tighten_hi(rf, f0.hi);
                }
            }
            break;
        case OC_IR_CAST:
            if (inst->op0 < env->val_count) {
                const OcType *st = fn->values[inst->op0].type;
                VrValFact f0 = env->vals[inst->op0];
                if (oc_type_is_unsigned_int(st) && oc_type_is_int(inst->type)) {
                    if (f0.has_lo) vr_tighten_lo(rf, f0.lo);
                    if (f0.has_hi && f0.hi >= 0) vr_tighten_hi(rf, f0.hi);
                    rf->non_neg = true;
                } else if (oc_type_is_signed_int(st) && oc_type_is_int(inst->type) && f0.non_neg) {
                    if (f0.has_lo) vr_tighten_lo(rf, f0.lo);
                    if (f0.has_hi) vr_tighten_hi(rf, f0.hi);
                }
                if (f0.non_null && inst->type->kind == OC_TY_OPTIONAL) {
                    rf->non_null = true;
                }
            }
            break;
        case OC_IR_ADD:
            if (inst->op0 < env->val_count && inst->op1 < env->val_count) {
                VrValFact f0 = env->vals[inst->op0];
                VrValFact f1 = env->vals[inst->op1];
                if (f0.has_lo && f1.has_lo && f0.lo >= 0 && f1.lo >= 0 &&
                    f0.lo <= INT64_MAX - f1.lo) {
                    vr_tighten_lo(rf, f0.lo + f1.lo);
                }
                if (f0.has_hi && f1.has_hi && f0.hi >= 0 && f1.hi >= 0 &&
                    f0.hi <= INT64_MAX - f1.hi) {
                    vr_tighten_hi(rf, f0.hi + f1.hi);
                }
            }
            break;
        default:
            break;
    }
}

/* Detects monotonic non-negative loop induction parameters: bHeader(p) with init >= 0 & step = p + k (k >= 0). */
static void vr_detect_loop_induction(const OcIrFn *fn, OcBlockId bid, VrEnv *env,
                                     const bool *is_backedge_from) {
    const OcIrBlock *blk = &fn->blocks[bid];
    for (size_t pi = 0; pi < blk->param_count; pi++) {
        OcValId pval = blk->params[pi];
        if (!oc_type_is_int(fn->values[pval].type)) continue;
        if (env->vals[pval].non_neg) continue;

        bool saw_entry = false;
        bool entry_non_neg = true;
        bool backedges_ok = true;

        for (size_t pb = 0; pb < fn->block_count; pb++) {
            const OcIrBlock *pblk = &fn->blocks[pb];
            if (pblk->removed || pblk->inst_count == 0) continue;
            const OcIrInst *term = &pblk->insts[pblk->inst_count - 1u];
            const OcIrBranch *brs[2] = { NULL, NULL };
            size_t bc = 0;
            if (term->op == OC_IR_BR && term->br_true.target == bid) {
                brs[bc++] = &term->br_true;
            } else if (term->op == OC_IR_BR_COND) {
                if (term->br_true.target == bid) brs[bc++] = &term->br_true;
                if (term->br_false.target == bid) brs[bc++] = &term->br_false;
            }
            for (size_t k = 0; k < bc; k++) {
                OcValId arg = brs[k]->args[pi];
                if (!is_backedge_from[pb]) {
                    saw_entry = true;
                    const OcIrInst *ai = vr_def_inst(fn, arg);
                    bool non_neg = (arg < env->val_count && env->vals[arg].non_neg);
                    if (!non_neg && ai != NULL && ai->op == OC_IR_CONST_INT) {
                        non_neg = oc_type_is_unsigned_int(ai->type) ||
                                  oc_ir_opt_sext_int(ai->type, ai->imm_u64) >= 0;
                    }
                    if (!non_neg) entry_non_neg = false;
                } else {
                    /* Backedge argument must be `pval + positive_const` or `pval` itself */
                    if (arg == pval) continue;
                    const OcIrInst *step = vr_def_inst(fn, arg);
                    bool ok_step = false;
                    if (step != NULL && step->op == OC_IR_ADD && step->op0 == pval) {
                        const OcIrInst *c = vr_def_inst(fn, step->op1);
                        if (c != NULL && c->op == OC_IR_CONST_INT &&
                            oc_ir_opt_sext_int(c->type, c->imm_u64) > 0) {
                            ok_step = true;
                        }
                    }
                    if (!ok_step) backedges_ok = false;
                }
            }
        }

        if (saw_entry && entry_non_neg && backedges_ok) {
            vr_tighten_lo(&env->vals[pval], 0);
        }
    }
}

bool oc_ir_pass_value_range(OcIrFn *fn, OcIrOptStats *stats) {
    if (fn == NULL || fn->is_extern || fn->block_count == 0 || fn->val_count == 0) {
        return false;
    }

    /* Compute RPO & reachability */
    size_t nb = fn->block_count;
    bool *vis = (bool *)calloc(nb, sizeof(bool));
    OcBlockId *post = (OcBlockId *)malloc(nb * sizeof(OcBlockId));
    OcBlockId *rpo = (OcBlockId *)malloc(nb * sizeof(OcBlockId));
    uint32_t *rpo_idx = (uint32_t *)malloc(nb * sizeof(uint32_t));
    OC_ASSERT(vis && post && rpo && rpo_idx);
    for (size_t i = 0; i < nb; i++) rpo_idx[i] = UINT32_MAX;

    /* Simple iterative/recursive postorder DFS */
    size_t pc = 0;
    {
        /* Stack-based DFS avoids recursion limits */
        typedef struct { OcBlockId b; uint8_t step; } DfsFrame;
        DfsFrame *stk = (DfsFrame *)malloc(nb * sizeof(DfsFrame));
        OC_ASSERT(stk != NULL);
        size_t sp = 0;
        if (!fn->blocks[0].removed) {
            vis[0] = true;
            stk[sp++] = (DfsFrame){ .b = 0u, .step = 0u };
        }
        while (sp > 0) {
            DfsFrame *top = &stk[sp - 1u];
            const OcIrBlock *blk = &fn->blocks[top->b];
            OcBlockId next_b = OC_BLOCK_INVALID;
            if (blk->inst_count > 0) {
                const OcIrInst *term = &blk->insts[blk->inst_count - 1u];
                if (term->op == OC_IR_BR && top->step == 0u) {
                    top->step = 1u;
                    next_b = term->br_true.target;
                } else if (term->op == OC_IR_BR_COND) {
                    if (top->step == 0u) {
                        top->step = 1u;
                        next_b = term->br_true.target;
                    } else if (top->step == 1u) {
                        top->step = 2u;
                        next_b = term->br_false.target;
                    }
                }
            }
            if (next_b != OC_BLOCK_INVALID && next_b < nb && !fn->blocks[next_b].removed && !vis[next_b]) {
                vis[next_b] = true;
                stk[sp++] = (DfsFrame){ .b = next_b, .step = 0u };
            } else if (next_b == OC_BLOCK_INVALID) {
                post[pc++] = top->b;
                sp--;
            }
        }
        free(stk);
    }

    for (size_t i = 0; i < pc; i++) {
        rpo[i] = post[pc - 1u - i];
        rpo_idx[rpo[i]] = (uint32_t)i;
    }
    free(post);

    VrEnv *out_envs = (VrEnv *)calloc(nb, sizeof(VrEnv));
    bool *has_out = (bool *)calloc(nb, sizeof(bool));
    bool *is_backedge = (bool *)calloc(nb, sizeof(bool));
    OC_ASSERT(out_envs && has_out && is_backedge);

    bool changed = false;

    for (size_t r = 0; r < pc; r++) {
        OcBlockId b = rpo[r];
        OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed) continue;

        VrEnv env;
        vr_env_init(&env, fn);

        if (b != 0u) {
            bool have_pred = false;
            bool has_backedge = false;
            memset(is_backedge, 0, nb * sizeof(bool));

            /* First pass: detect backedges into `b` so loop-header params aren't over-specialized */
            for (size_t pb = 0; pb < nb; pb++) {
                if (!vis[pb] || fn->blocks[pb].removed || fn->blocks[pb].inst_count == 0) continue;
                const OcIrBlock *pblk = &fn->blocks[pb];
                const OcIrInst *term = &pblk->insts[pblk->inst_count - 1u];
                bool goes_to_b = (term->op == OC_IR_BR && term->br_true.target == b) ||
                                 (term->op == OC_IR_BR_COND &&
                                  (term->br_true.target == b || term->br_false.target == b));
                if (goes_to_b && (!has_out[pb] || rpo_idx[pb] >= rpo_idx[b])) {
                    is_backedge[pb] = true;
                    has_backedge = true;
                }
            }

            for (size_t pb = 0; pb < nb; pb++) {
                if (!vis[pb] || fn->blocks[pb].removed || fn->blocks[pb].inst_count == 0) continue;
                if (is_backedge[pb]) continue;
                const OcIrBlock *pblk = &fn->blocks[pb];
                const OcIrInst *term = &pblk->insts[pblk->inst_count - 1u];

                bool edges_to_b[2] = { false, false }; /* [0] = true/uncond, [1] = false */
                if (term->op == OC_IR_BR && term->br_true.target == b) {
                    edges_to_b[0] = true;
                } else if (term->op == OC_IR_BR_COND) {
                    if (term->br_true.target == b) edges_to_b[0] = true;
                    if (term->br_false.target == b) edges_to_b[1] = true;
                }
                if (!edges_to_b[0] && !edges_to_b[1]) continue;

                for (int e = 0; e < 2; e++) {
                    if (!edges_to_b[e]) continue;
                    VrEnv edge_env;
                    vr_env_init(&edge_env, fn);
                    vr_env_copy(&edge_env, &out_envs[pb]);

                    if (term->op == OC_IR_BR_COND) {
                        vr_refine_edge(fn, &edge_env, term->op0, e == 0);
                    }

                    /* Propagate argument facts into block parameters only on acyclic merges */
                    if (!has_backedge) {
                        const OcIrBranch *br = (e == 0) ? &term->br_true : &term->br_false;
                        for (size_t pi = 0; pi < blk->param_count && pi < br->arg_count; pi++) {
                            OcValId pval = blk->params[pi];
                            OcValId aval = br->args[pi];
                            if (pval < edge_env.val_count && aval < edge_env.val_count) {
                                edge_env.vals[pval] = edge_env.vals[aval];
                            }
                        }
                    }

                    if (!have_pred) {
                        vr_env_copy(&env, &edge_env);
                        have_pred = true;
                    } else {
                        VrEnv joined;
                        vr_env_init(&joined, fn);
                        vr_env_join(fn, &joined, &env, &edge_env);
                        vr_env_copy(&env, &joined);
                        vr_env_free(&joined);
                    }
                    vr_env_free(&edge_env);
                }
            }

            /* Detect non-negative loop induction parameters (e.g. `for i in 0..len`) */
            if (has_backedge) {
                vr_detect_loop_induction(fn, b, &env, is_backedge);
            }
        }

        /* Scan block instructions: propagate ranges & elide provably safe checks */
        for (size_t i = 0; i < blk->inst_count; i++) {
            OcIrInst *inst = &blk->insts[i];
            if (inst->is_dead) continue;

            if (inst->op == OC_IR_BOUNDS_CHECK &&
                inst->op0 < env.val_count && inst->op1 < env.val_count) {
                VrValFact idx_f = env.vals[inst->op0];
                VrValFact len_f = env.vals[inst->op1];
                bool non_neg = idx_f.non_neg || (idx_f.has_lo && idx_f.lo >= 0);
                bool lt_len = vr_has_lt(fn, &env, inst->op0, inst->op1);
                bool const_safe = (idx_f.has_hi && len_f.has_lo && idx_f.hi < len_f.lo);

                if (non_neg && (lt_len || const_safe)) {
                    inst->is_dead = true;
                    changed = true;
                    if (stats != NULL) stats->bounds_checks_elided++;
                    continue;
                }
                /* After a surviving bounds check, idx < len holds for subsequent uses! */
                vr_add_lt(&env, inst->op0, inst->op1);
                env.vals[inst->op0].non_neg = true;
            } else if (inst->op == OC_IR_NULL_CHECK && inst->op0 < env.val_count) {
                if (env.vals[inst->op0].non_null) {
                    inst->is_dead = true;
                    changed = true;
                    if (stats != NULL) stats->null_checks_elided++;
                    continue;
                }
                env.vals[inst->op0].non_null = true;
            } else if (inst->op == OC_IR_DIV_ZERO_CHECK && inst->op0 < env.val_count) {
                VrValFact df = env.vals[inst->op0];
                bool safe = df.non_zero ||
                            (df.has_lo && df.lo > 0) ||
                            (df.has_hi && df.hi < 0);
                if (safe) {
                    inst->is_dead = true;
                    changed = true;
                    if (stats != NULL) stats->div_checks_elided++;
                    continue;
                }
                env.vals[inst->op0].non_zero = true;
            } else {
                vr_transfer_inst(fn, &env, inst);
            }
        }

        vr_env_init(&out_envs[b], fn);
        vr_env_copy(&out_envs[b], &env);
        has_out[b] = true;
        vr_env_free(&env);
    }

    if (changed) {
        oc_ir_opt_compact_dead(fn);
    }

    for (size_t b = 0; b < nb; b++) {
        if (has_out[b]) vr_env_free(&out_envs[b]);
    }
    free(out_envs);
    free(has_out);
    free(is_backedge);
    free(vis);
    free(rpo);
    free(rpo_idx);
    return changed;
}
