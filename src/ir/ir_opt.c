#include "ir/ir_opt.h"

#include <string.h>

/* --- Shared Integer Constant Helpers --- */

uint64_t oc_ir_opt_mask_int(const OcType *type, uint64_t raw) {
    if (type == NULL) return raw;
    switch (type->kind) {
        case OC_TY_I8:
        case OC_TY_U8:  return raw & UINT64_C(0xFF);
        case OC_TY_I16:
        case OC_TY_U16: return raw & UINT64_C(0xFFFF);
        case OC_TY_I32:
        case OC_TY_U32: return raw & UINT64_C(0xFFFFFFFF);
        default:        return raw;
    }
}

int64_t oc_ir_opt_sext_int(const OcType *type, uint64_t raw) {
    if (type == NULL) return (int64_t)raw;
    switch (type->kind) {
        case OC_TY_I8:  return (int64_t)(int8_t)(raw & UINT64_C(0xFF));
        case OC_TY_I16: return (int64_t)(int16_t)(raw & UINT64_C(0xFFFF));
        case OC_TY_I32: return (int64_t)(int32_t)(raw & UINT64_C(0xFFFFFFFF));
        default:        return (int64_t)raw;
    }
}

/* --- Shared Rewrite, Compaction & Entry Materialization Helpers --- */

static OcValId resolve_repl(const OcValId *repl, size_t val_count, OcValId v) {
    if (v == OC_VAL_INVALID || v >= val_count) return v;
    size_t hops = 0;
    while (v < val_count && repl[v] != v && repl[v] != OC_VAL_INVALID && hops < val_count) {
        v = repl[v];
        hops++;
    }
    return v;
}

void oc_ir_opt_rewrite_uses(OcIrFn *fn, const OcValId *repl) {
    size_t vc = fn->val_count;
    for (size_t b = 0; b < fn->block_count; b++) {
        OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed) continue;
        for (size_t i = 0; i < blk->inst_count; i++) {
            OcIrInst *inst = &blk->insts[i];
            if (inst->is_dead) continue;
            if (inst->op0 != OC_VAL_INVALID) {
                inst->op0 = resolve_repl(repl, vc, inst->op0);
            }
            if (inst->op1 != OC_VAL_INVALID) {
                inst->op1 = resolve_repl(repl, vc, inst->op1);
            }
            for (size_t a = 0; a < inst->arg_count; a++) {
                inst->args[a] = resolve_repl(repl, vc, inst->args[a]);
            }
            for (size_t a = 0; a < inst->br_true.arg_count; a++) {
                inst->br_true.args[a] = resolve_repl(repl, vc, inst->br_true.args[a]);
            }
            for (size_t a = 0; a < inst->br_false.arg_count; a++) {
                inst->br_false.args[a] = resolve_repl(repl, vc, inst->br_false.args[a]);
            }
        }
    }
}

void oc_ir_opt_compact_dead(OcIrFn *fn) {
    for (size_t b = 0; b < fn->block_count; b++) {
        OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed) continue;
        size_t dst = 0;
        for (size_t i = 0; i < blk->inst_count; i++) {
            if (blk->insts[i].is_dead) {
                free(blk->insts[i].args);
                oc_ir_branch_free(&blk->insts[i].br_true);
                oc_ir_branch_free(&blk->insts[i].br_false);
                continue;
            }
            if (dst != i) {
                blk->insts[dst] = blk->insts[i];
            }
            dst++;
        }
        blk->inst_count = dst;
    }
    oc_ir_fn_reindex_defs(fn);
}

static OcValId insert_at_entry_start(OcIrFn *fn, OcIrInst inst) {
    OcIrBlock *entry = &fn->blocks[0];
    if (entry->inst_count >= entry->inst_cap) {
        size_t nc = entry->inst_cap == 0 ? 16u : entry->inst_cap * 2u;
        OcIrInst *next = (OcIrInst *)realloc(entry->insts, nc * sizeof(OcIrInst));
        OC_ASSERT(next != NULL);
        entry->insts = next;
        entry->inst_cap = nc;
    }
    if (entry->inst_count > 0) {
        memmove(&entry->insts[1], &entry->insts[0], entry->inst_count * sizeof(OcIrInst));
    }
    entry->insts[0] = inst;
    entry->inst_count++;

    for (size_t idx = 0; idx < entry->inst_count; idx++) {
        OcValId r = entry->insts[idx].result;
        if (r != OC_VAL_INVALID && r < fn->val_count) {
            fn->values[r].def_kind = OC_VAL_INST;
            fn->values[r].def_block = 0u;
            fn->values[r].def_index = (uint32_t)idx;
            fn->values[r].is_dead = entry->insts[idx].is_dead;
        }
    }
    return inst.result;
}

OcValId oc_ir_opt_insert_entry_const_int(OcIrFn *fn, const OcType *type, uint64_t val) {
    OcValId id = oc_ir_val_new(fn, type, OC_VAL_INST, 0u, 0u);
    OcIrInst inst;
    memset(&inst, 0, sizeof(inst));
    inst.op = OC_IR_CONST_INT;
    inst.result = id;
    inst.type = type;
    inst.op0 = OC_VAL_INVALID;
    inst.op1 = OC_VAL_INVALID;
    inst.slot = OC_SLOT_INVALID;
    inst.imm_u64 = oc_ir_opt_mask_int(type, val);
    inst.br_true.target = OC_BLOCK_INVALID;
    inst.br_false.target = OC_BLOCK_INVALID;
    return insert_at_entry_start(fn, inst);
}

OcValId oc_ir_opt_insert_entry_const_bool(OcIrFn *fn, const OcType *bool_ty, bool val) {
    OcValId id = oc_ir_val_new(fn, bool_ty, OC_VAL_INST, 0u, 0u);
    OcIrInst inst;
    memset(&inst, 0, sizeof(inst));
    inst.op = OC_IR_CONST_BOOL;
    inst.result = id;
    inst.type = bool_ty;
    inst.op0 = OC_VAL_INVALID;
    inst.op1 = OC_VAL_INVALID;
    inst.slot = OC_SLOT_INVALID;
    inst.imm_bool = val;
    inst.br_true.target = OC_BLOCK_INVALID;
    inst.br_false.target = OC_BLOCK_INVALID;
    return insert_at_entry_start(fn, inst);
}

static OcValId insert_entry_default_val(OcIrFn *fn, const OcType *type) {
    if (oc_type_is_int(type)) {
        return oc_ir_opt_insert_entry_const_int(fn, type, 0u);
    }
    if (type->kind == OC_TY_BOOL) {
        return oc_ir_opt_insert_entry_const_bool(fn, type, false);
    }
    OcValId id = oc_ir_val_new(fn, type, OC_VAL_INST, 0u, 0u);
    OcIrInst inst;
    memset(&inst, 0, sizeof(inst));
    inst.result = id;
    inst.type = type;
    inst.op0 = OC_VAL_INVALID;
    inst.op1 = OC_VAL_INVALID;
    inst.slot = OC_SLOT_INVALID;
    inst.br_true.target = OC_BLOCK_INVALID;
    inst.br_false.target = OC_BLOCK_INVALID;
    if (oc_type_is_float(type)) {
        inst.op = OC_IR_CONST_FLOAT;
        inst.imm_f64 = 0.0;
    } else if (type->kind == OC_TY_OPTIONAL) {
        inst.op = OC_IR_CONST_NULL;
    } else {
        inst.op = OC_IR_CONST_STR;
        inst.str_val = OC_STR_LIT("\"\"");
    }
    return insert_at_entry_start(fn, inst);
}

/* --- CFG & Dominator Helper --- */

typedef struct {
    size_t n;
    bool *reachable;
    uint32_t *rpo_num;
    OcBlockId *rpo_order;
    size_t rpo_count;
    OcBlockId *idom;

    OcBlockId *preds;
    size_t *pred_off;

    OcBlockId *dom_children;
    size_t *dom_child_off;
} OcCfgDom;

static void cfg_dfs(const OcIrFn *fn, OcBlockId b, bool *vis, OcBlockId *post, size_t *pc) {
    if (b >= fn->block_count || fn->blocks[b].removed || vis[b]) return;
    vis[b] = true;
    const OcIrBlock *blk = &fn->blocks[b];
    if (blk->inst_count > 0) {
        const OcIrInst *t = &blk->insts[blk->inst_count - 1u];
        if (t->op == OC_IR_BR) {
            cfg_dfs(fn, t->br_true.target, vis, post, pc);
        } else if (t->op == OC_IR_BR_COND) {
            cfg_dfs(fn, t->br_true.target, vis, post, pc);
            cfg_dfs(fn, t->br_false.target, vis, post, pc);
        }
    }
    post[(*pc)++] = b;
}

static OcBlockId cfg_intersect(const OcCfgDom *cd, OcBlockId a, OcBlockId b) {
    while (a != b) {
        while (cd->rpo_num[a] > cd->rpo_num[b]) a = cd->idom[a];
        while (cd->rpo_num[b] > cd->rpo_num[a]) b = cd->idom[b];
    }
    return a;
}

static void cfg_dom_build(const OcIrFn *fn, OcCfgDom *cd) {
    memset(cd, 0, sizeof(*cd));
    size_t n = fn->block_count;
    cd->n = n;
    if (n == 0) return;

    cd->reachable = (bool *)calloc(n, sizeof(bool));
    cd->rpo_num = (uint32_t *)malloc(n * sizeof(uint32_t));
    cd->rpo_order = (OcBlockId *)malloc(n * sizeof(OcBlockId));
    cd->idom = (OcBlockId *)malloc(n * sizeof(OcBlockId));
    OC_ASSERT(cd->reachable && cd->rpo_num && cd->rpo_order && cd->idom);

    for (size_t i = 0; i < n; i++) {
        cd->rpo_num[i] = UINT32_MAX;
        cd->idom[i] = OC_BLOCK_INVALID;
    }

    OcBlockId *post = (OcBlockId *)malloc(n * sizeof(OcBlockId));
    size_t pc = 0;
    cfg_dfs(fn, 0u, cd->reachable, post, &pc);
    cd->rpo_count = pc;
    for (size_t i = 0; i < pc; i++) {
        OcBlockId bid = post[pc - 1u - i];
        cd->rpo_order[i] = bid;
        cd->rpo_num[bid] = (uint32_t)i;
    }
    free(post);

    /* Build predecessor CSR */
    size_t *pcount = (size_t *)calloc(n, sizeof(size_t));
    cd->pred_off = (size_t *)calloc(n + 1u, sizeof(size_t));
    for (size_t i = 0; i < cd->rpo_count; i++) {
        OcBlockId b = cd->rpo_order[i];
        const OcIrBlock *blk = &fn->blocks[b];
        if (blk->inst_count == 0) continue;
        const OcIrInst *t = &blk->insts[blk->inst_count - 1u];
        if (t->op == OC_IR_BR && cd->reachable[t->br_true.target]) {
            pcount[t->br_true.target]++;
        } else if (t->op == OC_IR_BR_COND) {
            if (cd->reachable[t->br_true.target]) pcount[t->br_true.target]++;
            if (cd->reachable[t->br_false.target]) pcount[t->br_false.target]++;
        }
    }
    size_t total_p = 0;
    for (size_t i = 0; i < n; i++) {
        cd->pred_off[i] = total_p;
        total_p += pcount[i];
    }
    cd->pred_off[n] = total_p;
    cd->preds = (OcBlockId *)malloc((total_p > 0 ? total_p : 1u) * sizeof(OcBlockId));
    size_t *cur = (size_t *)malloc(n * sizeof(size_t));
    memcpy(cur, cd->pred_off, n * sizeof(size_t));

    for (size_t i = 0; i < cd->rpo_count; i++) {
        OcBlockId b = cd->rpo_order[i];
        const OcIrBlock *blk = &fn->blocks[b];
        if (blk->inst_count == 0) continue;
        const OcIrInst *t = &blk->insts[blk->inst_count - 1u];
        if (t->op == OC_IR_BR && cd->reachable[t->br_true.target]) {
            cd->preds[cur[t->br_true.target]++] = b;
        } else if (t->op == OC_IR_BR_COND) {
            if (cd->reachable[t->br_true.target]) cd->preds[cur[t->br_true.target]++] = b;
            if (cd->reachable[t->br_false.target]) cd->preds[cur[t->br_false.target]++] = b;
        }
    }
    free(pcount);

    /* Cooper-Harvey-Kennedy dominators */
    if (cd->rpo_count > 0) {
        cd->idom[0] = 0;
        bool changed = true;
        while (changed) {
            changed = false;
            for (size_t i = 1u; i < cd->rpo_count; i++) {
                OcBlockId b = cd->rpo_order[i];
                OcBlockId new_idom = OC_BLOCK_INVALID;
                for (size_t e = cd->pred_off[b]; e < cd->pred_off[b + 1u]; e++) {
                    OcBlockId p = cd->preds[e];
                    if (cd->idom[p] == OC_BLOCK_INVALID) continue;
                    new_idom = (new_idom == OC_BLOCK_INVALID) ? p : cfg_intersect(cd, p, new_idom);
                }
                if (new_idom != OC_BLOCK_INVALID && cd->idom[b] != new_idom) {
                    cd->idom[b] = new_idom;
                    changed = true;
                }
            }
        }
    }

    /* Build dominator-tree children CSR */
    size_t *ccount = (size_t *)calloc(n, sizeof(size_t));
    cd->dom_child_off = (size_t *)calloc(n + 1u, sizeof(size_t));
    for (size_t i = 1u; i < cd->rpo_count; i++) {
        OcBlockId b = cd->rpo_order[i];
        if (cd->idom[b] != OC_BLOCK_INVALID && cd->idom[b] != b) {
            ccount[cd->idom[b]]++;
        }
    }
    size_t total_c = 0;
    for (size_t i = 0; i < n; i++) {
        cd->dom_child_off[i] = total_c;
        total_c += ccount[i];
    }
    cd->dom_child_off[n] = total_c;
    cd->dom_children = (OcBlockId *)malloc((total_c > 0 ? total_c : 1u) * sizeof(OcBlockId));
    memcpy(cur, cd->dom_child_off, n * sizeof(size_t));
    for (size_t i = 1u; i < cd->rpo_count; i++) {
        OcBlockId b = cd->rpo_order[i];
        if (cd->idom[b] != OC_BLOCK_INVALID && cd->idom[b] != b) {
            cd->dom_children[cur[cd->idom[b]]++] = b;
        }
    }
    free(ccount);
    free(cur);
}

static void cfg_dom_free(OcCfgDom *cd) {
    free(cd->reachable);
    free(cd->rpo_num);
    free(cd->rpo_order);
    free(cd->idom);
    free(cd->preds);
    free(cd->pred_off);
    free(cd->dom_children);
    free(cd->dom_child_off);
    memset(cd, 0, sizeof(*cd));
}

/* =========================================================================
 * Pass 1: mem2reg (SSA Promotion using Iterated Dominance Frontiers)
 * ========================================================================= */

typedef struct {
    OcValId *items;
    size_t count;
    size_t cap;
} OcValStack;

static void vstack_push(OcValStack *s, OcValId v) {
    if (s->count >= s->cap) {
        size_t nc = s->cap == 0 ? 8u : s->cap * 2u;
        OcValId *next = (OcValId *)realloc(s->items, nc * sizeof(OcValId));
        OC_ASSERT(next != NULL);
        s->items = next;
        s->cap = nc;
    }
    s->items[s->count++] = v;
}

typedef struct {
    OcSlotId slot;
    OcValId param_val;
} OcBlockSlotParam;

typedef struct {
    OcBlockSlotParam *items;
    size_t count;
    size_t cap;
} OcBlockSlotParamList;

static void bsp_push(OcBlockSlotParamList *l, OcSlotId s, OcValId v) {
    if (l->count >= l->cap) {
        size_t nc = l->cap == 0 ? 4u : l->cap * 2u;
        OcBlockSlotParam *next = (OcBlockSlotParam *)realloc(l->items, nc * sizeof(OcBlockSlotParam));
        OC_ASSERT(next != NULL);
        l->items = next;
        l->cap = nc;
    }
    l->items[l->count++] = (OcBlockSlotParam){ .slot = s, .param_val = v };
}

static bool slot_is_promotable(const OcIrSlot *s) {
    if (s->promoted || s->addr_taken || s->type == NULL) return false;
    switch (s->type->kind) {
        case OC_TY_STRUCT:
        case OC_TY_ARRAY:
        case OC_TY_VOID:
        case OC_TY_NORETURN:
            return false;
        default:
            return true;
    }
}

typedef struct {
    OcIrFn *fn;
    const OcCfgDom *cd;
    const bool *promotable;
    OcBlockSlotParamList *block_params;
    OcValStack *stacks;
    OcValId *repl;
    size_t repl_cap;
    OcValId *defaults;
} OcMem2RegCtx;

static OcValId m2r_current_val(OcMem2RegCtx *m, OcSlotId s) {
    if (m->stacks[s].count > 0) {
        return m->stacks[s].items[m->stacks[s].count - 1u];
    }
    if (m->defaults[s] == OC_VAL_INVALID) {
        m->defaults[s] = insert_entry_default_val(m->fn, m->fn->slots[s].type);
    }
    return m->defaults[s];
}

static void m2r_set_repl(OcMem2RegCtx *m, OcValId old_v, OcValId new_v) {
    if (old_v >= m->repl_cap) {
        size_t nc = m->repl_cap == 0 ? 64u : m->repl_cap;
        while (nc <= old_v) nc *= 2u;
        OcValId *next = (OcValId *)realloc(m->repl, nc * sizeof(OcValId));
        OC_ASSERT(next != NULL);
        for (size_t i = m->repl_cap; i < nc; i++) next[i] = (OcValId)i;
        m->repl = next;
        m->repl_cap = nc;
    }
    m->repl[old_v] = new_v;
}

static void m2r_append_succ_args(OcMem2RegCtx *m, OcBlockId src_bb, bool is_false_edge) {
    OcIrBlock *sblk = &m->fn->blocks[src_bb];
    if (sblk->inst_count == 0) return;
    OcIrInst *term = &sblk->insts[sblk->inst_count - 1u];
    OcBlockId target = is_false_edge ? term->br_false.target : term->br_true.target;
    if (target >= m->fn->block_count || m->fn->blocks[target].removed) return;

    OcBlockSlotParamList *list = &m->block_params[target];
    for (size_t i = 0; i < list->count; i++) {
        /* Compute value BEFORE indexing into blocks[src_bb].insts, as entry const insertion may realloc! */
        OcValId v = m2r_current_val(m, list->items[i].slot);
        OcIrBlock *cur_sblk = &m->fn->blocks[src_bb];
        OcIrInst *cur_term = &cur_sblk->insts[cur_sblk->inst_count - 1u];
        OcIrBranch *br = is_false_edge ? &cur_term->br_false : &cur_term->br_true;
        oc_ir_branch_push_arg(br, v);
    }
}

static void m2r_rename(OcMem2RegCtx *m, OcBlockId b) {
    size_t sc = m->fn->slot_count;
    size_t *saved_depths = (size_t *)malloc(sc * sizeof(size_t));
    OC_ASSERT(saved_depths != NULL);
    for (size_t s = 0; s < sc; s++) {
        saved_depths[s] = m->stacks[s].count;
    }

    /* Push newly added block parameters for this block */
    OcBlockSlotParamList *bpl = &m->block_params[b];
    for (size_t i = 0; i < bpl->count; i++) {
        vstack_push(&m->stacks[bpl->items[i].slot], bpl->items[i].param_val);
    }

    OcIrBlock *blk = &m->fn->blocks[b];
    for (size_t i = 0; i < blk->inst_count; i++) {
        OcIrInst *inst = &blk->insts[i];
        if (inst->is_dead) continue;
        if (inst->op == OC_IR_SLOT_LOAD && m->promotable[inst->slot]) {
            OcValId res_v = inst->result;
            OcSlotId slot_v = inst->slot;
            size_t before = blk->inst_count;
            OcValId cur = m2r_current_val(m, slot_v);
            blk = &m->fn->blocks[b];
            if (b == 0u && blk->inst_count > before) {
                i += (blk->inst_count - before);
            }
            m2r_set_repl(m, res_v, cur);
            blk->insts[i].is_dead = true;
        } else if (inst->op == OC_IR_SLOT_STORE && m->promotable[inst->slot]) {
            OcValId val = resolve_repl(m->repl, m->repl_cap, inst->op0);
            vstack_push(&m->stacks[inst->slot], val);
            inst->is_dead = true;
        }
    }

    /* Populate outgoing branch arguments for successor slot block parameters */
    blk = &m->fn->blocks[b];
    if (blk->inst_count > 0) {
        OcIrOp term_op = blk->insts[blk->inst_count - 1u].op;
        if (term_op == OC_IR_BR) {
            m2r_append_succ_args(m, b, false);
        } else if (term_op == OC_IR_BR_COND) {
            m2r_append_succ_args(m, b, false);
            m2r_append_succ_args(m, b, true);
        }
    }

    /* Recurse on dominator-tree children */
    for (size_t c = m->cd->dom_child_off[b]; c < m->cd->dom_child_off[b + 1u]; c++) {
        m2r_rename(m, m->cd->dom_children[c]);
    }

    /* Restore value stacks */
    for (size_t s = 0; s < sc; s++) {
        m->stacks[s].count = saved_depths[s];
    }
    free(saved_depths);
}

bool oc_ir_pass_mem2reg(OcIrFn *fn, OcIrOptStats *stats) {
    if (fn == NULL || fn->is_extern || fn->block_count == 0 || fn->slot_count == 0) {
        return false;
    }

    /* First remove unreachable blocks so dominance frontiers are exact */
    OcCfgDom cd;
    cfg_dom_build(fn, &cd);
    for (size_t b = 0; b < fn->block_count; b++) {
        if (!fn->blocks[b].removed && !cd.reachable[b]) {
            fn->blocks[b].removed = true;
            if (stats != NULL) stats->blocks_removed++;
        }
    }

    size_t sc = fn->slot_count;
    bool *promotable = (bool *)calloc(sc, sizeof(bool));
    size_t promo_count = 0;
    for (size_t s = 0; s < sc; s++) {
        if (slot_is_promotable(&fn->slots[s])) {
            promotable[s] = true;
            promo_count++;
        }
    }
    if (promo_count == 0) {
        free(promotable);
        cfg_dom_free(&cd);
        return false;
    }

    /* Compute dominance frontiers DF[b] for all reachable blocks */
    size_t nb = fn->block_count;
    bool *df_matrix = (bool *)calloc(nb * nb, sizeof(bool));
    OC_ASSERT(df_matrix != NULL);

    for (size_t i = 0; i < cd.rpo_count; i++) {
        OcBlockId b = cd.rpo_order[i];
        size_t p_begin = cd.pred_off[b];
        size_t p_end = cd.pred_off[b + 1u];
        if (p_end - p_begin < 2u) continue;
        for (size_t e = p_begin; e < p_end; e++) {
            OcBlockId runner = cd.preds[e];
            while (runner != OC_BLOCK_INVALID && runner != cd.idom[b]) {
                df_matrix[(size_t)runner * nb + (size_t)b] = true;
                if (runner == cd.idom[runner]) break;
                runner = cd.idom[runner];
            }
        }
    }

    OcBlockSlotParamList *block_params = (OcBlockSlotParamList *)calloc(nb, sizeof(OcBlockSlotParamList));
    bool *has_param = (bool *)calloc(nb, sizeof(bool));
    bool *in_work = (bool *)calloc(nb, sizeof(bool));
    OcBlockId *worklist = (OcBlockId *)malloc(nb * sizeof(OcBlockId));
    OC_ASSERT(block_params && has_param && in_work && worklist);

    /* Place block parameters at iterated dominance frontiers per promotable slot */
    for (size_t s = 0; s < sc; s++) {
        if (!promotable[s]) continue;
        memset(has_param, 0, nb * sizeof(bool));
        memset(in_work, 0, nb * sizeof(bool));
        size_t wl_count = 0;

        for (size_t i = 0; i < cd.rpo_count; i++) {
            OcBlockId b = cd.rpo_order[i];
            const OcIrBlock *blk = &fn->blocks[b];
            for (size_t k = 0; k < blk->inst_count; k++) {
                if (!blk->insts[k].is_dead &&
                    blk->insts[k].op == OC_IR_SLOT_STORE &&
                    blk->insts[k].slot == (OcSlotId)s) {
                    if (!in_work[b]) {
                        in_work[b] = true;
                        worklist[wl_count++] = b;
                    }
                    break;
                }
            }
        }

        size_t head = 0;
        while (head < wl_count) {
            OcBlockId x = worklist[head++];
            for (size_t y = 0; y < nb; y++) {
                if (!df_matrix[(size_t)x * nb + y]) continue;
                if (has_param[y]) continue;
                has_param[y] = true;
                OcValId pval = oc_ir_block_add_param(fn, (OcBlockId)y, fn->slots[s].type);
                bsp_push(&block_params[y], (OcSlotId)s, pval);
                if (!in_work[y]) {
                    in_work[y] = true;
                    worklist[wl_count++] = (OcBlockId)y;
                }
            }
        }
    }

    free(df_matrix);
    free(has_param);
    free(in_work);
    free(worklist);

    /* Rename pass along dominator tree */
    OcMem2RegCtx m;
    memset(&m, 0, sizeof(m));
    m.fn = fn;
    m.cd = &cd;
    m.promotable = promotable;
    m.block_params = block_params;
    m.stacks = (OcValStack *)calloc(sc, sizeof(OcValStack));
    m.defaults = (OcValId *)malloc(sc * sizeof(OcValId));
    m.repl_cap = fn->val_count + 16u;
    m.repl = (OcValId *)malloc(m.repl_cap * sizeof(OcValId));
    OC_ASSERT(m.stacks && m.defaults && m.repl);

    for (size_t s = 0; s < sc; s++) m.defaults[s] = OC_VAL_INVALID;
    for (size_t v = 0; v < m.repl_cap; v++) m.repl[v] = (OcValId)v;

    m2r_rename(&m, 0u);

    /* Ensure repl covers any newly created entry default values */
    if (fn->val_count > m.repl_cap) {
        size_t old_cap = m.repl_cap;
        m.repl_cap = fn->val_count;
        m.repl = (OcValId *)realloc(m.repl, m.repl_cap * sizeof(OcValId));
        for (size_t v = old_cap; v < m.repl_cap; v++) m.repl[v] = (OcValId)v;
    }

    oc_ir_opt_rewrite_uses(fn, m.repl);
    oc_ir_opt_compact_dead(fn);

    for (size_t s = 0; s < sc; s++) {
        if (promotable[s]) {
            fn->slots[s].promoted = true;
            if (stats != NULL) stats->slots_promoted++;
        }
        free(m.stacks[s].items);
    }
    for (size_t b = 0; b < nb; b++) {
        free(block_params[b].items);
    }

    free(block_params);
    free(m.stacks);
    free(m.defaults);
    free(m.repl);
    free(promotable);
    cfg_dom_free(&cd);
    return true;
}

/* =========================================================================
 * Pass 2: Constant Folding & Algebraic Simplification
 * ========================================================================= */

static const OcIrInst *get_def_inst(const OcIrFn *fn, OcValId v) {
    if (v == OC_VAL_INVALID || v >= fn->val_count) return NULL;
    const OcIrValue *val = &fn->values[v];
    if (val->is_dead || val->def_kind != OC_VAL_INST) return NULL;
    if (val->def_block >= fn->block_count || fn->blocks[val->def_block].removed) return NULL;
    const OcIrBlock *blk = &fn->blocks[val->def_block];
    if (val->def_index >= blk->inst_count) return NULL;
    const OcIrInst *inst = &blk->insts[val->def_index];
    if (inst->is_dead) return NULL;
    return inst;
}

static bool is_const_int(const OcIrFn *fn, OcValId v, uint64_t *out_u) {
    const OcIrInst *d = get_def_inst(fn, v);
    if (d != NULL && d->op == OC_IR_CONST_INT) {
        if (out_u != NULL) *out_u = d->imm_u64;
        return true;
    }
    return false;
}

static bool is_const_bool(const OcIrFn *fn, OcValId v, bool *out_b) {
    const OcIrInst *d = get_def_inst(fn, v);
    if (d != NULL && d->op == OC_IR_CONST_BOOL) {
        if (out_b != NULL) *out_b = d->imm_bool;
        return true;
    }
    return false;
}

static bool is_pow2_u64(uint64_t x, uint64_t *out_shift) {
    if (x == 0 || (x & (x - 1u)) != 0) return false;
    uint64_t s = 0;
    while ((x >> s) > 1u) s++;
    *out_shift = s;
    return true;
}

static void make_const_int_inplace(OcIrInst *inst, uint64_t val) {
    inst->op = OC_IR_CONST_INT;
    inst->op0 = OC_VAL_INVALID;
    inst->op1 = OC_VAL_INVALID;
    inst->imm_u64 = oc_ir_opt_mask_int(inst->type, val);
}

static void make_const_bool_inplace(OcIrInst *inst, const OcType *bool_ty, bool val) {
    inst->op = OC_IR_CONST_BOOL;
    inst->type = bool_ty;
    inst->op0 = OC_VAL_INVALID;
    inst->op1 = OC_VAL_INVALID;
    inst->imm_bool = val;
}

bool oc_ir_pass_const_fold_and_simplify(OcIrFn *fn, const OcTypeTable *types, OcIrOptStats *stats) {
    if (fn == NULL || fn->is_extern || fn->block_count == 0) return false;

    bool any_changed = false;
    OcCfgDom cd;
    cfg_dom_build(fn, &cd);

    size_t repl_cap = fn->val_count + 32u;
    OcValId *repl = (OcValId *)malloc(repl_cap * sizeof(OcValId));
    OC_ASSERT(repl != NULL);
    for (size_t i = 0; i < repl_cap; i++) repl[i] = (OcValId)i;

    for (size_t r = 0; r < cd.rpo_count; r++) {
        OcBlockId b = cd.rpo_order[r];
        OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed) continue;

        for (size_t i = 0; i < blk->inst_count; i++) {
            OcIrInst *inst = &blk->insts[i];
            if (inst->is_dead) continue;

            if (inst->op0 != OC_VAL_INVALID) inst->op0 = resolve_repl(repl, repl_cap, inst->op0);
            if (inst->op1 != OC_VAL_INVALID) inst->op1 = resolve_repl(repl, repl_cap, inst->op1);
            for (size_t a = 0; a < inst->arg_count; a++) {
                inst->args[a] = resolve_repl(repl, repl_cap, inst->args[a]);
            }
            for (size_t a = 0; a < inst->br_true.arg_count; a++) {
                inst->br_true.args[a] = resolve_repl(repl, repl_cap, inst->br_true.args[a]);
            }
            for (size_t a = 0; a < inst->br_false.arg_count; a++) {
                inst->br_false.args[a] = resolve_repl(repl, repl_cap, inst->br_false.args[a]);
            }

            /* Fold COPY */
            if (inst->op == OC_IR_COPY) {
                repl[inst->result] = inst->op0;
                inst->is_dead = true;
                any_changed = true;
                continue;
            }

            /* Fold BR_COND on constant bool */
            if (inst->op == OC_IR_BR_COND) {
                bool cb = false;
                if (is_const_bool(fn, inst->op0, &cb)) {
                    inst->op = OC_IR_BR;
                    inst->op0 = OC_VAL_INVALID;
                    if (!cb) {
                        oc_ir_branch_free(&inst->br_true);
                        inst->br_true = inst->br_false;
                        oc_ir_branch_init(&inst->br_false, OC_BLOCK_INVALID);
                    } else {
                        oc_ir_branch_free(&inst->br_false);
                    }
                    any_changed = true;
                    if (stats != NULL) stats->constants_folded++;
                }
                continue;
            }

            /* Unary folding */
            if (inst->op == OC_IR_LOG_NOT) {
                bool b0 = false;
                if (is_const_bool(fn, inst->op0, &b0)) {
                    make_const_bool_inplace(inst, types->ty_bool, !b0);
                    any_changed = true;
                    if (stats != NULL) stats->constants_folded++;
                    continue;
                }
                const OcIrInst *d0 = get_def_inst(fn, inst->op0);
                if (d0 != NULL && d0->op == OC_IR_LOG_NOT) {
                    repl[inst->result] = d0->op0;
                    inst->is_dead = true;
                    any_changed = true;
                    if (stats != NULL) stats->algebraic_simplified++;
                    continue;
                }
            }

            if (inst->op == OC_IR_NEG && oc_type_is_int(inst->type)) {
                uint64_t c0 = 0;
                if (is_const_int(fn, inst->op0, &c0)) {
                    make_const_int_inplace(inst, (uint64_t)(0u - c0));
                    any_changed = true;
                    if (stats != NULL) stats->constants_folded++;
                    continue;
                }
            }

            if (inst->op == OC_IR_BIT_NOT && oc_type_is_int(inst->type)) {
                uint64_t c0 = 0;
                if (is_const_int(fn, inst->op0, &c0)) {
                    make_const_int_inplace(inst, ~c0);
                    any_changed = true;
                    if (stats != NULL) stats->constants_folded++;
                    continue;
                }
            }

            if (inst->op == OC_IR_CAST) {
                if (inst->op0 < fn->val_count && oc_type_eq(fn->values[inst->op0].type, inst->type)) {
                    repl[inst->result] = inst->op0;
                    inst->is_dead = true;
                    any_changed = true;
                    if (stats != NULL) stats->algebraic_simplified++;
                    continue;
                }
                uint64_t c0 = 0;
                if (oc_type_is_int(inst->type) && is_const_int(fn, inst->op0, &c0)) {
                    const OcType *src_ty = fn->values[inst->op0].type;
                    uint64_t v = oc_type_is_signed_int(src_ty)
                        ? (uint64_t)oc_ir_opt_sext_int(src_ty, c0)
                        : oc_ir_opt_mask_int(src_ty, c0);
                    make_const_int_inplace(inst, v);
                    any_changed = true;
                    if (stats != NULL) stats->constants_folded++;
                    continue;
                }
            }

            /* Optional & slice structural simplifications */
            if (inst->op == OC_IR_OPT_IS_SOME) {
                const OcIrInst *d0 = get_def_inst(fn, inst->op0);
                if (d0 != NULL && d0->op == OC_IR_OPT_SOME) {
                    make_const_bool_inplace(inst, types->ty_bool, true);
                    any_changed = true;
                    if (stats != NULL) stats->constants_folded++;
                    continue;
                }
                if (d0 != NULL && d0->op == OC_IR_CONST_NULL) {
                    make_const_bool_inplace(inst, types->ty_bool, false);
                    any_changed = true;
                    if (stats != NULL) stats->constants_folded++;
                    continue;
                }
            }
            if (inst->op == OC_IR_OPT_UNWRAP) {
                const OcIrInst *d0 = get_def_inst(fn, inst->op0);
                if (d0 != NULL && d0->op == OC_IR_OPT_SOME) {
                    repl[inst->result] = d0->op0;
                    inst->is_dead = true;
                    any_changed = true;
                    if (stats != NULL) stats->algebraic_simplified++;
                    continue;
                }
            }
            if (inst->op == OC_IR_SLICE_LEN) {
                const OcIrInst *d0 = get_def_inst(fn, inst->op0);
                if (d0 != NULL && d0->op == OC_IR_SLICE_MAKE) {
                    repl[inst->result] = d0->op1;
                    inst->is_dead = true;
                    any_changed = true;
                    if (stats != NULL) stats->algebraic_simplified++;
                    continue;
                }
            }
            if (inst->op == OC_IR_SLICE_PTR) {
                const OcIrInst *d0 = get_def_inst(fn, inst->op0);
                if (d0 != NULL && d0->op == OC_IR_SLICE_MAKE) {
                    repl[inst->result] = d0->op0;
                    inst->is_dead = true;
                    any_changed = true;
                    if (stats != NULL) stats->algebraic_simplified++;
                    continue;
                }
            }

            /* Binary integer constant folding & algebraic simplification */
            uint64_t c0 = 0, c1 = 0;
            bool k0 = is_const_int(fn, inst->op0, &c0);
            bool k1 = is_const_int(fn, inst->op1, &c1);

            if (inst->op >= OC_IR_CMP_EQ && inst->op <= OC_IR_CMP_GE) {
                const OcType *op_ty = inst->op0 < fn->val_count ? fn->values[inst->op0].type : NULL;
                if (k0 && k1 && op_ty != NULL) {
                    bool res = false;
                    if (oc_type_is_signed_int(op_ty)) {
                        int64_t a = oc_ir_opt_sext_int(op_ty, c0);
                        int64_t bv = oc_ir_opt_sext_int(op_ty, c1);
                        switch (inst->op) {
                            case OC_IR_CMP_EQ: res = (a == bv); break;
                            case OC_IR_CMP_NE: res = (a != bv); break;
                            case OC_IR_CMP_LT: res = (a < bv); break;
                            case OC_IR_CMP_LE: res = (a <= bv); break;
                            case OC_IR_CMP_GT: res = (a > bv); break;
                            case OC_IR_CMP_GE: res = (a >= bv); break;
                            default: break;
                        }
                    } else {
                        uint64_t a = oc_ir_opt_mask_int(op_ty, c0);
                        uint64_t bv = oc_ir_opt_mask_int(op_ty, c1);
                        switch (inst->op) {
                            case OC_IR_CMP_EQ: res = (a == bv); break;
                            case OC_IR_CMP_NE: res = (a != bv); break;
                            case OC_IR_CMP_LT: res = (a < bv); break;
                            case OC_IR_CMP_LE: res = (a <= bv); break;
                            case OC_IR_CMP_GT: res = (a > bv); break;
                            case OC_IR_CMP_GE: res = (a >= bv); break;
                            default: break;
                        }
                    }
                    make_const_bool_inplace(inst, types->ty_bool, res);
                    any_changed = true;
                    if (stats != NULL) stats->constants_folded++;
                    continue;
                }
                /* Reflexive comparisons: x == x, x != x, x < x, x <= x, ... (integers/bools) */
                if (inst->op0 == inst->op1 && op_ty != NULL &&
                    (oc_type_is_int(op_ty) || op_ty->kind == OC_TY_BOOL)) {
                    bool res = (inst->op == OC_IR_CMP_EQ || inst->op == OC_IR_CMP_LE || inst->op == OC_IR_CMP_GE);
                    make_const_bool_inplace(inst, types->ty_bool, res);
                    any_changed = true;
                    if (stats != NULL) stats->algebraic_simplified++;
                    continue;
                }
                continue;
            }

            if (!oc_type_is_int(inst->type)) continue;

            /* Both operands constant integers */
            if (k0 && k1) {
                bool is_signed = oc_type_is_signed_int(inst->type);
                int64_t sa = oc_ir_opt_sext_int(inst->type, c0);
                int64_t sb = oc_ir_opt_sext_int(inst->type, c1);
                uint64_t ua = oc_ir_opt_mask_int(inst->type, c0);
                uint64_t ub = oc_ir_opt_mask_int(inst->type, c1);
                bool folded = true;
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
                            folded = false;
                        } else {
                            out = is_signed ? (uint64_t)(sa / sb) : (ua / ub);
                        }
                        break;
                    case OC_IR_MOD:
                        if (ub == 0 || (is_signed && sa == INT64_MIN && sb == -1)) {
                            folded = false;
                        } else {
                            out = is_signed ? (uint64_t)(sa % sb) : (ua % ub);
                        }
                        break;
                    case OC_IR_BIT_AND: out = ua & ub; break;
                    case OC_IR_BIT_OR:  out = ua | ub; break;
                    case OC_IR_BIT_XOR: out = ua ^ ub; break;
                    case OC_IR_SHL:
                        if (ub < 64u) out = ua << ub;
                        else folded = false;
                        break;
                    case OC_IR_SHR:
                        if (ub < 64u) out = is_signed ? (uint64_t)(sa >> ub) : (ua >> ub);
                        else folded = false;
                        break;
                    default:
                        folded = false;
                        break;
                }
                if (folded) {
                    make_const_int_inplace(inst, out);
                    any_changed = true;
                    if (stats != NULL) stats->constants_folded++;
                    continue;
                }
            }

            /* Algebraic identities & strength reduction */
            switch (inst->op) {
                case OC_IR_ADD:
                case OC_IR_WRAP_ADD:
                    if (k1 && c1 == 0u) {
                        repl[inst->result] = inst->op0;
                        inst->is_dead = true;
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    } else if (k0 && c0 == 0u) {
                        repl[inst->result] = inst->op1;
                        inst->is_dead = true;
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    }
                    break;

                case OC_IR_SUB:
                case OC_IR_WRAP_SUB:
                    if (k1 && c1 == 0u) {
                        repl[inst->result] = inst->op0;
                        inst->is_dead = true;
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    } else if (inst->op0 == inst->op1) {
                        make_const_int_inplace(inst, 0u);
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    }
                    break;

                case OC_IR_MUL:
                case OC_IR_WRAP_MUL:
                    if ((k1 && c1 == 0u) || (k0 && c0 == 0u)) {
                        make_const_int_inplace(inst, 0u);
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    } else if (k1 && c1 == 1u) {
                        repl[inst->result] = inst->op0;
                        inst->is_dead = true;
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    } else if (k0 && c0 == 1u) {
                        repl[inst->result] = inst->op1;
                        inst->is_dead = true;
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    } else if (k1 || k0) {
                        uint64_t factor = k1 ? c1 : c0;
                        OcValId other = k1 ? inst->op0 : inst->op1;
                        uint64_t shift = 0;
                        if (factor > 1u && is_pow2_u64(factor, &shift) && shift < 63u) {
                            const OcType *ity = inst->type;
                            size_t before = blk->inst_count;
                            OcValId sh_val = oc_ir_opt_insert_entry_const_int(fn, ity, shift);
                            blk = &fn->blocks[b];
                            if (b == 0u && blk->inst_count > before) i += (blk->inst_count - before);
                            inst = &blk->insts[i];
                            inst->op = OC_IR_SHL;
                            inst->op0 = other;
                            inst->op1 = sh_val;
                            any_changed = true;
                            if (stats != NULL) stats->algebraic_simplified++;
                        }
                    }
                    break;

                case OC_IR_DIV:
                    if (k1 && c1 == 1u) {
                        repl[inst->result] = inst->op0;
                        inst->is_dead = true;
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    } else if (k1 && oc_type_is_unsigned_int(inst->type)) {
                        uint64_t shift = 0;
                        if (c1 > 1u && is_pow2_u64(c1, &shift) && shift < 64u) {
                            const OcType *ity = inst->type;
                            size_t before = blk->inst_count;
                            OcValId sh_val = oc_ir_opt_insert_entry_const_int(fn, ity, shift);
                            blk = &fn->blocks[b];
                            if (b == 0u && blk->inst_count > before) i += (blk->inst_count - before);
                            inst = &blk->insts[i];
                            inst->op = OC_IR_SHR;
                            inst->op1 = sh_val;
                            any_changed = true;
                            if (stats != NULL) stats->algebraic_simplified++;
                        }
                    }
                    break;

                case OC_IR_MOD:
                    if (k1 && c1 == 1u) {
                        make_const_int_inplace(inst, 0u);
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    } else if (k1 && oc_type_is_unsigned_int(inst->type)) {
                        uint64_t shift = 0;
                        if (c1 > 1u && is_pow2_u64(c1, &shift)) {
                            const OcType *ity = inst->type;
                            size_t before = blk->inst_count;
                            OcValId mask_val = oc_ir_opt_insert_entry_const_int(fn, ity, c1 - 1u);
                            blk = &fn->blocks[b];
                            if (b == 0u && blk->inst_count > before) i += (blk->inst_count - before);
                            inst = &blk->insts[i];
                            inst->op = OC_IR_BIT_AND;
                            inst->op1 = mask_val;
                            any_changed = true;
                            if (stats != NULL) stats->algebraic_simplified++;
                        }
                    }
                    break;

                case OC_IR_BIT_AND:
                    if ((k1 && c1 == 0u) || (k0 && c0 == 0u)) {
                        make_const_int_inplace(inst, 0u);
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    } else if (inst->op0 == inst->op1) {
                        repl[inst->result] = inst->op0;
                        inst->is_dead = true;
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    }
                    break;

                case OC_IR_BIT_OR:
                    if (k1 && c1 == 0u) {
                        repl[inst->result] = inst->op0;
                        inst->is_dead = true;
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    } else if (k0 && c0 == 0u) {
                        repl[inst->result] = inst->op1;
                        inst->is_dead = true;
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    } else if (inst->op0 == inst->op1) {
                        repl[inst->result] = inst->op0;
                        inst->is_dead = true;
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    }
                    break;

                case OC_IR_BIT_XOR:
                    if (k1 && c1 == 0u) {
                        repl[inst->result] = inst->op0;
                        inst->is_dead = true;
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    } else if (k0 && c0 == 0u) {
                        repl[inst->result] = inst->op1;
                        inst->is_dead = true;
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    } else if (inst->op0 == inst->op1) {
                        make_const_int_inplace(inst, 0u);
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    }
                    break;

                case OC_IR_SHL:
                case OC_IR_SHR:
                    if (k1 && c1 == 0u) {
                        repl[inst->result] = inst->op0;
                        inst->is_dead = true;
                        any_changed = true;
                        if (stats != NULL) stats->algebraic_simplified++;
                    }
                    break;

                default:
                    break;
            }
        }
    }

    if (any_changed) {
        if (fn->val_count > repl_cap) {
            size_t old_cap = repl_cap;
            repl_cap = fn->val_count;
            repl = (OcValId *)realloc(repl, repl_cap * sizeof(OcValId));
            for (size_t i = old_cap; i < repl_cap; i++) repl[i] = (OcValId)i;
        }
        oc_ir_opt_rewrite_uses(fn, repl);
        oc_ir_opt_compact_dead(fn);
    }

    free(repl);
    cfg_dom_free(&cd);
    return any_changed;
}

/* =========================================================================
 * Pass 3: Dead Code Elimination (DCE + Unused Block Parameter Removal)
 * ========================================================================= */

static void count_uses(const OcIrFn *fn, uint32_t *uses) {
    memset(uses, 0, fn->val_count * sizeof(uint32_t));
    for (size_t b = 0; b < fn->block_count; b++) {
        const OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed) continue;
        for (size_t i = 0; i < blk->inst_count; i++) {
            const OcIrInst *inst = &blk->insts[i];
            if (inst->is_dead) continue;
            if (inst->op0 != OC_VAL_INVALID && inst->op0 < fn->val_count) uses[inst->op0]++;
            if (inst->op1 != OC_VAL_INVALID && inst->op1 < fn->val_count) uses[inst->op1]++;
            for (size_t a = 0; a < inst->arg_count; a++) {
                if (inst->args[a] < fn->val_count) uses[inst->args[a]]++;
            }
            for (size_t a = 0; a < inst->br_true.arg_count; a++) {
                if (inst->br_true.args[a] < fn->val_count) uses[inst->br_true.args[a]]++;
            }
            for (size_t a = 0; a < inst->br_false.arg_count; a++) {
                if (inst->br_false.args[a] < fn->val_count) uses[inst->br_false.args[a]]++;
            }
        }
    }
}

static void strip_branch_arg_at(OcIrBranch *br, size_t idx) {
    if (idx >= br->arg_count) return;
    for (size_t i = idx; i + 1u < br->arg_count; i++) {
        br->args[i] = br->args[i + 1u];
    }
    br->arg_count--;
}

bool oc_ir_pass_dce(OcIrFn *fn, OcIrOptStats *stats) {
    if (fn == NULL || fn->is_extern || fn->block_count == 0 || fn->val_count == 0) {
        return false;
    }

    uint32_t *uses = (uint32_t *)malloc(fn->val_count * sizeof(uint32_t));
    OC_ASSERT(uses != NULL);

    bool any_changed = false;
    bool changed = true;
    while (changed) {
        changed = false;
        count_uses(fn, uses);

        /* 1. Remove pure dead instructions */
        for (size_t b = 0; b < fn->block_count; b++) {
            OcIrBlock *blk = &fn->blocks[b];
            if (blk->removed) continue;
            for (size_t i = 0; i < blk->inst_count; i++) {
                OcIrInst *inst = &blk->insts[i];
                if (inst->is_dead || oc_ir_op_has_side_effects(inst->op)) continue;
                if (inst->result != OC_VAL_INVALID && uses[inst->result] == 0u) {
                    inst->is_dead = true;
                    changed = true;
                    any_changed = true;
                    if (stats != NULL) stats->dead_insts_removed++;
                }
            }
        }

        /* 2. Remove unused block parameters on non-entry blocks (ignoring self-loop cycles only if 0 uses) */
        for (size_t b = 1u; b < fn->block_count; b++) {
            OcIrBlock *blk = &fn->blocks[b];
            if (blk->removed || blk->param_count == 0) continue;

            for (size_t p = blk->param_count; p > 0; p--) {
                size_t pidx = p - 1u;
                OcValId pval = blk->params[pidx];
                if (uses[pval] > 0u) continue;

                /* Remove param from block and matching arg from every incoming branch */
                for (size_t k = pidx; k + 1u < blk->param_count; k++) {
                    blk->params[k] = blk->params[k + 1u];
                }
                blk->param_count--;

                for (size_t pb = 0; pb < fn->block_count; pb++) {
                    OcIrBlock *pblk = &fn->blocks[pb];
                    if (pblk->removed || pblk->inst_count == 0) continue;
                    OcIrInst *term = &pblk->insts[pblk->inst_count - 1u];
                    if (term->op == OC_IR_BR && term->br_true.target == (OcBlockId)b) {
                        strip_branch_arg_at(&term->br_true, pidx);
                    } else if (term->op == OC_IR_BR_COND) {
                        if (term->br_true.target == (OcBlockId)b) {
                            strip_branch_arg_at(&term->br_true, pidx);
                        }
                        if (term->br_false.target == (OcBlockId)b) {
                            strip_branch_arg_at(&term->br_false, pidx);
                        }
                    }
                }

                changed = true;
                any_changed = true;
                if (stats != NULL) stats->dead_params_removed++;
            }
        }
    }

    if (any_changed) {
        oc_ir_opt_compact_dead(fn);
    }

    free(uses);
    return any_changed;
}

/* =========================================================================
 * Pass 4: CFG Simplification
 *   - Unreachable block removal
 *   - Identical branch target folding
 *   - Jump threading through trampoline blocks
 *   - Single-predecessor block merging
 * ========================================================================= */

static bool branches_equal(const OcIrBranch *a, const OcIrBranch *b) {
    if (a->target != b->target || a->arg_count != b->arg_count) return false;
    for (size_t i = 0; i < a->arg_count; i++) {
        if (a->args[i] != b->args[i]) return false;
    }
    return true;
}

static bool can_thread_trampoline(const OcIrFn *fn, OcBlockId b) {
    if (b == 0 || b >= fn->block_count) return false;
    const OcIrBlock *blk = &fn->blocks[b];
    if (blk->removed || blk->param_count > 0u || blk->inst_count != 1u) return false;
    const OcIrInst *term = &blk->insts[0];
    if (term->op != OC_IR_BR) return false;
    if (term->br_true.target == b) return false;

    /* Ensure every forwarded arg is defined in entry block `b0` (dominates all predecessors) */
    for (size_t i = 0; i < term->br_true.arg_count; i++) {
        OcValId v = term->br_true.args[i];
        if (v >= fn->val_count) return false;
        if (fn->values[v].def_block != 0u) {
            return false;
        }
    }
    return true;
}

static bool thread_branch_edge(const OcIrFn *fn, OcIrBranch *edge) {
    OcBlockId mid = edge->target;
    if (!can_thread_trampoline(fn, mid)) return false;

    const OcIrBlock *mid_blk = &fn->blocks[mid];
    const OcIrBranch *mid_br = &mid_blk->insts[0].br_true;

    OcValId *new_args = NULL;
    size_t new_argc = mid_br->arg_count;
    if (new_argc > 0) {
        new_args = (OcValId *)malloc(new_argc * sizeof(OcValId));
        OC_ASSERT(new_args != NULL);
        for (size_t i = 0; i < new_argc; i++) {
            OcValId v = mid_br->args[i];
            const OcIrValue *def = &fn->values[v];
            if (def->def_kind == OC_VAL_BLOCK_PARAM && def->def_block == mid) {
                new_args[i] = edge->args[def->def_index];
            } else {
                new_args[i] = v;
            }
        }
    }

    edge->target = mid_br->target;
    oc_ir_branch_set_args(edge, new_args, new_argc);
    free(new_args);
    return true;
}

bool oc_ir_pass_cfg_simplify(OcIrFn *fn, OcIrOptStats *stats) {
    if (fn == NULL || fn->is_extern || fn->block_count == 0) return false;

    bool any_changed = false;
    bool changed = true;

    while (changed) {
        changed = false;

        /* 1. Fold `br_cond c, B(args), B(args)` into `br B(args)` */
        for (size_t b = 0; b < fn->block_count; b++) {
            OcIrBlock *blk = &fn->blocks[b];
            if (blk->removed || blk->inst_count == 0) continue;
            OcIrInst *term = &blk->insts[blk->inst_count - 1u];
            if (term->op == OC_IR_BR_COND && branches_equal(&term->br_true, &term->br_false)) {
                term->op = OC_IR_BR;
                term->op0 = OC_VAL_INVALID;
                oc_ir_branch_free(&term->br_false);
                changed = true;
                any_changed = true;
            }
        }

        /* 2. Jump threading through empty trampoline blocks */
        for (size_t b = 0; b < fn->block_count; b++) {
            OcIrBlock *blk = &fn->blocks[b];
            if (blk->removed || blk->inst_count == 0) continue;
            OcIrInst *term = &blk->insts[blk->inst_count - 1u];
            if (term->op == OC_IR_BR) {
                if (thread_branch_edge(fn, &term->br_true)) {
                    changed = true;
                    any_changed = true;
                    if (stats != NULL) stats->jumps_threaded++;
                }
            } else if (term->op == OC_IR_BR_COND) {
                if (thread_branch_edge(fn, &term->br_true)) {
                    changed = true;
                    any_changed = true;
                    if (stats != NULL) stats->jumps_threaded++;
                }
                if (thread_branch_edge(fn, &term->br_false)) {
                    changed = true;
                    any_changed = true;
                    if (stats != NULL) stats->jumps_threaded++;
                }
            }
        }

        /* 3. Unreachable block removal */
        OcCfgDom cd;
        cfg_dom_build(fn, &cd);
        for (size_t b = 0; b < fn->block_count; b++) {
            if (!fn->blocks[b].removed && !cd.reachable[b]) {
                fn->blocks[b].removed = true;
                changed = true;
                any_changed = true;
                if (stats != NULL) stats->blocks_removed++;
            }
        }

        /* 4. Single-predecessor block merging: A -> br B(args) where pred_count(B) == 1 */
        for (size_t i = 0; i < cd.rpo_count; i++) {
            OcBlockId a = cd.rpo_order[i];
            OcIrBlock *blk_a = &fn->blocks[a];
            if (blk_a->removed || blk_a->inst_count == 0) continue;
            OcIrInst *term_a = &blk_a->insts[blk_a->inst_count - 1u];
            if (term_a->op != OC_IR_BR) continue;

            OcBlockId b = term_a->br_true.target;
            if (b == 0u || b == a || fn->blocks[b].removed) continue;
            size_t b_preds = cd.pred_off[b + 1u] - cd.pred_off[b];
            if (b_preds != 1u) continue;

            OcIrBlock *blk_b = &fn->blocks[b];

            /* Substitute B's block parameters with the arguments passed from A */
            if (blk_b->param_count > 0) {
                OcValId *repl = (OcValId *)malloc(fn->val_count * sizeof(OcValId));
                OC_ASSERT(repl != NULL);
                for (size_t v = 0; v < fn->val_count; v++) repl[v] = (OcValId)v;
                for (size_t p = 0; p < blk_b->param_count; p++) {
                    repl[blk_b->params[p]] = term_a->br_true.args[p];
                }
                oc_ir_opt_rewrite_uses(fn, repl);
                free(repl);
            }

            /* Drop A's BR terminator and append B's instructions */
            oc_ir_branch_free(&term_a->br_true);
            blk_a->inst_count--;

            for (size_t k = 0; k < blk_b->inst_count; k++) {
                oc_ir_block_append(fn, a, blk_b->insts[k]);
            }
            blk_b->inst_count = 0;
            blk_b->param_count = 0;
            blk_b->removed = true;
            oc_ir_fn_reindex_defs(fn);

            changed = true;
            any_changed = true;
            if (stats != NULL) stats->blocks_merged++;
            break; /* Rebuild CFG/preds before next merge */
        }

        cfg_dom_free(&cd);
    }

    if (any_changed) {
        oc_ir_fn_reindex_defs(fn);
    }
    return any_changed;
}

/* =========================================================================
 * Optimization Pipeline Drivers
 * ========================================================================= */

static bool run_tier1_cleanup(OcIrFn *fn, const OcTypeTable *types, OcIrOptStats *stats) {
    bool any = false;
    for (int iter = 0; iter < 4; iter++) {
        bool c1 = oc_ir_pass_const_fold_and_simplify(fn, types, stats);
        bool c2 = oc_ir_pass_dce(fn, stats);
        bool c3 = oc_ir_pass_cfg_simplify(fn, stats);
        if (!c1 && !c2 && !c3) break;
        any = true;
    }
    return any;
}

static bool run_tier2_passes(OcIrFn *fn, const OcTypeTable *types,
                             OcIrOptStats *stats, OcDiagEngine *verify_diag) {
    if (oc_ir_pass_sroa(fn, stats)) {
        oc_ir_pass_mem2reg(fn, stats);
        run_tier1_cleanup(fn, types, stats);
    }
    if (verify_diag != NULL && !oc_ir_verify_fn(fn, verify_diag)) return false;

    if (oc_ir_pass_tco(fn, stats)) {
        oc_ir_pass_cfg_simplify(fn, stats);
    }
    if (verify_diag != NULL && !oc_ir_verify_fn(fn, verify_diag)) return false;

    if (oc_ir_pass_escape_stack_promote(fn, types, stats)) {
        run_tier1_cleanup(fn, types, stats);
    }
    if (verify_diag != NULL && !oc_ir_verify_fn(fn, verify_diag)) return false;

    if (oc_ir_pass_sccp(fn, types, stats)) {
        run_tier1_cleanup(fn, types, stats);
    }
    if (verify_diag != NULL && !oc_ir_verify_fn(fn, verify_diag)) return false;

    if (oc_ir_pass_gvn(fn, stats)) {
        run_tier1_cleanup(fn, types, stats);
    }
    if (verify_diag != NULL && !oc_ir_verify_fn(fn, verify_diag)) return false;

    if (oc_ir_pass_licm(fn, stats)) {
        run_tier1_cleanup(fn, types, stats);
    }
    if (verify_diag != NULL && !oc_ir_verify_fn(fn, verify_diag)) return false;

    if (oc_ir_pass_iv_simplify(fn, stats)) {
        run_tier1_cleanup(fn, types, stats);
    }
    if (verify_diag != NULL && !oc_ir_verify_fn(fn, verify_diag)) return false;

    if (oc_ir_pass_value_range(fn, stats)) {
        oc_ir_pass_dce(fn, stats);
        oc_ir_pass_cfg_simplify(fn, stats);
    }
    if (verify_diag != NULL && !oc_ir_verify_fn(fn, verify_diag)) return false;

    if (oc_ir_pass_auto_vectorize(fn, stats)) {
        oc_ir_pass_dce(fn, stats);
        oc_ir_pass_cfg_simplify(fn, stats);
    }
    if (verify_diag != NULL && !oc_ir_verify_fn(fn, verify_diag)) return false;

    return true;
}

bool oc_ir_optimize_fn(OcIrFn *fn, const OcTypeTable *types, OcOptLevel level,
                       OcIrOptStats *stats, OcDiagEngine *verify_diag) {
    if (fn == NULL || fn->is_extern || level == OC_OPT_O0) {
        return true;
    }

    /* Tier 1 (-O1 and above) */
    if (level >= OC_OPT_O2) {
        oc_ir_pass_sroa(fn, stats);
    }
    oc_ir_pass_mem2reg(fn, stats);
    if (verify_diag != NULL && !oc_ir_verify_fn(fn, verify_diag)) return false;

    run_tier1_cleanup(fn, types, stats);
    if (verify_diag != NULL && !oc_ir_verify_fn(fn, verify_diag)) return false;

    /* Tier 2 (-O2) */
    if (level >= OC_OPT_O2) {
        if (!run_tier2_passes(fn, types, stats, verify_diag)) return false;
    }

    return true;
}

bool oc_ir_optimize_module(OcIrModule *mod, OcOptLevel level,
                           OcIrOptStats *stats, OcDiagEngine *verify_diag) {
    OC_ASSERT(mod != NULL);
    bool ok = true;
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (!oc_ir_optimize_fn(mod->fns[i], mod->types, level, stats, verify_diag)) {
            ok = false;
        }
    }
    if (ok && level >= OC_OPT_O2) {
        if (oc_ir_pass_inline(mod, stats)) {
            for (size_t i = 0; i < mod->fn_count; i++) {
                OcIrFn *fn = mod->fns[i];
                if (fn->is_extern) continue;
                oc_ir_pass_sroa(fn, stats);
                oc_ir_pass_mem2reg(fn, stats);
                run_tier1_cleanup(fn, mod->types, stats);
                if (!run_tier2_passes(fn, mod->types, stats, verify_diag)) {
                    ok = false;
                }
            }
        }
    }
    return ok;
}
