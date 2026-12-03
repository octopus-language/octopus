#include "backend/regalloc.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    OcValId val;
    uint32_t start;
    uint32_t end;
    uint32_t weight;
    bool crosses_call;
    bool crosses_div;
    bool crosses_var_shift;
    bool assigned;
    OcX64Reg reg;
} OcRegNode;

typedef struct {
    size_t u;
    size_t v;
} OcMoveEdge;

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

static bool reg_allowed_for_node(OcX64Reg r, const OcRegNode *n, const OcTargetInfo *target) {
    if (n->crosses_call && !target->is_callee_saved[r]) return false;
    if (n->crosses_div && r == OC_REG_RDX) return false;
    if (n->crosses_var_shift && r == OC_REG_RCX) return false;
    return true;
}

static uint32_t count_allowed_regs(const OcRegNode *n, const OcTargetInfo *target) {
    uint32_t k = 0;
    for (size_t r = 0; r < target->caller_alloc_count; r++) {
        if (reg_allowed_for_node(target->caller_alloc_regs[r], n, target)) k++;
    }
    for (size_t r = 0; r < target->callee_alloc_count; r++) {
        if (reg_allowed_for_node(target->callee_alloc_regs[r], n, target)) k++;
    }
    return k;
}

static size_t uf_find(size_t *parent, size_t x) {
    while (parent[x] != x) {
        parent[x] = parent[parent[x]];
        x = parent[x];
    }
    return x;
}

static void add_interference(uint64_t *adj, size_t row_words, size_t u, size_t v) {
    if (u == v) return;
    bitset_set(adj + u * row_words, v);
    bitset_set(adj + v * row_words, u);
}

static bool interferes(const uint64_t *adj, size_t row_words, size_t u, size_t v) {
    return bitset_get(adj + u * row_words, v);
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

    /* Identify loop-header blocks via RPO backedges to weight hot loop values higher */
    uint32_t *rpo_pos = (uint32_t *)malloc(nb * sizeof(uint32_t));
    bool *is_loop_block = (bool *)calloc(nb, sizeof(bool));
    OC_ASSERT(rpo_pos && is_loop_block);
    for (size_t b = 0; b < nb; b++) rpo_pos[b] = UINT32_MAX;
    for (size_t r = 0; r < out->block_order_count; r++) rpo_pos[out->block_order[r]] = (uint32_t)r;

    uint32_t max_call_stack_args = 0;
    bool has_any_call = false;

    for (size_t r = 0; r < out->block_order_count; r++) {
        OcBlockId b = out->block_order[r];
        const OcIrBlock *blk = &fn->blocks[b];
        for (size_t i = 0; i < blk->inst_count; i++) {
            const OcIrInst *inst = &blk->insts[i];
            if (inst->is_dead) continue;
            if (inst->op == OC_IR_CALL || inst->op == OC_IR_CALL_INDIRECT) {
                has_any_call = true;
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
            } else if (inst->op == OC_IR_BR || inst->op == OC_IR_BR_COND) {
                OcBlockId t1 = inst->br_true.target;
                OcBlockId t2 = inst->br_false.target;
                if (t1 < nb && rpo_pos[t1] <= rpo_pos[b]) {
                    is_loop_block[t1] = true;
                    is_loop_block[b] = true;
                }
                if (t2 < nb && rpo_pos[t2] <= rpo_pos[b]) {
                    is_loop_block[t2] = true;
                    is_loop_block[b] = true;
                }
            }
        }
    }

    /* 1. Exact backward dataflow liveness over SSA CFG */
    size_t words = (nv + 63u) / 64u;
    if (words == 0) words = 1u;
    uint64_t *live_in = (uint64_t *)calloc(nb * words, sizeof(uint64_t));
    uint64_t *live_out = (uint64_t *)calloc(nb * words, sizeof(uint64_t));
    uint64_t *b_use = (uint64_t *)calloc(nb * words, sizeof(uint64_t));
    uint64_t *b_def = (uint64_t *)calloc(nb * words, sizeof(uint64_t));
    bool *val_seen = (bool *)calloc(nv > 0 ? nv : 1u, sizeof(bool));
    uint32_t *val_weight = (uint32_t *)calloc(nv > 0 ? nv : 1u, sizeof(uint32_t));
    OC_ASSERT(live_in && live_out && b_use && b_def && val_seen && val_weight);

    for (size_t r = 0; r < out->block_order_count; r++) {
        OcBlockId b = out->block_order[r];
        const OcIrBlock *blk = &fn->blocks[b];
        uint32_t w_add = is_loop_block[b] ? 10u : 1u;
        uint64_t *u = b_use + (size_t)b * words;
        uint64_t *d = b_def + (size_t)b * words;
        for (size_t p = 0; p < blk->param_count; p++) {
            OcValId pv = blk->params[p];
            if (pv < nv) {
                bitset_set(d, pv);
                val_seen[pv] = true;
                val_weight[pv] += w_add;
            }
        }
        for (size_t i = 0; i < blk->inst_count; i++) {
            const OcIrInst *inst = &blk->insts[i];
            if (inst->is_dead) continue;
            if (inst->op0 != OC_VAL_INVALID && inst->op0 < nv) {
                if (!bitset_get(d, inst->op0)) bitset_set(u, inst->op0);
                val_seen[inst->op0] = true;
                val_weight[inst->op0] += w_add;
            }
            if (inst->op1 != OC_VAL_INVALID && inst->op1 < nv) {
                if (!bitset_get(d, inst->op1)) bitset_set(u, inst->op1);
                val_seen[inst->op1] = true;
                val_weight[inst->op1] += w_add;
            }
            for (size_t a = 0; a < inst->arg_count; a++) {
                OcValId av = inst->args[a];
                if (av < nv) {
                    if (!bitset_get(d, av)) bitset_set(u, av);
                    val_seen[av] = true;
                    val_weight[av] += w_add;
                }
            }
            for (size_t a = 0; a < inst->br_true.arg_count; a++) {
                OcValId av = inst->br_true.args[a];
                if (av < nv) {
                    if (!bitset_get(d, av)) bitset_set(u, av);
                    val_seen[av] = true;
                    val_weight[av] += w_add;
                }
            }
            for (size_t a = 0; a < inst->br_false.arg_count; a++) {
                OcValId av = inst->br_false.args[a];
                if (av < nv) {
                    if (!bitset_get(d, av)) bitset_set(u, av);
                    val_seen[av] = true;
                    val_weight[av] += w_add;
                }
            }
            if (inst->result != OC_VAL_INVALID && inst->result < nv) {
                bitset_set(d, inst->result);
                val_seen[inst->result] = true;
                val_weight[inst->result] += w_add;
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

    /* 2. Allocate stack homes for non-promoted slots & non-GPR values; collect GPR nodes */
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

    size_t *val_to_node = (size_t *)malloc((nv > 0 ? nv : 1u) * sizeof(size_t));
    OcRegNode *nodes = (OcRegNode *)calloc(nv > 0 ? nv : 1u, sizeof(OcRegNode));
    OC_ASSERT(val_to_node && nodes);
    size_t node_count = 0;

    for (size_t v = 0; v < nv; v++) {
        val_to_node[v] = SIZE_MAX;
        if (fn->values[v].is_dead || !val_seen[v]) continue;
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

        val_to_node[v] = node_count;
        nodes[node_count++] = (OcRegNode){
            .val = (OcValId)v,
            .weight = val_weight[v] > 0 ? val_weight[v] : 1u,
            .reg = OC_REG_NONE
        };
    }

    /* 3. Build exact interference graph + move-affinity edges by backward walk per block */
    size_t row_words = (node_count + 63u) / 64u;
    if (row_words == 0) row_words = 1u;
    uint64_t *adj = (uint64_t *)calloc((node_count > 0 ? node_count : 1u) * row_words, sizeof(uint64_t));
    uint64_t *live = (uint64_t *)calloc(words, sizeof(uint64_t));
    OC_ASSERT(adj && live);

    OcMoveEdge *moves = NULL;
    size_t move_count = 0, move_cap = 0;

    for (size_t r = 0; r < out->block_order_count; r++) {
        OcBlockId b = out->block_order[r];
        const OcIrBlock *blk = &fn->blocks[b];
        memcpy(live, live_out + (size_t)b * words, words * sizeof(uint64_t));

        /* Collect move-affinity edges from outgoing branch args -> successor block params */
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
                const OcIrBlock *sblk = &fn->blocks[s];
                size_t np = sblk->param_count < brs[k]->arg_count ? sblk->param_count : brs[k]->arg_count;
                for (size_t p = 0; p < np; p++) {
                    OcValId src_v = brs[k]->args[p];
                    OcValId dst_v = sblk->params[p];
                    if (src_v < nv && dst_v < nv &&
                        val_to_node[src_v] != SIZE_MAX && val_to_node[dst_v] != SIZE_MAX &&
                        val_to_node[src_v] != val_to_node[dst_v]) {
                        if (move_count >= move_cap) {
                            move_cap = move_cap == 0 ? 32u : move_cap * 2u;
                            moves = (OcMoveEdge *)realloc(moves, move_cap * sizeof(OcMoveEdge));
                            OC_ASSERT(moves != NULL);
                        }
                        moves[move_count++] = (OcMoveEdge){ .u = val_to_node[src_v], .v = val_to_node[dst_v] };
                    }
                }
            }
        }

        for (size_t i = blk->inst_count; i > 0; i--) {
            const OcIrInst *inst = &blk->insts[i - 1u];
            if (inst->is_dead) continue;

            /* Result interferes with all currently live values (except copy source) */
            if (inst->result != OC_VAL_INVALID && inst->result < nv &&
                val_to_node[inst->result] != SIZE_MAX) {
                size_t dn = val_to_node[inst->result];
                OcValId skip_v = (inst->op == OC_IR_COPY) ? inst->op0 : OC_VAL_INVALID;
                if (inst->op == OC_IR_COPY && skip_v < nv && val_to_node[skip_v] != SIZE_MAX) {
                    if (move_count >= move_cap) {
                        move_cap = move_cap == 0 ? 32u : move_cap * 2u;
                        moves = (OcMoveEdge *)realloc(moves, move_cap * sizeof(OcMoveEdge));
                        OC_ASSERT(moves != NULL);
                    }
                    moves[move_count++] = (OcMoveEdge){ .u = dn, .v = val_to_node[skip_v] };
                }
                for (size_t w = 0; w < words; w++) {
                    uint64_t mask = live[w];
                    while (mask != 0u) {
                        uint32_t bit = 0;
                        uint64_t lsb = mask & (~mask + 1u);
                        while ((lsb >> bit) > 1u) bit++;
                        size_t lv = w * 64u + bit;
                        if (lv < nv && lv != skip_v && val_to_node[lv] != SIZE_MAX) {
                            add_interference(adj, row_words, dn, val_to_node[lv]);
                        }
                        mask ^= lsb;
                    }
                }
                bitset_clear(live, inst->result);
            }

            /* Record exact clobber constraints for values live across call/div/var-shift */
            bool is_call = (inst->op == OC_IR_CALL || inst->op == OC_IR_CALL_INDIRECT);
            /* div/idiv and the checked 64-bit unsigned `mul` all write rdx */
            bool is_div = (inst->op == OC_IR_DIV || inst->op == OC_IR_MOD) ||
                          (inst->op == OC_IR_MUL && inst->type != NULL && oc_type_is_int(inst->type) &&
                           !oc_type_is_signed_int(inst->type) && oc_type_scalar_bytes(inst->type) == 8u);
            bool is_vshift = ((inst->op == OC_IR_SHL || inst->op == OC_IR_SHR) &&
                              !is_const_int_val(fn, inst->op1));
            if (is_call || is_div || is_vshift) {
                for (size_t w = 0; w < words; w++) {
                    uint64_t mask = live[w];
                    while (mask != 0u) {
                        uint32_t bit = 0;
                        uint64_t lsb = mask & (~mask + 1u);
                        while ((lsb >> bit) > 1u) bit++;
                        size_t lv = w * 64u + bit;
                        if (lv < nv && val_to_node[lv] != SIZE_MAX) {
                            size_t ln = val_to_node[lv];
                            if (is_call) nodes[ln].crosses_call = true;
                            if (is_div) nodes[ln].crosses_div = true;
                            if (is_vshift) nodes[ln].crosses_var_shift = true;
                        }
                        mask ^= lsb;
                    }
                }
            }

            /* Add instruction uses to live set */
            if (inst->op0 != OC_VAL_INVALID && inst->op0 < nv) bitset_set(live, inst->op0);
            if (inst->op1 != OC_VAL_INVALID && inst->op1 < nv) bitset_set(live, inst->op1);
            for (size_t a = 0; a < inst->arg_count; a++) {
                if (inst->args[a] < nv) bitset_set(live, inst->args[a]);
            }
            for (size_t a = 0; a < inst->br_true.arg_count; a++) {
                if (inst->br_true.args[a] < nv) bitset_set(live, inst->br_true.args[a]);
            }
            for (size_t a = 0; a < inst->br_false.arg_count; a++) {
                if (inst->br_false.args[a] < nv) bitset_set(live, inst->br_false.args[a]);
            }
        }

        /* Block parameters all interfere with each other and with live values at block entry */
        for (size_t p = 0; p < blk->param_count; p++) {
            OcValId pv = blk->params[p];
            if (pv >= nv || val_to_node[pv] == SIZE_MAX) continue;
            size_t pn = val_to_node[pv];
            for (size_t q = p + 1u; q < blk->param_count; q++) {
                OcValId qv = blk->params[q];
                if (qv < nv && val_to_node[qv] != SIZE_MAX) {
                    add_interference(adj, row_words, pn, val_to_node[qv]);
                }
            }
            for (size_t w = 0; w < words; w++) {
                uint64_t mask = live[w];
                while (mask != 0u) {
                    uint32_t bit = 0;
                    uint64_t lsb = mask & (~mask + 1u);
                    while ((lsb >> bit) > 1u) bit++;
                    size_t lv = w * 64u + bit;
                    if (lv < nv && val_to_node[lv] != SIZE_MAX) {
                        add_interference(adj, row_words, pn, val_to_node[lv]);
                    }
                    mask ^= lsb;
                }
            }
        }
    }

    /* 4. Conservative Briggs Move/Copy Coalescing */
    size_t *uf = (size_t *)malloc((node_count > 0 ? node_count : 1u) * sizeof(size_t));
    OC_ASSERT(uf != NULL);
    for (size_t i = 0; i < node_count; i++) uf[i] = i;

    for (size_t m = 0; m < move_count; m++) {
        size_t ru = uf_find(uf, moves[m].u);
        size_t rv = uf_find(uf, moves[m].v);
        if (ru == rv) continue;
        if (interferes(adj, row_words, ru, rv)) continue;

        /* Check Briggs criterion: merged neighbor count < merged K_avail */
        OcRegNode merged = nodes[ru];
        merged.crosses_call = merged.crosses_call || nodes[rv].crosses_call;
        merged.crosses_div = merged.crosses_div || nodes[rv].crosses_div;
        merged.crosses_var_shift = merged.crosses_var_shift || nodes[rv].crosses_var_shift;
        uint32_t k_merged = count_allowed_regs(&merged, target);

        uint32_t combined_deg = 0;
        for (size_t n = 0; n < node_count; n++) {
            if (uf[n] != n || n == ru || n == rv) continue;
            if (interferes(adj, row_words, ru, n) || interferes(adj, row_words, rv, n)) {
                combined_deg++;
            }
        }
        if (combined_deg < k_merged) {
            /* Merge rv into ru */
            uf[rv] = ru;
            nodes[ru].crosses_call = merged.crosses_call;
            nodes[ru].crosses_div = merged.crosses_div;
            nodes[ru].crosses_var_shift = merged.crosses_var_shift;
            nodes[ru].weight += nodes[rv].weight;
            for (size_t n = 0; n < node_count; n++) {
                if (interferes(adj, row_words, rv, n) && n != ru) {
                    add_interference(adj, row_words, ru, n);
                }
            }
            out->copies_coalesced++;
        }
    }

    /* 5. Chaitin-Briggs Simplify / Potential-Spill / Select Graph Coloring */
    bool *in_graph = (bool *)calloc(node_count > 0 ? node_count : 1u, sizeof(bool));
    size_t *stack = (size_t *)malloc((node_count > 0 ? node_count : 1u) * sizeof(size_t));
    size_t stack_top = 0;
    size_t remaining = 0;
    OC_ASSERT(in_graph && stack);

    for (size_t i = 0; i < node_count; i++) {
        if (uf[i] == i) {
            in_graph[i] = true;
            remaining++;
        }
    }

    while (remaining > 0) {
        size_t pick = SIZE_MAX;
        for (size_t i = 0; i < node_count; i++) {
            if (!in_graph[i]) continue;
            uint32_t deg = 0;
            for (size_t j = 0; j < node_count; j++) {
                if (in_graph[j] && interferes(adj, row_words, i, j)) deg++;
            }
            if (deg < count_allowed_regs(&nodes[i], target)) {
                pick = i;
                break;
            }
        }
        if (pick == SIZE_MAX) {
            /* Potential spill: choose node with lowest weight / degree */
            double best_score = 1e30;
            for (size_t i = 0; i < node_count; i++) {
                if (!in_graph[i]) continue;
                uint32_t deg = 1u;
                for (size_t j = 0; j < node_count; j++) {
                    if (in_graph[j] && interferes(adj, row_words, i, j)) deg++;
                }
                double score = (double)nodes[i].weight / (double)deg;
                if (score < best_score) {
                    best_score = score;
                    pick = i;
                }
            }
        }
        in_graph[pick] = false;
        stack[stack_top++] = pick;
        remaining--;
    }

    bool callee_ever_used[OC_REG_COUNT];
    memset(callee_ever_used, 0, sizeof(callee_ever_used));

    while (stack_top > 0) {
        size_t u = stack[--stack_top];
        bool forbidden[OC_REG_COUNT];
        memset(forbidden, 0, sizeof(forbidden));

        for (size_t j = 0; j < node_count; j++) {
            if (uf[j] == j && nodes[j].assigned && interferes(adj, row_words, u, j)) {
                forbidden[nodes[j].reg] = true;
            }
        }

        OcX64Reg chosen = OC_REG_NONE;
        /* Prefer caller-saved when not crossing calls (saves prologue push/pop) */
        if (!nodes[u].crosses_call) {
            for (size_t r = 0; r < target->caller_alloc_count; r++) {
                OcX64Reg cand = target->caller_alloc_regs[r];
                if (!forbidden[cand] && reg_allowed_for_node(cand, &nodes[u], target)) {
                    chosen = cand;
                    break;
                }
            }
        }
        if (chosen == OC_REG_NONE) {
            for (size_t r = 0; r < target->callee_alloc_count; r++) {
                OcX64Reg cand = target->callee_alloc_regs[r];
                if (!forbidden[cand] && reg_allowed_for_node(cand, &nodes[u], target)) {
                    chosen = cand;
                    break;
                }
            }
        }

        if (chosen != OC_REG_NONE) {
            nodes[u].assigned = true;
            nodes[u].reg = chosen;
            if (target->is_callee_saved[chosen]) {
                callee_ever_used[chosen] = true;
            }
        }
    }

    /* Propagate coalesced root colors & allocate spill slots for uncolored roots */
    uint32_t *root_spill_off = (uint32_t *)calloc(node_count > 0 ? node_count : 1u, sizeof(uint32_t));
    OC_ASSERT(root_spill_off != NULL);

    for (size_t i = 0; i < node_count; i++) {
        size_t root = uf_find(uf, i);
        if (nodes[root].assigned) {
            out->val_locs[nodes[i].val] = (OcValLoc){
                .kind = OC_LOC_REG,
                .reg = nodes[root].reg,
                .stack_off = 0u,
                .size = 8u
            };
            out->regs_assigned++;
        } else {
            if (root_spill_off[root] == 0u) {
                root_spill_off[root] = alloc_stack_bytes(&stack_cur, 8u, 8u);
                out->spills++;
            }
            out->val_locs[nodes[i].val] = (OcValLoc){
                .kind = OC_LOC_STACK,
                .reg = OC_REG_NONE,
                .stack_off = root_spill_off[root],
                .size = 8u
            };
        }
    }

    for (size_t r = 0; r < target->callee_alloc_count; r++) {
        OcX64Reg reg = target->callee_alloc_regs[r];
        if (callee_ever_used[reg]) {
            out->used_callee_regs[out->used_callee_count++] = reg;
        }
    }

    /* Compute 16-byte aligned stack frame size */
    out->local_bytes = stack_cur;
    out->max_call_bytes = has_any_call ? (target->shadow_space + max_call_stack_args) : 0u;
    uint32_t raw_frame = out->local_bytes + out->max_call_bytes;
    uint32_t callee_save_bytes = (uint32_t)(out->used_callee_count * 8u);
    uint32_t total = raw_frame + callee_save_bytes;
    uint32_t rem = total % 16u;
    if (rem != 0u) total += (16u - rem);
    out->frame_size = total;

    free(root_spill_off);
    free(in_graph);
    free(stack);
    free(uf);
    free(moves);
    free(live);
    free(adj);
    free(nodes);
    free(val_to_node);
    free(tmp_out);
    free(tmp_in);
    free(val_seen);
    free(val_weight);
    free(live_in);
    free(live_out);
    free(b_use);
    free(b_def);
    free(rpo_pos);
    free(is_loop_block);
}

void oc_regalloc_free(OcRegAllocResult *res) {
    if (res == NULL) return;
    free(res->block_order);
    free(res->val_locs);
    free(res->slot_offs);
    memset(res, 0, sizeof(*res));
}
