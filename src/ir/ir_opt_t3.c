#include "ir/ir_opt.h"

#include <stdio.h>
#include <string.h>

/* =========================================================================
 * Shared CFG / Dominator / Natural Loop Analysis
 * ========================================================================= */

typedef struct {
    size_t block_count;
    OcBlockId *rpo_order;
    uint32_t *rpo_pos;
    size_t rpo_count;

    OcBlockId *pred_data;
    size_t *pred_off;

    OcBlockId *idom;
    OcBlockId *dom_first_child;
    OcBlockId *dom_next_sibling;
} OcT3Dom;

static void t3_dfs_rpo(const OcIrFn *fn, OcBlockId b, bool *visited,
                       OcBlockId *post, size_t *post_count) {
    if (b == OC_BLOCK_INVALID || b >= fn->block_count) return;
    if (visited[b] || fn->blocks[b].removed) return;
    visited[b] = true;

    const OcIrBlock *blk = &fn->blocks[b];
    if (blk->inst_count > 0) {
        const OcIrInst *term = &blk->insts[blk->inst_count - 1u];
        if (term->op == OC_IR_BR) {
            t3_dfs_rpo(fn, term->br_true.target, visited, post, post_count);
        } else if (term->op == OC_IR_BR_COND) {
            t3_dfs_rpo(fn, term->br_false.target, visited, post, post_count);
            t3_dfs_rpo(fn, term->br_true.target, visited, post, post_count);
        }
    }
    post[(*post_count)++] = b;
}

static OcBlockId t3_intersect_idom(const OcT3Dom *d, OcBlockId a, OcBlockId b) {
    while (a != b) {
        while (d->rpo_pos[a] > d->rpo_pos[b]) {
            a = d->idom[a];
        }
        while (d->rpo_pos[b] > d->rpo_pos[a]) {
            b = d->idom[b];
        }
    }
    return a;
}

static void t3_dom_build(const OcIrFn *fn, OcT3Dom *d) {
    memset(d, 0, sizeof(*d));
    size_t bc = fn->block_count;
    d->block_count = bc;
    if (bc == 0) return;

    d->rpo_order = (OcBlockId *)malloc(bc * sizeof(OcBlockId));
    d->rpo_pos = (uint32_t *)malloc(bc * sizeof(uint32_t));
    d->pred_off = (size_t *)calloc(bc + 1u, sizeof(size_t));
    d->idom = (OcBlockId *)malloc(bc * sizeof(OcBlockId));
    d->dom_first_child = (OcBlockId *)malloc(bc * sizeof(OcBlockId));
    d->dom_next_sibling = (OcBlockId *)malloc(bc * sizeof(OcBlockId));
    bool *visited = (bool *)calloc(bc, sizeof(bool));
    OcBlockId *post = (OcBlockId *)malloc(bc * sizeof(OcBlockId));
    OC_ASSERT(d->rpo_order && d->rpo_pos && d->pred_off && d->idom &&
              d->dom_first_child && d->dom_next_sibling && visited && post);

    for (size_t i = 0; i < bc; i++) {
        d->rpo_pos[i] = UINT32_MAX;
        d->idom[i] = OC_BLOCK_INVALID;
        d->dom_first_child[i] = OC_BLOCK_INVALID;
        d->dom_next_sibling[i] = OC_BLOCK_INVALID;
    }

    size_t post_count = 0;
    t3_dfs_rpo(fn, 0u, visited, post, &post_count);
    d->rpo_count = post_count;
    for (size_t i = 0; i < post_count; i++) {
        OcBlockId b = post[post_count - 1u - i];
        d->rpo_order[i] = b;
        d->rpo_pos[b] = (uint32_t)i;
    }

    /* Count predecessors */
    for (size_t i = 0; i < d->rpo_count; i++) {
        OcBlockId b = d->rpo_order[i];
        const OcIrBlock *blk = &fn->blocks[b];
        if (blk->inst_count == 0) continue;
        const OcIrInst *term = &blk->insts[blk->inst_count - 1u];
        if (term->op == OC_IR_BR) {
            OcBlockId t = term->br_true.target;
            if (t < bc && d->rpo_pos[t] != UINT32_MAX) d->pred_off[t + 1u]++;
        } else if (term->op == OC_IR_BR_COND) {
            OcBlockId t1 = term->br_true.target;
            OcBlockId t2 = term->br_false.target;
            if (t1 < bc && d->rpo_pos[t1] != UINT32_MAX) d->pred_off[t1 + 1u]++;
            if (t2 < bc && d->rpo_pos[t2] != UINT32_MAX && t2 != t1) d->pred_off[t2 + 1u]++;
        }
    }
    for (size_t b = 1; b <= bc; b++) {
        d->pred_off[b] += d->pred_off[b - 1u];
    }
    size_t total_preds = d->pred_off[bc];
    d->pred_data = (OcBlockId *)malloc((total_preds > 0 ? total_preds : 1u) * sizeof(OcBlockId));
    size_t *cursor = (size_t *)malloc(bc * sizeof(size_t));
    OC_ASSERT(d->pred_data && cursor);
    memcpy(cursor, d->pred_off, bc * sizeof(size_t));

    for (size_t i = 0; i < d->rpo_count; i++) {
        OcBlockId b = d->rpo_order[i];
        const OcIrBlock *blk = &fn->blocks[b];
        if (blk->inst_count == 0) continue;
        const OcIrInst *term = &blk->insts[blk->inst_count - 1u];
        if (term->op == OC_IR_BR) {
            OcBlockId t = term->br_true.target;
            if (t < bc && d->rpo_pos[t] != UINT32_MAX) d->pred_data[cursor[t]++] = b;
        } else if (term->op == OC_IR_BR_COND) {
            OcBlockId t1 = term->br_true.target;
            OcBlockId t2 = term->br_false.target;
            if (t1 < bc && d->rpo_pos[t1] != UINT32_MAX) d->pred_data[cursor[t1]++] = b;
            if (t2 < bc && d->rpo_pos[t2] != UINT32_MAX && t2 != t1) d->pred_data[cursor[t2]++] = b;
        }
    }

    /* Cooper-Harvey-Kennedy iterative dominators */
    if (d->rpo_count > 0) {
        d->idom[0] = 0u;
        bool changed = true;
        while (changed) {
            changed = false;
            for (size_t i = 1; i < d->rpo_count; i++) {
                OcBlockId b = d->rpo_order[i];
                OcBlockId new_idom = OC_BLOCK_INVALID;
                for (size_t p = d->pred_off[b]; p < d->pred_off[b + 1u]; p++) {
                    OcBlockId pred = d->pred_data[p];
                    if (d->idom[pred] != OC_BLOCK_INVALID) {
                        if (new_idom == OC_BLOCK_INVALID) {
                            new_idom = pred;
                        } else {
                            new_idom = t3_intersect_idom(d, pred, new_idom);
                        }
                    }
                }
                if (new_idom != OC_BLOCK_INVALID && d->idom[b] != new_idom) {
                    d->idom[b] = new_idom;
                    changed = true;
                }
            }
        }

        /* Build dominator tree children linked list (in reverse RPO so iteration is RPO-ordered) */
        for (size_t i = d->rpo_count; i > 1u; i--) {
            OcBlockId b = d->rpo_order[i - 1u];
            OcBlockId p = d->idom[b];
            if (p != OC_BLOCK_INVALID && p != b) {
                d->dom_next_sibling[b] = d->dom_first_child[p];
                d->dom_first_child[p] = b;
            }
        }
    }

    free(cursor);
    free(visited);
    free(post);
}

static void t3_dom_free(OcT3Dom *d) {
    free(d->rpo_order);
    free(d->rpo_pos);
    free(d->pred_data);
    free(d->pred_off);
    free(d->idom);
    free(d->dom_first_child);
    free(d->dom_next_sibling);
    memset(d, 0, sizeof(*d));
}

static bool t3_dominates(const OcT3Dom *d, OcBlockId a, OcBlockId b) {
    if (a == OC_BLOCK_INVALID || b == OC_BLOCK_INVALID) return false;
    if (d->rpo_pos[a] == UINT32_MAX || d->rpo_pos[b] == UINT32_MAX) return false;
    while (b != a) {
        if (b == 0u || d->idom[b] == OC_BLOCK_INVALID || d->idom[b] == b) {
            return false;
        }
        b = d->idom[b];
    }
    return true;
}

static const OcIrInst *t3_def_inst(const OcIrFn *fn, OcValId v) {
    if (v == OC_VAL_INVALID || v >= fn->val_count) return NULL;
    const OcIrValue *val = &fn->values[v];
    if (val->def_kind != OC_VAL_INST || val->def_block >= fn->block_count) return NULL;
    const OcIrBlock *blk = &fn->blocks[val->def_block];
    if (blk->removed || val->def_index >= blk->inst_count) return NULL;
    const OcIrInst *inst = &blk->insts[val->def_index];
    return inst->is_dead ? NULL : inst;
}

/* =========================================================================
 * Pass 1: SROA (Scalar Replacement of Aggregates)
 * ========================================================================= */

static bool is_scalar_sroa_field(const OcType *t) {
    if (t == NULL) return false;
    return oc_type_is_int(t) || oc_type_is_float(t) ||
           t->kind == OC_TY_BOOL || oc_type_is_pointer_like(t);
}

static bool sroa_elide_temp_struct_copies(OcIrFn *fn) {
    if (fn->slot_count == 0 || fn->val_count == 0) return false;

    uint32_t *val_uses = (uint32_t *)calloc(fn->val_count, sizeof(uint32_t));
    uint32_t *slot_blocks = (uint32_t *)malloc(fn->slot_count * sizeof(uint32_t));
    bool *slot_multi_block = (bool *)calloc(fn->slot_count, sizeof(bool));
    uint32_t *slot_last_idx = (uint32_t *)calloc(fn->slot_count, sizeof(uint32_t));
    OC_ASSERT(val_uses && slot_blocks && slot_multi_block && slot_last_idx);

    for (size_t s = 0; s < fn->slot_count; s++) slot_blocks[s] = UINT32_MAX;

    for (size_t b = 0; b < fn->block_count; b++) {
        const OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed) continue;
        for (size_t i = 0; i < blk->inst_count; i++) {
            const OcIrInst *inst = &blk->insts[i];
            if (inst->is_dead) continue;
            if (inst->op0 != OC_VAL_INVALID && inst->op0 < fn->val_count) val_uses[inst->op0]++;
            if (inst->op1 != OC_VAL_INVALID && inst->op1 < fn->val_count) val_uses[inst->op1]++;
            for (size_t a = 0; a < inst->arg_count; a++) {
                if (inst->args[a] < fn->val_count) val_uses[inst->args[a]]++;
            }
            for (size_t a = 0; a < inst->br_true.arg_count; a++) {
                if (inst->br_true.args[a] < fn->val_count) val_uses[inst->br_true.args[a]]++;
            }
            for (size_t a = 0; a < inst->br_false.arg_count; a++) {
                if (inst->br_false.args[a] < fn->val_count) val_uses[inst->br_false.args[a]]++;
            }
            if ((inst->op == OC_IR_SLOT_ADDR || inst->op == OC_IR_SLOT_LOAD ||
                 inst->op == OC_IR_SLOT_STORE) && inst->slot < fn->slot_count) {
                OcSlotId s = inst->slot;
                if (slot_blocks[s] == UINT32_MAX) {
                    slot_blocks[s] = (uint32_t)b;
                } else if (slot_blocks[s] != (uint32_t)b) {
                    slot_multi_block[s] = true;
                }
                if ((uint32_t)i > slot_last_idx[s]) {
                    slot_last_idx[s] = (uint32_t)i;
                }
            }
        }
    }

    bool changed = false;
    for (size_t b = 0; b < fn->block_count; b++) {
        OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed || blk->inst_count < 2u) continue;

        for (size_t i = 0; i + 1u < blk->inst_count; i++) {
            OcIrInst *ld = &blk->insts[i];
            OcIrInst *st = &blk->insts[i + 1u];
            if (ld->is_dead || st->is_dead) continue;
            if (ld->op != OC_IR_SLOT_LOAD || st->op != OC_IR_SLOT_STORE) continue;
            if (st->op0 != ld->result) continue;
            if (ld->result >= fn->val_count || val_uses[ld->result] != 1u) continue;

            OcSlotId src = ld->slot;
            OcSlotId dst = st->slot;
            if (src == dst || src >= fn->slot_count || dst >= fn->slot_count) continue;
            if (fn->slots[src].type == NULL || fn->slots[src].type->kind != OC_TY_STRUCT) continue;
            if (!oc_type_eq(fn->slots[src].type, fn->slots[dst].type)) continue;
            if (slot_multi_block[src] || slot_blocks[src] != (uint32_t)b) continue;
            if (slot_last_idx[src] != (uint32_t)i) continue;

            /* Find first instruction referencing src in this block and ensure dst isn't touched in [first..i] */
            size_t first_src = i;
            bool safe = true;
            for (size_t k = 0; k < i; k++) {
                const OcIrInst *ki = &blk->insts[k];
                if (ki->is_dead) continue;
                if ((ki->op == OC_IR_SLOT_ADDR || ki->op == OC_IR_SLOT_LOAD ||
                     ki->op == OC_IR_SLOT_STORE) && ki->slot == src) {
                    if (first_src == i) first_src = k;
                }
            }
            for (size_t k = first_src; k < i; k++) {
                const OcIrInst *ki = &blk->insts[k];
                if (ki->is_dead) continue;
                if ((ki->op == OC_IR_SLOT_ADDR || ki->op == OC_IR_SLOT_LOAD ||
                     ki->op == OC_IR_SLOT_STORE) && ki->slot == dst) {
                    safe = false;
                    break;
                }
                if (ki->op == OC_IR_CALL || ki->op == OC_IR_CALL_INDIRECT) {
                    safe = false;
                    break;
                }
            }
            if (!safe) continue;

            /* Redirect every reference to src in [first_src..i) directly onto dst */
            for (size_t k = first_src; k < i; k++) {
                OcIrInst *ki = &blk->insts[k];
                if (ki->is_dead) continue;
                if ((ki->op == OC_IR_SLOT_ADDR || ki->op == OC_IR_SLOT_LOAD ||
                     ki->op == OC_IR_SLOT_STORE) && ki->slot == src) {
                    ki->slot = dst;
                    if (ki->op == OC_IR_SLOT_ADDR) {
                        fn->slots[dst].addr_taken = true;
                    }
                }
            }
            ld->is_dead = true;
            st->is_dead = true;
            fn->slots[src].promoted = true;
            changed = true;
        }
    }

    free(val_uses);
    free(slot_blocks);
    free(slot_multi_block);
    free(slot_last_idx);
    if (changed) {
        oc_ir_opt_compact_dead(fn);
    }
    return changed;
}

bool oc_ir_pass_sroa(OcIrFn *fn, OcIrOptStats *stats) {
    if (fn == NULL || fn->is_extern || fn->block_count == 0 || fn->slot_count == 0) {
        return false;
    }

    bool any_changed = sroa_elide_temp_struct_copies(fn);
    size_t orig_slot_count = fn->slot_count;

    /* Identify candidate struct slots */
    bool *cand = (bool *)calloc(orig_slot_count, sizeof(bool));
    OC_ASSERT(cand != NULL);
    bool has_cand = false;

    for (size_t s = 0; s < orig_slot_count; s++) {
        const OcIrSlot *sl = &fn->slots[s];
        if (sl->promoted || sl->type == NULL || sl->type->kind != OC_TY_STRUCT) continue;
        const OcStructInfo *si = sl->type->as.struct_info;
        if (si == NULL || si->field_count == 0 || si->field_count > 8u) continue;
        bool all_scalar = true;
        for (size_t f = 0; f < si->field_count; f++) {
            if (!is_scalar_sroa_field(si->fields[f].type)) {
                all_scalar = false;
                break;
            }
        }
        if (all_scalar) {
            cand[s] = true;
            has_cand = true;
        }
    }

    if (!has_cand) {
        free(cand);
        return any_changed;
    }

    /* Map each value to (slot_addr_of_slot, or field_addr_of_slot + field_idx) */
    OcSlotId *val_slot_addr = (OcSlotId *)malloc(fn->val_count * sizeof(OcSlotId));
    OcSlotId *val_field_slot = (OcSlotId *)malloc(fn->val_count * sizeof(OcSlotId));
    uint32_t *val_field_idx = (uint32_t *)calloc(fn->val_count, sizeof(uint32_t));
    OC_ASSERT(val_slot_addr && val_field_slot && val_field_idx);

    for (size_t v = 0; v < fn->val_count; v++) {
        val_slot_addr[v] = OC_SLOT_INVALID;
        val_field_slot[v] = OC_SLOT_INVALID;
    }

    /* Pass A: record SLOT_ADDR and FIELD_ADDR definitions (iteratively in case of block order) */
    for (size_t b = 0; b < fn->block_count; b++) {
        const OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed) continue;
        for (size_t i = 0; i < blk->inst_count; i++) {
            const OcIrInst *inst = &blk->insts[i];
            if (inst->is_dead) continue;
            if (inst->op == OC_IR_SLOT_ADDR && inst->slot < orig_slot_count && cand[inst->slot]) {
                val_slot_addr[inst->result] = inst->slot;
            } else if ((inst->op == OC_IR_SLOT_LOAD || inst->op == OC_IR_SLOT_STORE) &&
                       inst->slot < orig_slot_count && cand[inst->slot]) {
                /* Whole-struct load/store prevents simple field scalarization */
                cand[inst->slot] = false;
            }
        }
    }
    for (size_t b = 0; b < fn->block_count; b++) {
        const OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed) continue;
        for (size_t i = 0; i < blk->inst_count; i++) {
            const OcIrInst *inst = &blk->insts[i];
            if (inst->is_dead) continue;
            if (inst->op == OC_IR_FIELD_ADDR && inst->op0 < fn->val_count &&
                val_slot_addr[inst->op0] != OC_SLOT_INVALID) {
                OcSlotId s = val_slot_addr[inst->op0];
                const OcStructInfo *si = fn->slots[s].type->as.struct_info;
                if (inst->field_idx < si->field_count) {
                    val_field_slot[inst->result] = s;
                    val_field_idx[inst->result] = inst->field_idx;
                } else {
                    cand[s] = false;
                }
            }
        }
    }

    /* Pass B: disqualify any candidate whose SLOT_ADDR or FIELD_ADDR escapes */
    for (size_t b = 0; b < fn->block_count; b++) {
        const OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed) continue;
        for (size_t i = 0; i < blk->inst_count; i++) {
            const OcIrInst *inst = &blk->insts[i];
            if (inst->is_dead) continue;

            /* Check op0 */
            if (inst->op0 != OC_VAL_INVALID && inst->op0 < fn->val_count) {
                if (val_slot_addr[inst->op0] != OC_SLOT_INVALID && inst->op != OC_IR_FIELD_ADDR) {
                    cand[val_slot_addr[inst->op0]] = false;
                }
                if (val_field_slot[inst->op0] != OC_SLOT_INVALID &&
                    inst->op != OC_IR_LOAD && inst->op != OC_IR_STORE) {
                    cand[val_field_slot[inst->op0]] = false;
                }
            }
            /* Check op1 (cannot escape as stored value or operand) */
            if (inst->op1 != OC_VAL_INVALID && inst->op1 < fn->val_count) {
                if (val_slot_addr[inst->op1] != OC_SLOT_INVALID) cand[val_slot_addr[inst->op1]] = false;
                if (val_field_slot[inst->op1] != OC_SLOT_INVALID) cand[val_field_slot[inst->op1]] = false;
            }
            /* Check call args and branch args */
            for (size_t a = 0; a < inst->arg_count; a++) {
                OcValId v = inst->args[a];
                if (v < fn->val_count) {
                    if (val_slot_addr[v] != OC_SLOT_INVALID) cand[val_slot_addr[v]] = false;
                    if (val_field_slot[v] != OC_SLOT_INVALID) cand[val_field_slot[v]] = false;
                }
            }
            for (size_t a = 0; a < inst->br_true.arg_count; a++) {
                OcValId v = inst->br_true.args[a];
                if (v < fn->val_count) {
                    if (val_slot_addr[v] != OC_SLOT_INVALID) cand[val_slot_addr[v]] = false;
                    if (val_field_slot[v] != OC_SLOT_INVALID) cand[val_field_slot[v]] = false;
                }
            }
            for (size_t a = 0; a < inst->br_false.arg_count; a++) {
                OcValId v = inst->br_false.args[a];
                if (v < fn->val_count) {
                    if (val_slot_addr[v] != OC_SLOT_INVALID) cand[val_slot_addr[v]] = false;
                    if (val_field_slot[v] != OC_SLOT_INVALID) cand[val_field_slot[v]] = false;
                }
            }
        }
    }

    /* Pass C: create scalar field slots for surviving candidates */
    OcSlotId **field_slots = (OcSlotId **)calloc(orig_slot_count, sizeof(OcSlotId *));
    OC_ASSERT(field_slots != NULL);
    bool split_any = false;

    for (size_t s = 0; s < orig_slot_count; s++) {
        if (!cand[s]) continue;
        const OcStructInfo *si = fn->slots[s].type->as.struct_info;
        field_slots[s] = (OcSlotId *)malloc(si->field_count * sizeof(OcSlotId));
        OC_ASSERT(field_slots[s] != NULL);
        for (size_t f = 0; f < si->field_count; f++) {
            field_slots[s][f] = oc_ir_slot_new(fn, si->fields[f].name, si->fields[f].type);
        }
        fn->slots[s].promoted = true;
        fn->slots[s].addr_taken = false;
        split_any = true;
        any_changed = true;
        if (stats != NULL) stats->sroa_structs_split++;
    }

    if (split_any) {
        for (size_t b = 0; b < fn->block_count; b++) {
            OcIrBlock *blk = &fn->blocks[b];
            if (blk->removed) continue;
            for (size_t i = 0; i < blk->inst_count; i++) {
                OcIrInst *inst = &blk->insts[i];
                if (inst->is_dead) continue;
                if (inst->op == OC_IR_SLOT_ADDR && inst->slot < orig_slot_count && cand[inst->slot]) {
                    inst->is_dead = true;
                } else if (inst->op == OC_IR_FIELD_ADDR && inst->result < fn->val_count &&
                           val_field_slot[inst->result] != OC_SLOT_INVALID &&
                           cand[val_field_slot[inst->result]]) {
                    inst->is_dead = true;
                } else if (inst->op == OC_IR_LOAD && inst->op0 < fn->val_count &&
                           val_field_slot[inst->op0] != OC_SLOT_INVALID &&
                           cand[val_field_slot[inst->op0]]) {
                    OcSlotId s = val_field_slot[inst->op0];
                    uint32_t fidx = val_field_idx[inst->op0];
                    inst->op = OC_IR_SLOT_LOAD;
                    inst->slot = field_slots[s][fidx];
                    inst->op0 = OC_VAL_INVALID;
                } else if (inst->op == OC_IR_STORE && inst->op0 < fn->val_count &&
                           val_field_slot[inst->op0] != OC_SLOT_INVALID &&
                           cand[val_field_slot[inst->op0]]) {
                    OcSlotId s = val_field_slot[inst->op0];
                    uint32_t fidx = val_field_idx[inst->op0];
                    inst->op = OC_IR_SLOT_STORE;
                    inst->slot = field_slots[s][fidx];
                    inst->op0 = inst->op1;
                    inst->op1 = OC_VAL_INVALID;
                }
            }
        }
        oc_ir_opt_compact_dead(fn);
    }

    for (size_t s = 0; s < orig_slot_count; s++) free(field_slots[s]);
    free(field_slots);
    free(val_slot_addr);
    free(val_field_slot);
    free(val_field_idx);
    free(cand);
    return any_changed;
}

/* =========================================================================
 * Pass 2: GVN / CSE (Dominator-Tree Scoped Global Value Numbering)
 * ========================================================================= */

typedef struct {
    OcIrOp op;
    const OcType *type;
    OcValId op0;
    OcValId op1;
    uint64_t imm;
    uint32_t field_idx;
    OcSlotId slot;
    OcValId val;
} OcGvnEntry;

typedef struct {
    OcGvnEntry *entries;
    size_t count;
    size_t cap;
} OcGvnTable;

static bool gvn_is_pure_op(OcIrOp op) {
    switch (op) {
        case OC_IR_CONST_INT:
        case OC_IR_CONST_FLOAT:
        case OC_IR_CONST_BOOL:
        case OC_IR_ADD:
        case OC_IR_SUB:
        case OC_IR_MUL:
        case OC_IR_DIV:
        case OC_IR_MOD:
        case OC_IR_WRAP_ADD:
        case OC_IR_WRAP_SUB:
        case OC_IR_WRAP_MUL:
        case OC_IR_NEG:
        case OC_IR_BIT_AND:
        case OC_IR_BIT_OR:
        case OC_IR_BIT_XOR:
        case OC_IR_BIT_NOT:
        case OC_IR_SHL:
        case OC_IR_SHR:
        case OC_IR_LOG_NOT:
        case OC_IR_CMP_EQ:
        case OC_IR_CMP_NE:
        case OC_IR_CMP_LT:
        case OC_IR_CMP_LE:
        case OC_IR_CMP_GT:
        case OC_IR_CMP_GE:
        case OC_IR_CAST:
        case OC_IR_SLOT_ADDR:
        case OC_IR_FIELD_ADDR:
        case OC_IR_INDEX_ADDR:
        case OC_IR_PTR_ADD:
        case OC_IR_SLICE_PTR:
        case OC_IR_SLICE_LEN:
            return true;
        default:
            return false;
    }
}

static bool gvn_is_commutative(OcIrOp op) {
    return op == OC_IR_ADD || op == OC_IR_MUL ||
           op == OC_IR_WRAP_ADD || op == OC_IR_WRAP_MUL ||
           op == OC_IR_BIT_AND || op == OC_IR_BIT_OR || op == OC_IR_BIT_XOR ||
           op == OC_IR_CMP_EQ || op == OC_IR_CMP_NE;
}

static OcGvnEntry gvn_make_key(const OcIrInst *inst, const OcValId *repl, size_t vc) {
    OcValId a = inst->op0;
    OcValId b = inst->op1;
    if (a != OC_VAL_INVALID && a < vc) a = repl[a];
    if (b != OC_VAL_INVALID && b < vc) b = repl[b];
    if (gvn_is_commutative(inst->op) && b < a) {
        OcValId tmp = a;
        a = b;
        b = tmp;
    }
    uint64_t imm = inst->imm_u64;
    if (inst->op == OC_IR_CONST_BOOL) {
        imm = inst->imm_bool ? 1u : 0u;
    } else if (inst->op == OC_IR_CONST_FLOAT) {
        memcpy(&imm, &inst->imm_f64, sizeof(imm));
    }
    return (OcGvnEntry){
        .op = inst->op,
        .type = inst->type,
        .op0 = a,
        .op1 = b,
        .imm = imm,
        .field_idx = inst->field_idx,
        .slot = inst->slot,
        .val = inst->result
    };
}

static OcValId gvn_lookup(const OcGvnTable *tbl, const OcGvnEntry *key) {
    for (size_t i = tbl->count; i > 0; i--) {
        const OcGvnEntry *e = &tbl->entries[i - 1u];
        if (e->op == key->op &&
            e->op0 == key->op0 &&
            e->op1 == key->op1 &&
            e->imm == key->imm &&
            e->field_idx == key->field_idx &&
            e->slot == key->slot &&
            oc_type_eq(e->type, key->type)) {
            return e->val;
        }
    }
    return OC_VAL_INVALID;
}

static void gvn_push(OcGvnTable *tbl, OcGvnEntry e) {
    if (tbl->count >= tbl->cap) {
        size_t nc = tbl->cap == 0 ? 64u : tbl->cap * 2u;
        OcGvnEntry *next = (OcGvnEntry *)realloc(tbl->entries, nc * sizeof(OcGvnEntry));
        OC_ASSERT(next != NULL);
        tbl->entries = next;
        tbl->cap = nc;
    }
    tbl->entries[tbl->count++] = e;
}

static void gvn_walk_dom(OcIrFn *fn, const OcT3Dom *dom, OcBlockId b,
                         OcGvnTable *tbl, OcValId *repl, bool *changed, OcIrOptStats *stats) {
    size_t mark = tbl->count;
    OcIrBlock *blk = &fn->blocks[b];

    for (size_t i = 0; i < blk->inst_count; i++) {
        OcIrInst *inst = &blk->insts[i];
        if (inst->is_dead || inst->result == OC_VAL_INVALID) continue;
        if (!gvn_is_pure_op(inst->op)) continue;

        OcGvnEntry key = gvn_make_key(inst, repl, fn->val_count);
        OcValId found = gvn_lookup(tbl, &key);
        if (found != OC_VAL_INVALID) {
            repl[inst->result] = found;
            inst->is_dead = true;
            *changed = true;
            if (stats != NULL) stats->gvn_eliminated++;
        } else {
            gvn_push(tbl, key);
        }
    }

    for (OcBlockId c = dom->dom_first_child[b]; c != OC_BLOCK_INVALID; c = dom->dom_next_sibling[c]) {
        gvn_walk_dom(fn, dom, c, tbl, repl, changed, stats);
    }

    tbl->count = mark;
}

bool oc_ir_pass_gvn(OcIrFn *fn, OcIrOptStats *stats) {
    if (fn == NULL || fn->is_extern || fn->block_count == 0 || fn->val_count == 0) {
        return false;
    }

    OcT3Dom dom;
    t3_dom_build(fn, &dom);

    OcValId *repl = (OcValId *)malloc(fn->val_count * sizeof(OcValId));
    OC_ASSERT(repl != NULL);
    for (size_t v = 0; v < fn->val_count; v++) repl[v] = (OcValId)v;

    OcGvnTable tbl = { 0 };
    bool changed = false;
    if (dom.rpo_count > 0) {
        gvn_walk_dom(fn, &dom, 0u, &tbl, repl, &changed, stats);
    }

    if (changed) {
        oc_ir_opt_rewrite_uses(fn, repl);
        oc_ir_opt_compact_dead(fn);
    }

    free(tbl.entries);
    free(repl);
    t3_dom_free(&dom);
    return changed;
}

/* =========================================================================
 * Pass 3: LICM (Loop-Invariant Code Motion)
 * ========================================================================= */

static bool licm_is_hoistable_op(OcIrOp op) {
    switch (op) {
        case OC_IR_CONST_INT:
        case OC_IR_CONST_FLOAT:
        case OC_IR_CONST_BOOL:
        case OC_IR_ADD:
        case OC_IR_SUB:
        case OC_IR_MUL:
        case OC_IR_WRAP_ADD:
        case OC_IR_WRAP_SUB:
        case OC_IR_WRAP_MUL:
        case OC_IR_NEG:
        case OC_IR_BIT_AND:
        case OC_IR_BIT_OR:
        case OC_IR_BIT_XOR:
        case OC_IR_BIT_NOT:
        case OC_IR_SHL:
        case OC_IR_SHR:
        case OC_IR_LOG_NOT:
        case OC_IR_CMP_EQ:
        case OC_IR_CMP_NE:
        case OC_IR_CMP_LT:
        case OC_IR_CMP_LE:
        case OC_IR_CMP_GT:
        case OC_IR_CMP_GE:
        case OC_IR_CAST:
        case OC_IR_SLOT_ADDR:
        case OC_IR_FIELD_ADDR:
        case OC_IR_INDEX_ADDR:
        case OC_IR_PTR_ADD:
        case OC_IR_SLICE_PTR:
        case OC_IR_SLICE_LEN:
            return true;
        default:
            return false;
    }
}

static bool licm_val_outside_loop(const OcIrFn *fn, OcValId v, const bool *in_loop) {
    if (v == OC_VAL_INVALID) return true;
    if (v >= fn->val_count) return false;
    OcBlockId def_bb = fn->values[v].def_block;
    if (def_bb >= fn->block_count) return false;
    return !in_loop[def_bb];
}

static void insert_before_terminator(OcIrFn *fn, OcBlockId bb, OcIrInst inst) {
    OcIrBlock *blk = &fn->blocks[bb];
    OC_ASSERT(blk->inst_count > 0);
    if (blk->inst_count >= blk->inst_cap) {
        size_t nc = blk->inst_cap == 0 ? 16u : blk->inst_cap * 2u;
        OcIrInst *next = (OcIrInst *)realloc(blk->insts, nc * sizeof(OcIrInst));
        OC_ASSERT(next != NULL);
        blk->insts = next;
        blk->inst_cap = nc;
    }
    size_t pos = blk->inst_count - 1u;
    blk->insts[blk->inst_count] = blk->insts[pos];
    blk->insts[pos] = inst;
    blk->inst_count++;

    if (inst.result != OC_VAL_INVALID && inst.result < fn->val_count) {
        fn->values[inst.result].def_block = bb;
        fn->values[inst.result].def_index = (uint32_t)pos;
    }
    OcValId tr = blk->insts[blk->inst_count - 1u].result;
    if (tr != OC_VAL_INVALID && tr < fn->val_count) {
        fn->values[tr].def_index = (uint32_t)(blk->inst_count - 1u);
    }
}

static void collect_natural_loop(const OcT3Dom *dom, OcBlockId header, OcBlockId tail,
                                 bool *in_loop, OcBlockId *worklist) {
    in_loop[header] = true;
    size_t top = 0;
    if (!in_loop[tail]) {
        in_loop[tail] = true;
        worklist[top++] = tail;
    }
    while (top > 0) {
        OcBlockId cur = worklist[--top];
        for (size_t p = dom->pred_off[cur]; p < dom->pred_off[cur + 1u]; p++) {
            OcBlockId pred = dom->pred_data[p];
            if (!in_loop[pred]) {
                in_loop[pred] = true;
                worklist[top++] = pred;
            }
        }
    }
}

bool oc_ir_pass_licm(OcIrFn *fn, OcIrOptStats *stats) {
    if (fn == NULL || fn->is_extern || fn->block_count < 2u) return false;

    OcT3Dom dom;
    t3_dom_build(fn, &dom);

    bool *in_loop = (bool *)calloc(fn->block_count, sizeof(bool));
    OcBlockId *worklist = (OcBlockId *)malloc(fn->block_count * sizeof(OcBlockId));
    OC_ASSERT(in_loop && worklist);

    bool any_changed = false;

    for (size_t r = 0; r < dom.rpo_count; r++) {
        OcBlockId header = dom.rpo_order[r];
        if (header == 0u) continue;

        /* Find backedges into header */
        bool has_backedge = false;
        memset(in_loop, 0, fn->block_count * sizeof(bool));

        for (size_t p = dom.pred_off[header]; p < dom.pred_off[header + 1u]; p++) {
            OcBlockId pred = dom.pred_data[p];
            if (t3_dominates(&dom, header, pred)) {
                has_backedge = true;
                collect_natural_loop(&dom, header, pred, in_loop, worklist);
            }
        }
        if (!has_backedge) continue;

        /* Locate unique non-loop preheader ending in unconditional BR to header */
        OcBlockId preheader = OC_BLOCK_INVALID;
        size_t outside_preds = 0;
        for (size_t p = dom.pred_off[header]; p < dom.pred_off[header + 1u]; p++) {
            OcBlockId pred = dom.pred_data[p];
            if (!in_loop[pred]) {
                outside_preds++;
                preheader = pred;
            }
        }
        if (outside_preds != 1u || preheader == OC_BLOCK_INVALID) continue;
        const OcIrBlock *pre_blk = &fn->blocks[preheader];
        if (pre_blk->inst_count == 0) continue;
        if (pre_blk->insts[pre_blk->inst_count - 1u].op != OC_IR_BR) continue;

        /* Fixed-point hoist pure loop-invariant instructions into preheader */
        bool progress = true;
        while (progress) {
            progress = false;
            for (size_t ri = 0; ri < dom.rpo_count; ri++) {
                OcBlockId b = dom.rpo_order[ri];
                if (!in_loop[b]) continue;
                OcIrBlock *blk = &fn->blocks[b];
                for (size_t i = 0; i < blk->inst_count; i++) {
                    OcIrInst *inst = &blk->insts[i];
                    if (inst->is_dead || inst->result == OC_VAL_INVALID) continue;
                    if (!licm_is_hoistable_op(inst->op)) continue;
                    if (!licm_val_outside_loop(fn, inst->op0, in_loop)) continue;
                    if (!licm_val_outside_loop(fn, inst->op1, in_loop)) continue;

                    OcIrInst moved = *inst;
                    inst->is_dead = true;
                    inst->args = NULL;
                    oc_ir_branch_init(&inst->br_true, OC_BLOCK_INVALID);
                    oc_ir_branch_init(&inst->br_false, OC_BLOCK_INVALID);

                    insert_before_terminator(fn, preheader, moved);
                    progress = true;
                    any_changed = true;
                    if (stats != NULL) stats->licm_hoisted++;
                }
            }
        }
    }

    free(in_loop);
    free(worklist);
    t3_dom_free(&dom);

    if (any_changed) {
        oc_ir_opt_compact_dead(fn);
    }
    return any_changed;
}

/* =========================================================================
 * Pass 4: Induction Variable Simplification
 * ========================================================================= */

static bool iv_is_const_int(const OcIrFn *fn, OcValId v, uint64_t *out) {
    const OcIrInst *d = t3_def_inst(fn, v);
    if (d != NULL && d->op == OC_IR_CONST_INT) {
        if (out != NULL) *out = d->imm_u64;
        return true;
    }
    return false;
}

bool oc_ir_pass_iv_simplify(OcIrFn *fn, OcIrOptStats *stats) {
    if (fn == NULL || fn->is_extern || fn->block_count < 2u) return false;

    OcT3Dom dom;
    t3_dom_build(fn, &dom);

    bool *in_loop = (bool *)calloc(fn->block_count, sizeof(bool));
    OcBlockId *worklist = (OcBlockId *)malloc(fn->block_count * sizeof(OcBlockId));
    OC_ASSERT(in_loop && worklist);

    bool any_changed = false;

    for (size_t r = 0; r < dom.rpo_count; r++) {
        OcBlockId header = dom.rpo_order[r];
        if (header == 0u || fn->blocks[header].param_count == 0) continue;

        bool has_backedge = false;
        memset(in_loop, 0, fn->block_count * sizeof(bool));
        for (size_t p = dom.pred_off[header]; p < dom.pred_off[header + 1u]; p++) {
            OcBlockId pred = dom.pred_data[p];
            if (t3_dominates(&dom, header, pred)) {
                has_backedge = true;
                collect_natural_loop(&dom, header, pred, in_loop, worklist);
            }
        }
        if (!has_backedge) continue;

        /* Simplify derived induction arithmetic inside the loop:
         *   (iv + c1) + c2 -> iv + (c1 + c2)
         *   (iv * c1) * c2 -> iv * (c1 * c2)
         */
        for (size_t ri = 0; ri < dom.rpo_count; ri++) {
            OcBlockId b = dom.rpo_order[ri];
            if (!in_loop[b]) continue;
            OcIrBlock *blk = &fn->blocks[b];
            for (size_t i = 0; i < blk->inst_count; i++) {
                OcIrInst *inst = &blk->insts[i];
                if (inst->is_dead || inst->type == NULL || !oc_type_is_int(inst->type)) continue;

                if (inst->op == OC_IR_ADD || inst->op == OC_IR_WRAP_ADD) {
                    uint64_t c2 = 0;
                    if (iv_is_const_int(fn, inst->op1, &c2)) {
                        const OcIrInst *d0 = t3_def_inst(fn, inst->op0);
                        uint64_t c1 = 0;
                        if (d0 != NULL && (d0->op == OC_IR_ADD || d0->op == OC_IR_WRAP_ADD) &&
                            oc_type_eq(d0->type, inst->type) && iv_is_const_int(fn, d0->op1, &c1)) {
                            OcValId base = d0->op0;
                            OcValId csum = oc_ir_opt_insert_entry_const_int(fn, inst->type, c1 + c2);
                            /* Re-fetch inst pointer in case entry block realloc'd */
                            inst = &fn->blocks[b].insts[i];
                            inst->op0 = base;
                            inst->op1 = csum;
                            any_changed = true;
                            if (stats != NULL) stats->iv_simplified++;
                        }
                    }
                } else if (inst->op == OC_IR_MUL || inst->op == OC_IR_WRAP_MUL) {
                    uint64_t c2 = 0;
                    if (iv_is_const_int(fn, inst->op1, &c2)) {
                        const OcIrInst *d0 = t3_def_inst(fn, inst->op0);
                        uint64_t c1 = 0;
                        if (d0 != NULL && (d0->op == OC_IR_MUL || d0->op == OC_IR_WRAP_MUL) &&
                            oc_type_eq(d0->type, inst->type) && iv_is_const_int(fn, d0->op1, &c1)) {
                            OcValId base = d0->op0;
                            OcValId cprod = oc_ir_opt_insert_entry_const_int(fn, inst->type, c1 * c2);
                            inst = &fn->blocks[b].insts[i];
                            inst->op0 = base;
                            inst->op1 = cprod;
                            any_changed = true;
                            if (stats != NULL) stats->iv_simplified++;
                        }
                    }
                }
            }
        }
    }

    free(in_loop);
    free(worklist);
    t3_dom_free(&dom);
    if (any_changed) {
        oc_ir_fn_reindex_defs(fn);
    }
    return any_changed;
}

/* =========================================================================
 * Pass 5: Tail-Call Optimization (Direct Self-Tail-Recursion -> Loop)
 * ========================================================================= */

bool oc_ir_pass_tco(OcIrFn *fn, OcIrOptStats *stats) {
    if (fn == NULL || fn->is_extern || fn->block_count == 0) return false;

    /* Ensure no stack slot address escapes the function frame */
    for (size_t s = 0; s < fn->slot_count; s++) {
        if (!fn->slots[s].promoted && fn->slots[s].addr_taken) {
            return false;
        }
    }

    size_t param_count = fn->blocks[0].param_count;

    /* Detect direct self-tail calls: `v = call self(args...); ret v` or void `call self(...); ret` */
    size_t tail_count = 0;
    for (size_t b = 0; b < fn->block_count; b++) {
        const OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed || blk->inst_count < 2u) continue;
        const OcIrInst *ret = &blk->insts[blk->inst_count - 1u];
        if (ret->op != OC_IR_RET) continue;

        /* Find immediately preceding live instruction */
        size_t ci = blk->inst_count - 1u;
        while (ci > 0 && blk->insts[ci - 1u].is_dead) ci--;
        if (ci == 0) continue;
        const OcIrInst *call = &blk->insts[ci - 1u];
        if (call->op != OC_IR_CALL) continue;
        if (!oc_str_eq(call->str_val, fn->name)) continue;
        if (call->arg_count != param_count) continue;

        bool match = (call->result == OC_VAL_INVALID && ret->op0 == OC_VAL_INVALID) ||
                     (call->result != OC_VAL_INVALID && call->result == ret->op0);
        if (match) tail_count++;
    }

    if (tail_count == 0) return false;

    /* Create `tco.loop` header block holding moved body of entry block 0 */
    OcBlockId header = oc_ir_block_new(fn, OC_STR_LIT("tco.loop"));
    OcValId *orig_params = NULL;
    OcValId *loop_params = NULL;
    if (param_count > 0) {
        orig_params = (OcValId *)malloc(param_count * sizeof(OcValId));
        loop_params = (OcValId *)malloc(param_count * sizeof(OcValId));
        OC_ASSERT(orig_params && loop_params);
        for (size_t p = 0; p < param_count; p++) {
            orig_params[p] = fn->blocks[0].params[p];
            loop_params[p] = oc_ir_block_add_param(fn, header, fn->values[orig_params[p]].type);
        }
    }

    /* Replace all uses of entry block params with loop header params */
    if (param_count > 0) {
        OcValId *repl = (OcValId *)malloc(fn->val_count * sizeof(OcValId));
        OC_ASSERT(repl != NULL);
        for (size_t v = 0; v < fn->val_count; v++) repl[v] = (OcValId)v;
        for (size_t p = 0; p < param_count; p++) repl[orig_params[p]] = loop_params[p];
        oc_ir_opt_rewrite_uses(fn, repl);
        free(repl);
    }

    /* Move all instructions from entry block 0 into `header` */
    OcIrInst *moved_insts = fn->blocks[0].insts;
    size_t moved_count = fn->blocks[0].inst_count;
    size_t moved_cap = fn->blocks[0].inst_cap;

    fn->blocks[0].insts = NULL;
    fn->blocks[0].inst_count = 0;
    fn->blocks[0].inst_cap = 0;

    fn->blocks[header].insts = moved_insts;
    fn->blocks[header].inst_count = moved_count;
    fn->blocks[header].inst_cap = moved_cap;

    /* Entry block 0 becomes a clean trampoline: br tco.loop(orig_p0, ...) */
    oc_ir_emit_br(fn, 0u, header, orig_params, param_count);

    /* Rewrite each self-tail-call + ret into `br tco.loop(call_args...)` */
    for (size_t b = 1; b < fn->block_count; b++) {
        OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed || blk->inst_count < 2u) continue;
        OcIrInst *ret = &blk->insts[blk->inst_count - 1u];
        if (ret->op != OC_IR_RET) continue;

        size_t ci = blk->inst_count - 1u;
        while (ci > 0 && blk->insts[ci - 1u].is_dead) ci--;
        if (ci == 0) continue;
        OcIrInst *call = &blk->insts[ci - 1u];
        if (call->op != OC_IR_CALL || !oc_str_eq(call->str_val, fn->name) ||
            call->arg_count != param_count) {
            continue;
        }
        bool match = (call->result == OC_VAL_INVALID && ret->op0 == OC_VAL_INVALID) ||
                     (call->result != OC_VAL_INVALID && call->result == ret->op0);
        if (!match) continue;

        ret->op = OC_IR_BR;
        ret->op0 = OC_VAL_INVALID;
        ret->op1 = OC_VAL_INVALID;
        oc_ir_branch_init(&ret->br_true, header);
        if (call->arg_count > 0) {
            oc_ir_branch_set_args(&ret->br_true, call->args, call->arg_count);
        }
        call->is_dead = true;
        if (stats != NULL) stats->tail_calls_optimized++;
    }

    free(orig_params);
    free(loop_params);

    oc_ir_opt_compact_dead(fn);
    return true;
}

/* =========================================================================
 * Pass 6: Escape-Driven Stack Promotion (Non-Escaping malloc -> Stack Slot)
 * ========================================================================= */

bool oc_ir_pass_escape_stack_promote(OcIrFn *fn, const OcTypeTable *types, OcIrOptStats *stats) {
    if (fn == NULL || fn->is_extern || fn->block_count == 0 || fn->val_count == 0) {
        return false;
    }

    OcT3Dom dom;
    t3_dom_build(fn, &dom);

    /* Mark blocks that are inside any loop so we don't stack-promote loop-allocated buffers */
    bool *in_any_loop = (bool *)calloc(fn->block_count, sizeof(bool));
    OcBlockId *wl = (OcBlockId *)malloc(fn->block_count * sizeof(OcBlockId));
    OC_ASSERT(in_any_loop && wl);
    for (size_t r = 0; r < dom.rpo_count; r++) {
        OcBlockId h = dom.rpo_order[r];
        for (size_t p = dom.pred_off[h]; p < dom.pred_off[h + 1u]; p++) {
            OcBlockId pred = dom.pred_data[p];
            if (t3_dominates(&dom, h, pred)) {
                collect_natural_loop(&dom, h, pred, in_any_loop, wl);
            }
        }
    }

    bool any_changed = false;
    bool *derived = (bool *)calloc(fn->val_count, sizeof(bool));
    OC_ASSERT(derived != NULL);

    for (size_t b = 0; b < fn->block_count; b++) {
        if (fn->blocks[b].removed || in_any_loop[b]) continue;
        for (size_t i = 0; i < fn->blocks[b].inst_count; i++) {
            OcIrInst *inst = &fn->blocks[b].insts[i];
            if (inst->is_dead || inst->op != OC_IR_CALL || inst->result == OC_VAL_INVALID) continue;
            if (!oc_str_eq_cstr(inst->str_val, "malloc") || inst->arg_count != 1u) continue;

            uint64_t alloc_bytes = 0;
            if (!iv_is_const_int(fn, inst->args[0], &alloc_bytes)) continue;
            if (alloc_bytes == 0 || alloc_bytes > 256u) continue;

            /* Compute transitive set of values derived from `inst->result` */
            memset(derived, 0, fn->val_count * sizeof(bool));
            derived[inst->result] = true;

            bool escaped = false;
            bool grew = true;
            while (grew && !escaped) {
                grew = false;
                for (size_t bb = 0; bb < fn->block_count && !escaped; bb++) {
                    const OcIrBlock *blk = &fn->blocks[bb];
                    if (blk->removed) continue;
                    for (size_t k = 0; k < blk->inst_count && !escaped; k++) {
                        const OcIrInst *u = &blk->insts[k];
                        if (u->is_dead) continue;

                        bool uses_op0 = (u->op0 != OC_VAL_INVALID && u->op0 < fn->val_count && derived[u->op0]);
                        bool uses_op1 = (u->op1 != OC_VAL_INVALID && u->op1 < fn->val_count && derived[u->op1]);
                        bool uses_arg = false;
                        for (size_t a = 0; a < u->arg_count; a++) {
                            if (u->args[a] < fn->val_count && derived[u->args[a]]) {
                                uses_arg = true;
                                break;
                            }
                        }
                        for (size_t a = 0; a < u->br_true.arg_count; a++) {
                            if (u->br_true.args[a] < fn->val_count && derived[u->br_true.args[a]]) {
                                escaped = true;
                            }
                        }
                        for (size_t a = 0; a < u->br_false.arg_count; a++) {
                            if (u->br_false.args[a] < fn->val_count && derived[u->br_false.args[a]]) {
                                escaped = true;
                            }
                        }
                        if (escaped) break;
                        if (!uses_op0 && !uses_op1 && !uses_arg) continue;

                        switch (u->op) {
                            case OC_IR_OPT_IS_SOME:
                            case OC_IR_NULL_CHECK:
                            case OC_IR_CMP_EQ:
                            case OC_IR_CMP_NE:
                            case OC_IR_SLICE_LEN:
                                break; /* Pure non-escaping observation */

                            case OC_IR_LOAD:
                                if (uses_op0) {
                                    break; /* Reading through pointer doesn't escape pointer */
                                }
                                escaped = true;
                                break;

                            case OC_IR_STORE:
                                if (uses_op1) {
                                    escaped = true; /* Storing pointer itself into memory escapes */
                                }
                                break;

                            case OC_IR_COPY:
                            case OC_IR_OPT_UNWRAP:
                            case OC_IR_OPT_SOME:
                            case OC_IR_CAST:
                            case OC_IR_PTR_ADD:
                            case OC_IR_INDEX_ADDR:
                            case OC_IR_FIELD_ADDR:
                            case OC_IR_SLICE_PTR:
                                if (u->result != OC_VAL_INVALID && u->result < fn->val_count &&
                                    !derived[u->result]) {
                                    derived[u->result] = true;
                                    grew = true;
                                }
                                break;

                            case OC_IR_SLICE_MAKE:
                                if (uses_op0 && u->result != OC_VAL_INVALID && u->result < fn->val_count &&
                                    !derived[u->result]) {
                                    derived[u->result] = true;
                                    grew = true;
                                }
                                break;

                            case OC_IR_CALL:
                                if (oc_str_eq_cstr(u->str_val, "free") && u->arg_count == 1u) {
                                    break; /* Matching free() will be eliminated */
                                }
                                escaped = true;
                                break;

                            default:
                                escaped = true;
                                break;
                        }
                    }
                }
            }

            if (escaped) continue;

            /* Promote malloc(alloc_bytes) to a local stack slot `[alloc_bytes]u8` */
            OcType *arr_ty = oc_type_array((OcTypeTable *)types, types->ty_u8, alloc_bytes);
            OcSlotId slot = oc_ir_slot_new(fn, OC_STR_LIT(".stack_buf"), arr_ty);
            fn->slots[slot].addr_taken = true;

            /* Rewrite malloc call in-place to OC_IR_SLOT_ADDR (produces pointer bit pattern) */
            free(inst->args);
            inst->args = NULL;
            inst->arg_count = 0;
            inst->op = OC_IR_SLOT_ADDR;
            inst->slot = slot;
            inst->op0 = OC_VAL_INVALID;
            inst->op1 = OC_VAL_INVALID;

            /* Mark matching free(derived) calls dead */
            for (size_t bb = 0; bb < fn->block_count; bb++) {
                OcIrBlock *blk = &fn->blocks[bb];
                if (blk->removed) continue;
                for (size_t k = 0; k < blk->inst_count; k++) {
                    OcIrInst *u = &blk->insts[k];
                    if (u->is_dead || u->op != OC_IR_CALL) continue;
                    if (oc_str_eq_cstr(u->str_val, "free") && u->arg_count == 1u &&
                        u->args[0] < fn->val_count && derived[u->args[0]]) {
                        u->is_dead = true;
                    }
                }
            }

            any_changed = true;
            if (stats != NULL) stats->allocs_stack_promoted++;
        }
    }

    free(derived);
    free(in_any_loop);
    free(wl);
    t3_dom_free(&dom);
    if (any_changed) {
        oc_ir_opt_compact_dead(fn);
    }
    return any_changed;
}

/* =========================================================================
 * Pass 7: Whole-Module Function Inlining
 * ========================================================================= */

static size_t count_live_insts(const OcIrFn *fn) {
    size_t n = 0;
    for (size_t b = 0; b < fn->block_count; b++) {
        if (fn->blocks[b].removed) continue;
        for (size_t i = 0; i < fn->blocks[b].inst_count; i++) {
            if (!fn->blocks[b].insts[i].is_dead) n++;
        }
    }
    return n;
}

static bool fn_calls_name(const OcIrFn *fn, OcStr target) {
    for (size_t b = 0; b < fn->block_count; b++) {
        if (fn->blocks[b].removed) continue;
        for (size_t i = 0; i < fn->blocks[b].inst_count; i++) {
            const OcIrInst *inst = &fn->blocks[b].insts[i];
            if (!inst->is_dead && inst->op == OC_IR_CALL && oc_str_eq(inst->str_val, target)) {
                return true;
            }
        }
    }
    return false;
}

static OcIrFn *find_module_fn(OcIrModule *mod, OcStr name) {
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (oc_str_eq(mod->fns[i]->name, name)) {
            return mod->fns[i];
        }
    }
    return NULL;
}

static bool inline_call_site(OcIrFn *caller, OcBlockId call_bb, size_t call_idx,
                             const OcIrFn *callee) {
    /* Snapshot call info before any reallocs */
    OcIrInst call_snap = caller->blocks[call_bb].insts[call_idx];
    size_t argc = call_snap.arg_count;
    OcValId *call_args = NULL;
    if (argc > 0) {
        call_args = (OcValId *)malloc(argc * sizeof(OcValId));
        OC_ASSERT(call_args != NULL);
        memcpy(call_args, call_snap.args, argc * sizeof(OcValId));
    }
    OcValId orig_call_res = call_snap.result;
    const OcType *ret_ty = call_snap.type;

    /* 1. Create continuation block holding instructions after call_idx */
    OcBlockId cont_bb = oc_ir_block_new(caller, OC_STR_LIT("inl.cont"));
    OcValId cont_ret_param = OC_VAL_INVALID;
    if (orig_call_res != OC_VAL_INVALID) {
        cont_ret_param = oc_ir_block_add_param(caller, cont_bb, ret_ty);
    }

    size_t tail_count = caller->blocks[call_bb].inst_count - (call_idx + 1u);
    for (size_t k = 0; k < tail_count; k++) {
        OcIrInst moved = caller->blocks[call_bb].insts[call_idx + 1u + k];
        oc_ir_block_append(caller, cont_bb, moved);
    }

    /* Truncate call_bb before the call instruction */
    free(caller->blocks[call_bb].insts[call_idx].args);
    caller->blocks[call_bb].insts[call_idx].args = NULL;
    caller->blocks[call_bb].inst_count = call_idx;

    /* 2. Clone callee slots into caller */
    OcSlotId *slot_map = NULL;
    if (callee->slot_count > 0) {
        slot_map = (OcSlotId *)malloc(callee->slot_count * sizeof(OcSlotId));
        OC_ASSERT(slot_map != NULL);
        for (size_t s = 0; s < callee->slot_count; s++) {
            slot_map[s] = oc_ir_slot_new(caller, callee->slots[s].name, callee->slots[s].type);
            caller->slots[slot_map[s]].addr_taken = callee->slots[s].addr_taken;
            caller->slots[slot_map[s]].promoted = callee->slots[s].promoted;
        }
    }

    /* 3. Clone callee blocks and block parameters */
    OcBlockId *block_map = (OcBlockId *)malloc(callee->block_count * sizeof(OcBlockId));
    OcValId *val_map = (OcValId *)malloc((callee->val_count > 0 ? callee->val_count : 1u) * sizeof(OcValId));
    OC_ASSERT(block_map && val_map);
    for (size_t b = 0; b < callee->block_count; b++) block_map[b] = OC_BLOCK_INVALID;
    for (size_t v = 0; v < callee->val_count; v++) val_map[v] = OC_VAL_INVALID;

    for (size_t b = 0; b < callee->block_count; b++) {
        if (callee->blocks[b].removed) continue;
        block_map[b] = oc_ir_block_new(caller, callee->blocks[b].label);
        if (b == 0u) {
            /* Entry block params map directly to call arguments */
            for (size_t p = 0; p < callee->blocks[0].param_count; p++) {
                val_map[callee->blocks[0].params[p]] = call_args[p];
            }
        } else {
            for (size_t p = 0; p < callee->blocks[b].param_count; p++) {
                OcValId old_p = callee->blocks[b].params[p];
                val_map[old_p] = oc_ir_block_add_param(caller, block_map[b], callee->values[old_p].type);
            }
        }
    }

    /* Pre-allocate new OcValIds for all non-dead callee instruction results */
    for (size_t b = 0; b < callee->block_count; b++) {
        if (callee->blocks[b].removed) continue;
        for (size_t i = 0; i < callee->blocks[b].inst_count; i++) {
            const OcIrInst *ci = &callee->blocks[b].insts[i];
            if (ci->is_dead || ci->result == OC_VAL_INVALID) continue;
            val_map[ci->result] = oc_ir_val_new(caller, ci->type, OC_VAL_INST, block_map[b], 0u);
        }
    }

    /* 4. Clone callee instructions into mapped blocks */
    for (size_t b = 0; b < callee->block_count; b++) {
        if (callee->blocks[b].removed) continue;
        OcBlockId dst_bb = block_map[b];
        for (size_t i = 0; i < callee->blocks[b].inst_count; i++) {
            const OcIrInst *src = &callee->blocks[b].insts[i];
            if (src->is_dead) continue;

            if (src->op == OC_IR_RET) {
                if (cont_ret_param != OC_VAL_INVALID && src->op0 != OC_VAL_INVALID) {
                    OcValId rv = val_map[src->op0];
                    oc_ir_emit_br(caller, dst_bb, cont_bb, &rv, 1u);
                } else {
                    oc_ir_emit_br(caller, dst_bb, cont_bb, NULL, 0u);
                }
                continue;
            }

            OcIrInst cloned = *src;
            cloned.result = (src->result != OC_VAL_INVALID) ? val_map[src->result] : OC_VAL_INVALID;
            cloned.op0 = (src->op0 != OC_VAL_INVALID) ? val_map[src->op0] : OC_VAL_INVALID;
            cloned.op1 = (src->op1 != OC_VAL_INVALID) ? val_map[src->op1] : OC_VAL_INVALID;
            if (src->slot != OC_SLOT_INVALID && slot_map != NULL) {
                cloned.slot = slot_map[src->slot];
            }

            cloned.args = NULL;
            if (src->arg_count > 0) {
                cloned.args = (OcValId *)malloc(src->arg_count * sizeof(OcValId));
                OC_ASSERT(cloned.args != NULL);
                for (size_t a = 0; a < src->arg_count; a++) {
                    cloned.args[a] = val_map[src->args[a]];
                }
            }

            oc_ir_branch_init(&cloned.br_true,
                              src->br_true.target != OC_BLOCK_INVALID ? block_map[src->br_true.target] : OC_BLOCK_INVALID);
            if (src->br_true.arg_count > 0) {
                OcValId *tmp_a = (OcValId *)malloc(src->br_true.arg_count * sizeof(OcValId));
                OC_ASSERT(tmp_a != NULL);
                for (size_t a = 0; a < src->br_true.arg_count; a++) {
                    tmp_a[a] = val_map[src->br_true.args[a]];
                }
                oc_ir_branch_set_args(&cloned.br_true, tmp_a, src->br_true.arg_count);
                free(tmp_a);
            }

            oc_ir_branch_init(&cloned.br_false,
                              src->br_false.target != OC_BLOCK_INVALID ? block_map[src->br_false.target] : OC_BLOCK_INVALID);
            if (src->br_false.arg_count > 0) {
                OcValId *tmp_a = (OcValId *)malloc(src->br_false.arg_count * sizeof(OcValId));
                OC_ASSERT(tmp_a != NULL);
                for (size_t a = 0; a < src->br_false.arg_count; a++) {
                    tmp_a[a] = val_map[src->br_false.args[a]];
                }
                oc_ir_branch_set_args(&cloned.br_false, tmp_a, src->br_false.arg_count);
                free(tmp_a);
            }

            oc_ir_block_append(caller, dst_bb, cloned);
        }
    }

    /* 5. Wire call_bb -> block_map[0] and rewrite uses of orig_call_res -> cont_ret_param */
    oc_ir_emit_br(caller, call_bb, block_map[0], NULL, 0u);

    if (orig_call_res != OC_VAL_INVALID && cont_ret_param != OC_VAL_INVALID) {
        OcValId *repl = (OcValId *)malloc(caller->val_count * sizeof(OcValId));
        OC_ASSERT(repl != NULL);
        for (size_t v = 0; v < caller->val_count; v++) repl[v] = (OcValId)v;
        repl[orig_call_res] = cont_ret_param;
        oc_ir_opt_rewrite_uses(caller, repl);
        free(repl);
    }

    oc_ir_fn_reindex_defs(caller);

    free(call_args);
    free(slot_map);
    free(block_map);
    free(val_map);
    return true;
}

bool oc_ir_pass_inline(OcIrModule *mod, OcIrOptStats *stats) {
    if (mod == NULL || mod->fn_count < 2u) return false;

    bool any_changed = false;

    for (size_t f = 0; f < mod->fn_count; f++) {
        OcIrFn *caller = mod->fns[f];
        if (caller->is_extern || caller->block_count == 0) continue;

        size_t inlines_in_fn = 0;
        bool progress = true;
        while (progress && inlines_in_fn < 8u &&
               count_live_insts(caller) <= 256u && caller->block_count <= 48u) {
            progress = false;
            for (size_t b = 0; b < caller->block_count && !progress; b++) {
                if (caller->blocks[b].removed) continue;
                for (size_t i = 0; i < caller->blocks[b].inst_count; i++) {
                    const OcIrInst *inst = &caller->blocks[b].insts[i];
                    if (inst->is_dead || inst->op != OC_IR_CALL) continue;

                    OcIrFn *callee = find_module_fn(mod, inst->str_val);
                    if (callee == NULL || callee->is_extern || callee == caller) continue;
                    if (callee->block_count == 0 || callee->block_count > 8u || callee->slot_count > 8u) continue;
                    if (inst->arg_count != callee->blocks[0].param_count) continue;
                    if (count_live_insts(callee) > 32u) continue;
                    if (fn_calls_name(callee, callee->name)) continue; /* No self-recursion */
                    if (fn_calls_name(callee, caller->name)) continue; /* No mutual recursion */

                    if (inline_call_site(caller, (OcBlockId)b, i, callee)) {
                        inlines_in_fn++;
                        any_changed = true;
                        progress = true;
                        if (stats != NULL) stats->calls_inlined++;
                        break;
                    }
                }
            }
        }
    }

    return any_changed;
}

/* =========================================================================
 * Pass 8: SSE2 Auto-Vectorization Foundation
 * ========================================================================= */

static bool is_vectorizable_binop(OcIrOp op, const OcType *ty) {
    if (ty == NULL) return false;
    if (ty->kind == OC_TY_I32 || ty->kind == OC_TY_U32) {
        return op == OC_IR_ADD || op == OC_IR_SUB ||
               op == OC_IR_WRAP_ADD || op == OC_IR_WRAP_SUB;
    }
    if (ty->kind == OC_TY_F32) {
        return op == OC_IR_ADD || op == OC_IR_SUB || op == OC_IR_MUL;
    }
    return false;
}

static bool match_indexed_ptr(const OcIrFn *fn, OcValId addr, OcValId iv,
                              OcBlockId cond_bb, OcBlockId body_bb, OcValId *out_base) {
    const OcIrInst *ai = t3_def_inst(fn, addr);
    if (ai == NULL) return false;
    if (ai->op != OC_IR_INDEX_ADDR && ai->op != OC_IR_PTR_ADD) return false;
    if (ai->op1 != iv) return false;
    OcValId base = ai->op0;
    if (base == OC_VAL_INVALID || base >= fn->val_count) return false;
    OcBlockId def_bb = fn->values[base].def_block;
    if (def_bb == cond_bb || def_bb == body_bb) return false;
    *out_base = base;
    return true;
}

bool oc_ir_pass_auto_vectorize(OcIrFn *fn, OcIrOptStats *stats) {
    if (fn == NULL || fn->is_extern || fn->block_count < 3u) return false;

    OcT3Dom dom;
    t3_dom_build(fn, &dom);

    bool any_changed = false;

    for (size_t r = 0; r < dom.rpo_count; r++) {
        OcBlockId cond_bb = dom.rpo_order[r];
        if (cond_bb == 0u) continue;
        OcIrBlock *cblk = &fn->blocks[cond_bb];
        if (cblk->removed || cblk->param_count != 1u || cblk->inst_count < 2u) continue;

        /* Expect 2 preds: preheader (passing 0) and body_bb (passing iv + 1) */
        size_t p_start = dom.pred_off[cond_bb];
        size_t p_end = dom.pred_off[cond_bb + 1u];
        if (p_end - p_start != 2u) continue;

        OcBlockId p0 = dom.pred_data[p_start];
        OcBlockId p1 = dom.pred_data[p_start + 1u];
        OcBlockId pre_bb = OC_BLOCK_INVALID;
        OcBlockId body_bb = OC_BLOCK_INVALID;
        if (t3_dominates(&dom, cond_bb, p0) && !t3_dominates(&dom, cond_bb, p1)) {
            body_bb = p0;
            pre_bb = p1;
        } else if (t3_dominates(&dom, cond_bb, p1) && !t3_dominates(&dom, cond_bb, p0)) {
            body_bb = p1;
            pre_bb = p0;
        } else {
            continue;
        }

        /* Verify preheader passes constant 0 to cond_bb */
        const OcIrBlock *preblk = &fn->blocks[pre_bb];
        if (preblk->inst_count == 0) continue;
        const OcIrInst *pre_term = &preblk->insts[preblk->inst_count - 1u];
        const OcIrBranch *pre_br = NULL;
        if (pre_term->op == OC_IR_BR && pre_term->br_true.target == cond_bb) {
            pre_br = &pre_term->br_true;
        } else if (pre_term->op == OC_IR_BR_COND) {
            if (pre_term->br_true.target == cond_bb) pre_br = &pre_term->br_true;
            else if (pre_term->br_false.target == cond_bb) pre_br = &pre_term->br_false;
        }
        if (pre_br == NULL || pre_br->arg_count != 1u) continue;
        uint64_t init_val = 999u;
        if (!iv_is_const_int(fn, pre_br->args[0], &init_val) || init_val != 0u) continue;

        /* Verify cond_bb checks `iv < limit` and branches to body_bb / exit_bb */
        OcValId iv = cblk->params[0];
        OcIrInst *cterm = &cblk->insts[cblk->inst_count - 1u];
        if (cterm->op != OC_IR_BR_COND) continue;
        if (cterm->br_true.target != body_bb || cterm->br_true.arg_count != 0) continue;
        OcBlockId exit_bb = cterm->br_false.target;
        if (exit_bb == cond_bb || exit_bb == body_bb || cterm->br_false.arg_count != 0) continue;

        const OcIrInst *cmp = t3_def_inst(fn, cterm->op0);
        if (cmp == NULL || cmp->op != OC_IR_CMP_LT || cmp->op0 != iv) continue;
        OcValId limit_val = cmp->op1;
        if (limit_val == OC_VAL_INVALID || limit_val >= fn->val_count) continue;
        OcBlockId lim_bb = fn->values[limit_val].def_block;
        if (lim_bb == cond_bb || lim_bb == body_bb) continue;

        /* Verify body_bb has single pred cond_bb and loops back with `iv + 1` */
        if (dom.pred_off[body_bb + 1u] - dom.pred_off[body_bb] != 1u) continue;
        OcIrBlock *bblk = &fn->blocks[body_bb];
        if (bblk->removed || bblk->param_count != 0 || bblk->inst_count < 4u) continue;
        const OcIrInst *bterm = &bblk->insts[bblk->inst_count - 1u];
        if (bterm->op != OC_IR_BR || bterm->br_true.target != cond_bb || bterm->br_true.arg_count != 1u) continue;
        const OcIrInst *step_inst = t3_def_inst(fn, bterm->br_true.args[0]);
        uint64_t step_c = 0;
        if (step_inst == NULL || (step_inst->op != OC_IR_ADD && step_inst->op != OC_IR_WRAP_ADD) ||
            step_inst->op0 != iv || !iv_is_const_int(fn, step_inst->op1, &step_c) || step_c != 1u) {
            continue;
        }

        /* Inspect body instructions: must contain exactly 1 STORE of `load(a[iv]) <op> load(b[iv])`
         * into `dst[iv]`, with no calls, no other stores, and no unelided bounds checks != limit_val */
        const OcIrInst *store_inst = NULL;
        bool valid_body = true;
        for (size_t i = 0; i + 1u < bblk->inst_count; i++) {
            const OcIrInst *bi = &bblk->insts[i];
            if (bi->is_dead) continue;
            switch (bi->op) {
                case OC_IR_STORE:
                    if (store_inst != NULL) valid_body = false;
                    else store_inst = bi;
                    break;
                case OC_IR_BOUNDS_CHECK:
                    if (bi->op0 != iv || bi->op1 != limit_val) valid_body = false;
                    break;
                case OC_IR_LOAD:
                case OC_IR_INDEX_ADDR:
                case OC_IR_PTR_ADD:
                case OC_IR_ADD:
                case OC_IR_SUB:
                case OC_IR_MUL:
                case OC_IR_WRAP_ADD:
                case OC_IR_WRAP_SUB:
                case OC_IR_CONST_INT:
                case OC_IR_CAST:
                case OC_IR_SLICE_PTR:
                case OC_IR_SLICE_LEN:
                    break;
                default:
                    valid_body = false;
                    break;
            }
            if (!valid_body) break;
        }
        if (!valid_body || store_inst == NULL) continue;

        /* Match dst[iv] = a[iv] <op> b[iv] */
        OcValId dst_base = OC_VAL_INVALID, a_base = OC_VAL_INVALID, b_base = OC_VAL_INVALID;
        if (!match_indexed_ptr(fn, store_inst->op0, iv, cond_bb, body_bb, &dst_base)) continue;

        const OcIrInst *bin = t3_def_inst(fn, store_inst->op1);
        if (bin == NULL || !is_vectorizable_binop(bin->op, bin->type)) continue;
        const OcIrInst *ld_a = t3_def_inst(fn, bin->op0);
        const OcIrInst *ld_b = t3_def_inst(fn, bin->op1);
        if (ld_a == NULL || ld_b == NULL || ld_a->op != OC_IR_LOAD || ld_b->op != OC_IR_LOAD) continue;
        if (!match_indexed_ptr(fn, ld_a->op0, iv, cond_bb, body_bb, &a_base)) continue;
        if (!match_indexed_ptr(fn, ld_b->op0, iv, cond_bb, body_bb, &b_base)) continue;
        if (dst_base == a_base || dst_base == b_base) continue;

        /* Ensure no value defined inside body_bb or cond_bb is used outside the loop */
        bool escapes_loop = false;
        for (size_t b = 0; b < fn->block_count && !escapes_loop; b++) {
            if (fn->blocks[b].removed || b == cond_bb || b == body_bb) continue;
            for (size_t i = 0; i < fn->blocks[b].inst_count && !escapes_loop; i++) {
                const OcIrInst *u = &fn->blocks[b].insts[i];
                if (u->is_dead) continue;
                OcValId ops[2] = { u->op0, u->op1 };
                for (int k = 0; k < 2; k++) {
                    if (ops[k] != OC_VAL_INVALID && ops[k] < fn->val_count) {
                        OcBlockId db = fn->values[ops[k]].def_block;
                        if (db == cond_bb || db == body_bb) escapes_loop = true;
                    }
                }
                for (size_t a = 0; a < u->arg_count; a++) {
                    OcValId v = u->args[a];
                    if (v < fn->val_count && (fn->values[v].def_block == cond_bb || fn->values[v].def_block == body_bb)) {
                        escapes_loop = true;
                    }
                }
                for (size_t a = 0; a < u->br_true.arg_count; a++) {
                    OcValId v = u->br_true.args[a];
                    if (v < fn->val_count && (fn->values[v].def_block == cond_bb || fn->values[v].def_block == body_bb)) {
                        escapes_loop = true;
                    }
                }
                for (size_t a = 0; a < u->br_false.arg_count; a++) {
                    OcValId v = u->br_false.args[a];
                    if (v < fn->val_count && (fn->values[v].def_block == cond_bb || fn->values[v].def_block == body_bb)) {
                        escapes_loop = true;
                    }
                }
            }
        }
        if (escapes_loop) continue;

        /* Rewrite loop into a single OC_IR_SIMD_BINOP + br exit_bb! */
        OcIrOp elem_op = bin->op;
        const OcType *elem_ty = bin->type;

        /* Clear cond_bb instructions & emit OC_IR_SIMD_BINOP + br exit_bb */
        for (size_t i = 0; i < cblk->inst_count; i++) {
            free(cblk->insts[i].args);
            oc_ir_branch_free(&cblk->insts[i].br_true);
            oc_ir_branch_free(&cblk->insts[i].br_false);
        }
        cblk->inst_count = 0;

        OcIrInst simd;
        memset(&simd, 0, sizeof(simd));
        simd.op = OC_IR_SIMD_BINOP;
        simd.result = OC_VAL_INVALID;
        simd.type = elem_ty;
        simd.op0 = OC_VAL_INVALID;
        simd.op1 = OC_VAL_INVALID;
        simd.slot = OC_SLOT_INVALID;
        simd.imm_u64 = (uint64_t)elem_op;
        simd.arg_count = 4u;
        simd.args = (OcValId *)malloc(4u * sizeof(OcValId));
        OC_ASSERT(simd.args != NULL);
        simd.args[0] = dst_base;
        simd.args[1] = a_base;
        simd.args[2] = b_base;
        simd.args[3] = limit_val;
        oc_ir_branch_init(&simd.br_true, OC_BLOCK_INVALID);
        oc_ir_branch_init(&simd.br_false, OC_BLOCK_INVALID);
        oc_ir_block_append(fn, cond_bb, simd);
        oc_ir_emit_br(fn, cond_bb, exit_bb, NULL, 0u);

        bblk->removed = true;
        any_changed = true;
        if (stats != NULL) stats->loops_vectorized++;
        break; /* Rebuild dominators if multiple loops exist */
    }

    t3_dom_free(&dom);
    if (any_changed) {
        oc_ir_fn_reindex_defs(fn);
    }
    return any_changed;
}
