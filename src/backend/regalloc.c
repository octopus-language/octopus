#include "backend/regalloc.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    OcValId val;
    uint32_t start;
    uint32_t end;
    bool crosses_call;
    bool crosses_div;
    bool crosses_var_shift;
    bool assigned;
    OcX64Reg reg;
} OcLiveInterval;

static bool is_const_int_val(const OcIrFn *fn, OcValId v) {
    if (v == OC_VAL_INVALID || v >= fn->val_count) return false;
    const OcIrValue *val = &fn->values[v];
    if (val->is_dead || val->def_kind != OC_VAL_INST) return false;
    const OcIrBlock *blk = &fn->blocks[val->def_block];
    if (blk->removed || val->def_index >= blk->inst_count) return false;
    return blk->insts[val->def_index].op == OC_IR_CONST_INT;
}

static void bitset_set(uint64_t *bits, size_t idx) {
    bits[idx / 64u] |= (UINT64_C(1) << (idx % 64u));
}

static bool bitset_get(const uint64_t *bits, size_t idx) {
    return (bits[idx / 64u] & (UINT64_C(1) << (idx % 64u))) != 0u;
}

static void bitset_clear(uint64_t *bits, size_t idx) {
    bits[idx / 64u] &= ~(UINT64_C(1) << (idx % 64u));
}

static uint32_t alloc_stack_bytes(uint32_t *cur_off, uint32_t size, uint32_t align) {
    if (align < 8u) align = 8u;
    if (size < 8u) size = 8u;
    uint32_t next = *cur_off + size;
    uint32_t rem = next % align;
    if (rem != 0u) next += (align - rem);
    *cur_off = next;
    return next;
}

static int cmp_interval_start(const void *a, const void *b) {
    const OcLiveInterval *ia = (const OcLiveInterval *)a;
    const OcLiveInterval *ib = (const OcLiveInterval *)b;
    if (ia->start != ib->start) return ia->start < ib->start ? -1 : 1;
    if (ia->end != ib->end) return ia->end < ib->end ? -1 : 1;
    return ia->val < ib->val ? -1 : (ia->val > ib->val ? 1 : 0);
}

static void compute_rpo(const OcIrFn *fn, OcBlockId **out_order, size_t *out_count) {
    size_t nb = fn->block_count;
    bool *vis = (bool *)calloc(nb, sizeof(bool));
    OcBlockId *post = (OcBlockId *)malloc(nb * sizeof(OcBlockId));
    OcBlockId *rpo = (OcBlockId *)malloc(nb * sizeof(OcBlockId));
    typedef struct { OcBlockId b; uint8_t step; } Frame;
    Frame *stk = (Frame *)malloc(nb * sizeof(Frame));
    OC_ASSERT(vis && post && rpo && stk);

    size_t sp = 0;
    size_t pc = 0;
    if (nb > 0 && !fn->blocks[0].removed) {
        vis[0] = true;
        stk[sp++] = (Frame){ .b = 0u, .step = 0u };
    }
    while (sp > 0) {
        Frame *top = &stk[sp - 1u];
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
            stk[sp++] = (Frame){ .b = next_b, .step = 0u };
        } else if (next_b == OC_BLOCK_INVALID) {
            post[pc++] = top->b;
            sp--;
        }
    }

    for (size_t i = 0; i < pc; i++) {
        rpo[i] = post[pc - 1u - i];
    }
    free(vis);
    free(post);
    free(stk);
    *out_order = rpo;
    *out_count = pc;
}

static bool reg_allowed_for_interval(OcX64Reg r, const OcLiveInterval *iv, const OcTargetInfo *target) {
    if (iv->crosses_call && !target->is_callee_saved[r]) {
        return false;
    }
    if (iv->crosses_div && r == OC_REG_RDX) {
        return false;
    }
    if (iv->crosses_var_shift && r == OC_REG_RCX) {
        return false;
    }
    return true;
}

void oc_regalloc_run(const OcIrFn *fn, const OcTargetInfo *target, OcRegAllocResult *out) {
    OC_ASSERT(fn != NULL && target != NULL && out != NULL);
    memset(out, 0, sizeof(*out));
    if (fn->is_extern || fn->block_count == 0) {
        return;
    }

    compute_rpo(fn, &out->block_order, &out->block_order_count);

    size_t nb = fn->block_count;
    size_t nv = fn->val_count;
    size_t ns = fn->slot_count;

    out->val_count = nv;
    out->val_locs = (OcValLoc *)calloc(nv > 0 ? nv : 1u, sizeof(OcValLoc));
    out->slot_count = ns;
    out->slot_offs = (uint32_t *)calloc(ns > 0 ? ns : 1u, sizeof(uint32_t));
    OC_ASSERT(out->val_locs && out->slot_offs);

    /* 1. Assign sequential program points to every block & instruction in RPO */
    uint32_t *bb_start = (uint32_t *)calloc(nb, sizeof(uint32_t));
    uint32_t *bb_end = (uint32_t *)calloc(nb, sizeof(uint32_t));
    uint32_t **inst_pos = (uint32_t **)calloc(nb, sizeof(uint32_t *));
    uint32_t *call_pts = NULL;
    size_t call_pt_count = 0, call_pt_cap = 0;
    uint32_t *div_pts = NULL;
    size_t div_pt_count = 0, div_pt_cap = 0;
    uint32_t *shift_pts = NULL;
    size_t shift_pt_count = 0, shift_pt_cap = 0;

    uint32_t pos = 0;
    uint32_t max_call_stack_args = 0;
    bool has_any_call = false;

    for (size_t r = 0; r < out->block_order_count; r++) {
        OcBlockId b = out->block_order[r];
        const OcIrBlock *blk = &fn->blocks[b];
        bb_start[b] = pos;
        pos += 2u;
        if (blk->inst_count > 0) {
            inst_pos[b] = (uint32_t *)malloc(blk->inst_count * sizeof(uint32_t));
            OC_ASSERT(inst_pos[b] != NULL);
            for (size_t i = 0; i < blk->inst_count; i++) {
                inst_pos[b][i] = pos;
                const OcIrInst *inst = &blk->insts[i];
                if (inst->op == OC_IR_CALL || inst->op == OC_IR_CALL_INDIRECT) {
                    has_any_call = true;
                    if (call_pt_count >= call_pt_cap) {
                        call_pt_cap = call_pt_cap == 0 ? 16u : call_pt_cap * 2u;
                        call_pts = (uint32_t *)realloc(call_pts, call_pt_cap * sizeof(uint32_t));
                    }
                    call_pts[call_pt_count++] = pos;
                    /* Estimate worst-case argument slots (each PAIR arg takes 2 regs, sret takes 1) */
                    uint32_t arg_slots = 0;
                    if (inst->result != OC_VAL_INVALID &&
                        oc_type_val_class(inst->type) == OC_VCLASS_AGGREGATE &&
                        oc_type_storage_size(inst->type) > 16u) {
                        arg_slots++;
                    }
                    for (size_t a = 0; a < inst->arg_count; a++) {
                        OcValClass vc = oc_type_val_class(fn->values[inst->args[a]].type);
                        arg_slots += (vc == OC_VCLASS_PAIR) ? 2u : 1u;
                    }
                    if (arg_slots > target->arg_gpr_count) {
                        uint32_t extra = (arg_slots - (uint32_t)target->arg_gpr_count) * 8u;
                        if (extra > max_call_stack_args) max_call_stack_args = extra;
                    }
                } else if (inst->op == OC_IR_DIV || inst->op == OC_IR_MOD) {
                    if (div_pt_count >= div_pt_cap) {
                        div_pt_cap = div_pt_cap == 0 ? 16u : div_pt_cap * 2u;
                        div_pts = (uint32_t *)realloc(div_pts, div_pt_cap * sizeof(uint32_t));
                    }
                    div_pts[div_pt_count++] = pos;
                } else if ((inst->op == OC_IR_SHL || inst->op == OC_IR_SHR) &&
                           !is_const_int_val(fn, inst->op1)) {
                    if (shift_pt_count >= shift_pt_cap) {
                        shift_pt_cap = shift_pt_cap == 0 ? 16u : shift_pt_cap * 2u;
                        shift_pts = (uint32_t *)realloc(shift_pts, shift_pt_cap * sizeof(uint32_t));
                    }
                    shift_pts[shift_pt_count++] = pos;
                }
                pos += 2u;
            }
        }
        bb_end[b] = pos > 0 ? pos - 1u : 0u;
    }

    /* 2. Exact backward dataflow liveness over SSA CFG */
    size_t words = (nv + 63u) / 64u;
    if (words == 0) words = 1u;
    uint64_t *live_in = (uint64_t *)calloc(nb * words, sizeof(uint64_t));
    uint64_t *live_out = (uint64_t *)calloc(nb * words, sizeof(uint64_t));
    uint64_t *b_use = (uint64_t *)calloc(nb * words, sizeof(uint64_t));
    uint64_t *b_def = (uint64_t *)calloc(nb * words, sizeof(uint64_t));
    OC_ASSERT(live_in && live_out && b_use && b_def);

    for (size_t r = 0; r < out->block_order_count; r++) {
        OcBlockId b = out->block_order[r];
        const OcIrBlock *blk = &fn->blocks[b];
        uint64_t *u = b_use + (size_t)b * words;
        uint64_t *d = b_def + (size_t)b * words;
        for (size_t p = 0; p < blk->param_count; p++) {
            bitset_set(d, blk->params[p]);
        }
        for (size_t i = 0; i < blk->inst_count; i++) {
            const OcIrInst *inst = &blk->insts[i];
            if (inst->is_dead) continue;
            if (inst->op0 != OC_VAL_INVALID && inst->op0 < nv && !bitset_get(d, inst->op0)) bitset_set(u, inst->op0);
            if (inst->op1 != OC_VAL_INVALID && inst->op1 < nv && !bitset_get(d, inst->op1)) bitset_set(u, inst->op1);
            for (size_t a = 0; a < inst->arg_count; a++) {
                if (inst->args[a] < nv && !bitset_get(d, inst->args[a])) bitset_set(u, inst->args[a]);
            }
            for (size_t a = 0; a < inst->br_true.arg_count; a++) {
                if (inst->br_true.args[a] < nv && !bitset_get(d, inst->br_true.args[a])) bitset_set(u, inst->br_true.args[a]);
            }
            for (size_t a = 0; a < inst->br_false.arg_count; a++) {
                if (inst->br_false.args[a] < nv && !bitset_get(d, inst->br_false.args[a])) bitset_set(u, inst->br_false.args[a]);
            }
            if (inst->result != OC_VAL_INVALID && inst->result < nv) {
                bitset_set(d, inst->result);
            }
        }
    }

    uint64_t *tmp_out = (uint64_t *)malloc(words * sizeof(uint64_t));
    uint64_t *tmp_in = (uint64_t *)malloc(words * sizeof(uint64_t));
    OC_ASSERT(tmp_out && tmp_in);

    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t r = out->block_order_count; r > 0; r--) {
            OcBlockId b = out->block_order[r - 1u];
            const OcIrBlock *blk = &fn->blocks[b];
            memset(tmp_out, 0, words * sizeof(uint64_t));

            if (blk->inst_count > 0) {
                const OcIrInst *term = &blk->insts[blk->inst_count - 1u];
                const OcIrBranch *brs[2] = { NULL, NULL };
                size_t bc = 0;
                if (term->op == OC_IR_BR) brs[bc++] = &term->br_true;
                else if (term->op == OC_IR_BR_COND) {
                    brs[bc++] = &term->br_true;
                    brs[bc++] = &term->br_false;
                }
                for (size_t k = 0; k < bc; k++) {
                    OcBlockId s = brs[k]->target;
                    if (s >= nb || fn->blocks[s].removed) continue;
                    const uint64_t *s_in = live_in + (size_t)s * words;
                    for (size_t w = 0; w < words; w++) tmp_out[w] |= s_in[w];
                    for (size_t p = 0; p < fn->blocks[s].param_count; p++) {
                        bitset_clear(tmp_out, fn->blocks[s].params[p]);
                    }
                    for (size_t a = 0; a < brs[k]->arg_count; a++) {
                        if (brs[k]->args[a] < nv) bitset_set(tmp_out, brs[k]->args[a]);
                    }
                }
            }

            const uint64_t *u = b_use + (size_t)b * words;
            const uint64_t *d = b_def + (size_t)b * words;
            for (size_t w = 0; w < words; w++) {
                tmp_in[w] = u[w] | (tmp_out[w] & ~d[w]);
            }
            for (size_t p = 0; p < blk->param_count; p++) {
                bitset_clear(tmp_in, blk->params[p]);
            }

            uint64_t *cur_out = live_out + (size_t)b * words;
            uint64_t *cur_in = live_in + (size_t)b * words;
            if (memcmp(cur_out, tmp_out, words * sizeof(uint64_t)) != 0 ||
                memcmp(cur_in, tmp_in, words * sizeof(uint64_t)) != 0) {
                memcpy(cur_out, tmp_out, words * sizeof(uint64_t));
                memcpy(cur_in, tmp_in, words * sizeof(uint64_t));
                changed = true;
            }
        }
    }

    /* 3. Compute [start, end] live intervals for scalar integer SSA values */
    uint32_t *iv_start = (uint32_t *)malloc((nv > 0 ? nv : 1u) * sizeof(uint32_t));
    uint32_t *iv_end = (uint32_t *)malloc((nv > 0 ? nv : 1u) * sizeof(uint32_t));
    OC_ASSERT(iv_start && iv_end);
    for (size_t v = 0; v < nv; v++) {
        iv_start[v] = UINT32_MAX;
        iv_end[v] = 0u;
    }

    for (size_t r = 0; r < out->block_order_count; r++) {
        OcBlockId b = out->block_order[r];
        const OcIrBlock *blk = &fn->blocks[b];

        /* Block params start at bb_start[b] */
        for (size_t p = 0; p < blk->param_count; p++) {
            OcValId v = blk->params[p];
            if (bb_start[b] < iv_start[v]) iv_start[v] = bb_start[b];
            if (bb_start[b] > iv_end[v]) iv_end[v] = bb_start[b];
        }

        /* Values live-out of `b` must remain live through bb_end[b] */
        const uint64_t *lo = live_out + (size_t)b * words;
        for (size_t v = 0; v < nv; v++) {
            if (bitset_get(lo, v)) {
                if (bb_start[b] < iv_start[v]) iv_start[v] = bb_start[b];
                if (bb_end[b] > iv_end[v]) iv_end[v] = bb_end[b];
            }
        }

        for (size_t i = 0; i < blk->inst_count; i++) {
            const OcIrInst *inst = &blk->insts[i];
            if (inst->is_dead) continue;
            uint32_t p = inst_pos[b][i];
            if (inst->result != OC_VAL_INVALID && inst->result < nv) {
                if (p < iv_start[inst->result]) iv_start[inst->result] = p;
                if (p > iv_end[inst->result]) iv_end[inst->result] = p;
            }
            if (inst->op0 != OC_VAL_INVALID && inst->op0 < nv && p > iv_end[inst->op0]) iv_end[inst->op0] = p;
            if (inst->op1 != OC_VAL_INVALID && inst->op1 < nv && p > iv_end[inst->op1]) iv_end[inst->op1] = p;
            for (size_t a = 0; a < inst->arg_count; a++) {
                if (inst->args[a] < nv && p > iv_end[inst->args[a]]) iv_end[inst->args[a]] = p;
            }
            for (size_t a = 0; a < inst->br_true.arg_count; a++) {
                if (inst->br_true.args[a] < nv && p > iv_end[inst->br_true.args[a]]) iv_end[inst->br_true.args[a]] = p;
            }
            for (size_t a = 0; a < inst->br_false.arg_count; a++) {
                if (inst->br_false.args[a] < nv && p > iv_end[inst->br_false.args[a]]) iv_end[inst->br_false.args[a]] = p;
            }
        }
    }

    /* 4. Allocate stack homes for non-promoted slots and non-GPR value classes */
    uint32_t stack_cur = 0;
    if (fn->ret_type != NULL &&
        oc_type_val_class(fn->ret_type) == OC_VCLASS_AGGREGATE &&
        oc_type_storage_size(fn->ret_type) > 16u) {
        out->sret_save_off = alloc_stack_bytes(&stack_cur, 8u, 8u);
    }
    for (size_t s = 0; s < ns; s++) {
        if (fn->slots[s].promoted) continue;
        uint64_t sz = oc_type_storage_size(fn->slots[s].type);
        if (sz == 0) sz = 8u;
        uint64_t al = 8u;
        uint64_t lsz = 0, lal = 1;
        if (oc_type_layout((OcType *)fn->slots[s].type, &lsz, &lal) && lal > al) {
            al = lal;
        }
        out->slot_offs[s] = alloc_stack_bytes(&stack_cur, (uint32_t)sz, (uint32_t)al);
    }

    OcLiveInterval *intervals = (OcLiveInterval *)malloc((nv > 0 ? nv : 1u) * sizeof(OcLiveInterval));
    OC_ASSERT(intervals != NULL);
    size_t iv_count = 0;

    for (size_t v = 0; v < nv; v++) {
        if (fn->values[v].is_dead || iv_start[v] == UINT32_MAX) continue;
        OcValClass vc = oc_type_val_class(fn->values[v].type);
        if (vc == OC_VCLASS_VOID) continue;

        if (vc != OC_VCLASS_INT) {
            uint32_t sz = (uint32_t)oc_type_storage_size(fn->values[v].type);
            uint32_t off = alloc_stack_bytes(&stack_cur, sz, 8u);
            out->val_locs[v] = (OcValLoc){
                .kind = OC_LOC_STACK,
                .reg = OC_REG_NONE,
                .stack_off = off,
                .size = sz
            };
            continue;
        }

        OcLiveInterval iv = {
            .val = (OcValId)v,
            .start = iv_start[v],
            .end = iv_end[v],
            .crosses_call = false,
            .crosses_div = false,
            .crosses_var_shift = false,
            .assigned = false,
            .reg = OC_REG_NONE
        };
        for (size_t c = 0; c < call_pt_count; c++) {
            if (iv.start < call_pts[c] && call_pts[c] <= iv.end) {
                iv.crosses_call = true;
                break;
            }
        }
        for (size_t d = 0; d < div_pt_count; d++) {
            if (iv.start < div_pts[d] && div_pts[d] <= iv.end) {
                iv.crosses_div = true;
                break;
            }
        }
        for (size_t s = 0; s < shift_pt_count; s++) {
            if (iv.start < shift_pts[s] && shift_pts[s] <= iv.end) {
                iv.crosses_var_shift = true;
                break;
            }
        }
        intervals[iv_count++] = iv;
    }

    /* 5. Poletto-Sarkar Linear-Scan Register Allocation */
    if (iv_count > 1u) {
        qsort(intervals, iv_count, sizeof(OcLiveInterval), cmp_interval_start);
    }

    bool reg_in_use[OC_REG_COUNT];
    bool callee_ever_used[OC_REG_COUNT];
    memset(reg_in_use, 0, sizeof(reg_in_use));
    memset(callee_ever_used, 0, sizeof(callee_ever_used));

    size_t active_idx[OC_REG_COUNT];
    size_t active_count = 0;

    for (size_t i = 0; i < iv_count; i++) {
        OcLiveInterval *cur = &intervals[i];

        /* Expire old intervals with end < cur->start */
        size_t keep = 0;
        for (size_t a = 0; a < active_count; a++) {
            OcLiveInterval *act = &intervals[active_idx[a]];
            if (act->end < cur->start) {
                reg_in_use[act->reg] = false;
            } else {
                active_idx[keep++] = active_idx[a];
            }
        }
        active_count = keep;

        /* Pick a free register: prefer caller-saved if !crosses_call, then callee-saved */
        OcX64Reg chosen = OC_REG_NONE;
        if (!cur->crosses_call) {
            for (size_t r = 0; r < target->caller_alloc_count; r++) {
                OcX64Reg cand = target->caller_alloc_regs[r];
                if (!reg_in_use[cand] && reg_allowed_for_interval(cand, cur, target)) {
                    chosen = cand;
                    break;
                }
            }
        }
        if (chosen == OC_REG_NONE) {
            for (size_t r = 0; r < target->callee_alloc_count; r++) {
                OcX64Reg cand = target->callee_alloc_regs[r];
                if (!reg_in_use[cand] && reg_allowed_for_interval(cand, cur, target)) {
                    chosen = cand;
                    break;
                }
            }
        }

        if (chosen != OC_REG_NONE) {
            cur->assigned = true;
            cur->reg = chosen;
            reg_in_use[chosen] = true;
            if (target->is_callee_saved[chosen]) {
                callee_ever_used[chosen] = true;
            }
            /* Insert into active sorted by ascending end */
            size_t ins = active_count;
            while (ins > 0 && intervals[active_idx[ins - 1u]].end > cur->end) {
                active_idx[ins] = active_idx[ins - 1u];
                ins--;
            }
            active_idx[ins] = i;
            active_count++;
        } else {
            /* Spill heuristic: evict the furthest-ending compatible active interval if it ends later */
            size_t spill_pos = SIZE_MAX;
            for (size_t a = active_count; a > 0; a--) {
                OcLiveInterval *cand_iv = &intervals[active_idx[a - 1u]];
                if (cand_iv->end > cur->end && reg_allowed_for_interval(cand_iv->reg, cur, target)) {
                    spill_pos = a - 1u;
                    break;
                }
            }
            if (spill_pos != SIZE_MAX) {
                OcLiveInterval *victim = &intervals[active_idx[spill_pos]];
                OcX64Reg stolen = victim->reg;
                victim->assigned = false;
                victim->reg = OC_REG_NONE;

                /* Remove victim from active */
                for (size_t k = spill_pos; k + 1u < active_count; k++) {
                    active_idx[k] = active_idx[k + 1u];
                }
                active_count--;

                cur->assigned = true;
                cur->reg = stolen;
                size_t ins = active_count;
                while (ins > 0 && intervals[active_idx[ins - 1u]].end > cur->end) {
                    active_idx[ins] = active_idx[ins - 1u];
                    ins--;
                }
                active_idx[ins] = i;
                active_count++;
            }
        }
    }

    /* Finalize register & spill locations */
    for (size_t i = 0; i < iv_count; i++) {
        const OcLiveInterval *iv = &intervals[i];
        if (iv->assigned) {
            out->val_locs[iv->val] = (OcValLoc){
                .kind = OC_LOC_REG,
                .reg = iv->reg,
                .stack_off = 0u,
                .size = 8u
            };
            out->regs_assigned++;
        } else {
            uint32_t off = alloc_stack_bytes(&stack_cur, 8u, 8u);
            out->val_locs[iv->val] = (OcValLoc){
                .kind = OC_LOC_STACK,
                .reg = OC_REG_NONE,
                .stack_off = off,
                .size = 8u
            };
            out->spills++;
        }
    }

    for (size_t r = 0; r < target->callee_alloc_count; r++) {
        OcX64Reg reg = target->callee_alloc_regs[r];
        if (callee_ever_used[reg]) {
            out->used_callee_regs[out->used_callee_count++] = reg;
        }
    }

    /* Compute 16-byte aligned stack frame size accounting for pushed callee-saved regs & shadow space */
    out->local_bytes = stack_cur;
    out->max_call_bytes = has_any_call ? (target->shadow_space + max_call_stack_args) : 0u;
    uint32_t raw_frame = out->local_bytes + out->max_call_bytes;
    /* Remember: locals sit at [rbp - (saved_callee_bytes + local_off)] OR pushed before `mov rbp, rsp`!
     * We emit `push rbp; mov rbp, rsp; sub rsp, frame` and save callee regs AFTER `mov rbp, rsp`,
     * OR push callee regs right after `push rbp; mov rbp, rsp` and reserve callee save area in frame!
     * Pushing callee regs BEFORE `sub rsp, frame` means [rbp - (8*K + off)] — EVEN CLEANER:
     * Save callee regs in `[rbp - local_bytes - 8*(k+1)]` inside `frame`, so ALL local/spill offsets
     * are simply `[rbp - off]` AND `frame` is simply rounded up to a multiple of 16! */
    uint32_t callee_save_bytes = (uint32_t)(out->used_callee_count * 8u);
    uint32_t total = raw_frame + callee_save_bytes;
    uint32_t rem = total % 16u;
    if (rem != 0u) total += (16u - rem);
    out->frame_size = total;

    /* Cleanup */
    for (size_t b = 0; b < nb; b++) free(inst_pos[b]);
    free(inst_pos);
    free(bb_start);
    free(bb_end);
    free(call_pts);
    free(div_pts);
    free(shift_pts);
    free(live_in);
    free(live_out);
    free(b_use);
    free(b_def);
    free(tmp_out);
    free(tmp_in);
    free(iv_start);
    free(iv_end);
    free(intervals);
}

void oc_regalloc_free(OcRegAllocResult *res) {
    if (res == NULL) return;
    free(res->block_order);
    free(res->val_locs);
    free(res->slot_offs);
    memset(res, 0, sizeof(*res));
}
