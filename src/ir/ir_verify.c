#include "ir/ir.h"

#include <inttypes.h>
#include <stdarg.h>
#include <string.h>

typedef struct {
    const OcIrFn *fn;
    OcDiagEngine *diag;
    bool ok;

    /* Reachability & dominator tree (indexed by OcBlockId) */
    bool *reachable;
    uint32_t *rpo_num;      /* Position in RPO (UINT32_MAX if unreachable) */
    OcBlockId *rpo_order;
    size_t rpo_count;
    OcBlockId *idom;
} OcVerifyCtx;

static void verify_err(OcVerifyCtx *v, const char *fmt, ...) {
    v->ok = false;
    if (v->diag == NULL) return;
    OcStrBuf buf;
    oc_strbuf_init(&buf);
    oc_strbuf_push_fmt(&buf, "IR verify error in @" OC_STR_FMT ": ", OC_STR_ARG(v->fn->name));
    va_list args;
    va_start(args, fmt);
    oc_strbuf_push_vfmt(&buf, fmt, args);
    va_end(args);
    oc_diag_report(v->diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0), "%s", oc_strbuf_cstr(&buf));
    oc_strbuf_free(&buf);
}

static void dfs_postorder(const OcIrFn *fn, OcBlockId bid, bool *visited,
                          OcBlockId *post, size_t *post_count) {
    if (bid >= fn->block_count || fn->blocks[bid].removed || visited[bid]) {
        return;
    }
    visited[bid] = true;
    const OcIrBlock *blk = &fn->blocks[bid];
    if (blk->inst_count > 0) {
        const OcIrInst *term = &blk->insts[blk->inst_count - 1u];
        if (term->op == OC_IR_BR) {
            dfs_postorder(fn, term->br_true.target, visited, post, post_count);
        } else if (term->op == OC_IR_BR_COND) {
            dfs_postorder(fn, term->br_true.target, visited, post, post_count);
            dfs_postorder(fn, term->br_false.target, visited, post, post_count);
        }
    }
    post[(*post_count)++] = bid;
}

static OcBlockId intersect_dom(const OcVerifyCtx *v, OcBlockId b1, OcBlockId b2) {
    while (b1 != b2) {
        while (v->rpo_num[b1] > v->rpo_num[b2]) {
            b1 = v->idom[b1];
        }
        while (v->rpo_num[b2] > v->rpo_num[b1]) {
            b2 = v->idom[b2];
        }
    }
    return b1;
}

static void compute_dominators(OcVerifyCtx *v) {
    size_t n = v->fn->block_count;
    v->reachable = (bool *)calloc(n, sizeof(bool));
    v->rpo_num = (uint32_t *)malloc(n * sizeof(uint32_t));
    v->rpo_order = (OcBlockId *)malloc(n * sizeof(OcBlockId));
    v->idom = (OcBlockId *)malloc(n * sizeof(OcBlockId));
    OC_ASSERT(v->reachable != NULL && v->rpo_num != NULL && v->rpo_order != NULL && v->idom != NULL);

    for (size_t i = 0; i < n; i++) {
        v->rpo_num[i] = UINT32_MAX;
        v->idom[i] = OC_BLOCK_INVALID;
    }

    OcBlockId *post = (OcBlockId *)malloc(n * sizeof(OcBlockId));
    OC_ASSERT(post != NULL);
    size_t post_count = 0;
    dfs_postorder(v->fn, 0u, v->reachable, post, &post_count);

    v->rpo_count = post_count;
    for (size_t i = 0; i < post_count; i++) {
        OcBlockId bid = post[post_count - 1u - i];
        v->rpo_order[i] = bid;
        v->rpo_num[bid] = (uint32_t)i;
    }
    free(post);

    if (post_count == 0) return;

    /* Build predecessor lists for reachable blocks */
    size_t *pred_counts = (size_t *)calloc(n, sizeof(size_t));
    size_t *pred_offsets = (size_t *)calloc(n + 1u, sizeof(size_t));
    OC_ASSERT(pred_counts != NULL && pred_offsets != NULL);

    for (size_t i = 0; i < v->rpo_count; i++) {
        OcBlockId bid = v->rpo_order[i];
        const OcIrBlock *blk = &v->fn->blocks[bid];
        if (blk->inst_count == 0) continue;
        const OcIrInst *term = &blk->insts[blk->inst_count - 1u];
        if (term->op == OC_IR_BR && term->br_true.target < n && v->reachable[term->br_true.target]) {
            pred_counts[term->br_true.target]++;
        } else if (term->op == OC_IR_BR_COND) {
            if (term->br_true.target < n && v->reachable[term->br_true.target]) {
                pred_counts[term->br_true.target]++;
            }
            if (term->br_false.target < n && v->reachable[term->br_false.target]) {
                pred_counts[term->br_false.target]++;
            }
        }
    }

    size_t total_edges = 0;
    for (size_t i = 0; i < n; i++) {
        pred_offsets[i] = total_edges;
        total_edges += pred_counts[i];
    }
    pred_offsets[n] = total_edges;

    OcBlockId *preds = (OcBlockId *)malloc((total_edges > 0 ? total_edges : 1u) * sizeof(OcBlockId));
    size_t *cursor = (size_t *)malloc(n * sizeof(size_t));
    OC_ASSERT(preds != NULL && cursor != NULL);
    memcpy(cursor, pred_offsets, n * sizeof(size_t));

    for (size_t i = 0; i < v->rpo_count; i++) {
        OcBlockId bid = v->rpo_order[i];
        const OcIrBlock *blk = &v->fn->blocks[bid];
        if (blk->inst_count == 0) continue;
        const OcIrInst *term = &blk->insts[blk->inst_count - 1u];
        if (term->op == OC_IR_BR && term->br_true.target < n && v->reachable[term->br_true.target]) {
            preds[cursor[term->br_true.target]++] = bid;
        } else if (term->op == OC_IR_BR_COND) {
            if (term->br_true.target < n && v->reachable[term->br_true.target]) {
                preds[cursor[term->br_true.target]++] = bid;
            }
            if (term->br_false.target < n && v->reachable[term->br_false.target]) {
                preds[cursor[term->br_false.target]++] = bid;
            }
        }
    }

    /* Cooper-Harvey-Kennedy iterative dominator algorithm */
    v->idom[0] = 0;
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 1u; i < v->rpo_count; i++) {
            OcBlockId b = v->rpo_order[i];
            OcBlockId new_idom = OC_BLOCK_INVALID;
            for (size_t e = pred_offsets[b]; e < pred_offsets[b + 1u]; e++) {
                OcBlockId p = preds[e];
                if (v->idom[p] == OC_BLOCK_INVALID) continue;
                if (new_idom == OC_BLOCK_INVALID) {
                    new_idom = p;
                } else {
                    new_idom = intersect_dom(v, p, new_idom);
                }
            }
            if (new_idom != OC_BLOCK_INVALID && v->idom[b] != new_idom) {
                v->idom[b] = new_idom;
                changed = true;
            }
        }
    }

    free(preds);
    free(cursor);
    free(pred_counts);
    free(pred_offsets);
}

static bool dominates(const OcVerifyCtx *v, OcBlockId dom_bb, OcBlockId use_bb) {
    if (dom_bb == use_bb) return true;
    if (!v->reachable[use_bb]) return true;
    OcBlockId cur = use_bb;
    while (cur != OC_BLOCK_INVALID && cur != dom_bb) {
        OcBlockId next = v->idom[cur];
        if (next == cur) break;
        cur = next;
    }
    return cur == dom_bb;
}

static void verify_use(OcVerifyCtx *v, OcValId val, OcBlockId use_bb, uint32_t use_idx, const char *role) {
    if (val == OC_VAL_INVALID || val >= v->fn->val_count) {
        verify_err(v, "b%" PRIu32 " inst #%" PRIu32 ": invalid value id v%" PRIu32 " (%s)",
                   use_bb, use_idx, val, role);
        return;
    }
    const OcIrValue *def = &v->fn->values[val];
    if (def->is_dead) {
        verify_err(v, "b%" PRIu32 " inst #%" PRIu32 ": use of dead value v%" PRIu32 " (%s)",
                   use_bb, use_idx, val, role);
        return;
    }
    if (def->def_block >= v->fn->block_count || v->fn->blocks[def->def_block].removed) {
        verify_err(v, "b%" PRIu32 " inst #%" PRIu32 ": value v%" PRIu32 " defined in removed block b%" PRIu32,
                   use_bb, use_idx, val, def->def_block);
        return;
    }
    if (!v->reachable[use_bb]) {
        return;
    }
    if (def->def_block == use_bb) {
        if (def->def_kind == OC_VAL_INST && def->def_index >= use_idx) {
            verify_err(v, "b%" PRIu32 " inst #%" PRIu32 ": value v%" PRIu32 " used before definition (#%" PRIu32 ")",
                       use_bb, use_idx, val, def->def_index);
        }
    } else if (!dominates(v, def->def_block, use_bb)) {
        verify_err(v, "b%" PRIu32 " inst #%" PRIu32 ": definition of v%" PRIu32 " in b%" PRIu32 " does not dominate use",
                   use_bb, use_idx, val, def->def_block);
    }
}

static void verify_branch(OcVerifyCtx *v, const OcIrBranch *br, OcBlockId from_bb, uint32_t inst_idx) {
    if (br->target >= v->fn->block_count || v->fn->blocks[br->target].removed) {
        verify_err(v, "b%" PRIu32 ": branch targets invalid or removed block b%" PRIu32,
                   from_bb, br->target);
        return;
    }
    const OcIrBlock *dst = &v->fn->blocks[br->target];
    if (br->arg_count != dst->param_count) {
        verify_err(v, "b%" PRIu32 " -> b%" PRIu32 ": branch passes %zu arg(s), but target expects %zu block param(s)",
                   from_bb, br->target, br->arg_count, dst->param_count);
        return;
    }
    for (size_t i = 0; i < br->arg_count; i++) {
        verify_use(v, br->args[i], from_bb, inst_idx, "branch arg");
        if (br->args[i] < v->fn->val_count && dst->params[i] < v->fn->val_count) {
            const OcType *at = v->fn->values[br->args[i]].type;
            const OcType *pt = v->fn->values[dst->params[i]].type;
            if (!oc_type_eq(at, pt)) {
                verify_err(v, "b%" PRIu32 " -> b%" PRIu32 ": branch arg #%zu type mismatch",
                           from_bb, br->target, i);
            }
        }
    }
}

bool oc_ir_verify_fn(const OcIrFn *fn, OcDiagEngine *diag) {
    OC_ASSERT(fn != NULL);
    if (fn->is_extern) {
        return true;
    }

    OcVerifyCtx v;
    memset(&v, 0, sizeof(v));
    v.fn = fn;
    v.diag = diag;
    v.ok = true;

    if (fn->block_count == 0 || fn->blocks[0].removed) {
        verify_err(&v, "function has no live entry block b0");
        return false;
    }

    if (fn->blocks[0].param_count != fn->param_count) {
        verify_err(&v, "entry block b0 has %zu param(s), expected %zu",
                   fn->blocks[0].param_count, fn->param_count);
    } else {
        for (size_t i = 0; i < fn->param_count; i++) {
            OcValId vid = fn->blocks[0].params[i];
            if (vid >= fn->val_count || !oc_type_eq(fn->values[vid].type, fn->param_types[i])) {
                verify_err(&v, "entry block b0 param #%zu does not match function signature", i);
            }
        }
    }

    /* Basic block termination checks before computing dominators */
    for (size_t b = 0; b < fn->block_count; b++) {
        const OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed) continue;
        if (blk->inst_count == 0) {
            verify_err(&v, "b%" PRIu32 " is empty (missing terminator)", blk->id);
            continue;
        }
        for (size_t i = 0; i < blk->inst_count; i++) {
            const OcIrInst *inst = &blk->insts[i];
            if (inst->is_dead) {
                verify_err(&v, "b%" PRIu32 " inst #%zu is still marked dead", blk->id, i);
                continue;
            }
            bool is_term = oc_ir_op_is_terminator(inst->op);
            if (i + 1u < blk->inst_count && is_term) {
                verify_err(&v, "b%" PRIu32 " has terminator '%s' before end of block",
                           blk->id, oc_ir_op_name(inst->op));
            }
            if (i + 1u == blk->inst_count && !is_term) {
                verify_err(&v, "b%" PRIu32 " does not end with a terminator (ends with '%s')",
                           blk->id, oc_ir_op_name(inst->op));
            }
        }
    }

    compute_dominators(&v);

    /* Instruction-level SSA dominance and type checks */
    for (size_t b = 0; b < fn->block_count; b++) {
        const OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed) continue;

        for (size_t p = 0; p < blk->param_count; p++) {
            OcValId pid = blk->params[p];
            if (pid >= fn->val_count || fn->values[pid].def_kind != OC_VAL_BLOCK_PARAM ||
                fn->values[pid].def_block != blk->id || fn->values[pid].def_index != (uint32_t)p) {
                verify_err(&v, "b%" PRIu32 " param #%zu metadata is out of sync", blk->id, p);
            }
        }

        for (size_t i = 0; i < blk->inst_count; i++) {
            const OcIrInst *inst = &blk->insts[i];
            uint32_t idx = (uint32_t)i;

            if (inst->result != OC_VAL_INVALID) {
                if (inst->result >= fn->val_count ||
                    fn->values[inst->result].def_kind != OC_VAL_INST ||
                    fn->values[inst->result].def_block != blk->id ||
                    fn->values[inst->result].def_index != idx) {
                    verify_err(&v, "b%" PRIu32 " inst #%zu result v%" PRIu32 " def metadata out of sync",
                               blk->id, i, inst->result);
                }
            }

            switch (inst->op) {
                case OC_IR_CONST_INT:
                case OC_IR_CONST_FLOAT:
                case OC_IR_CONST_BOOL:
                case OC_IR_CONST_NULL:
                case OC_IR_CONST_STR:
                case OC_IR_CONST_FN:
                case OC_IR_GLOBAL_ADDR:
                case OC_IR_UNREACHABLE:
                case OC_IR_ERR_FAIL:
                    break;

                case OC_IR_SLOT_ADDR:
                case OC_IR_SLOT_LOAD:
                    if (inst->slot >= fn->slot_count || fn->slots[inst->slot].promoted) {
                        verify_err(&v, "b%" PRIu32 " inst #%zu references invalid/promoted slot s%" PRIu32,
                                   blk->id, i, inst->slot);
                    }
                    break;

                case OC_IR_SLOT_STORE:
                    if (inst->slot >= fn->slot_count || fn->slots[inst->slot].promoted) {
                        verify_err(&v, "b%" PRIu32 " inst #%zu stores to invalid/promoted slot s%" PRIu32,
                                   blk->id, i, inst->slot);
                    }
                    verify_use(&v, inst->op0, blk->id, idx, "slot.store value");
                    break;

                case OC_IR_COPY:
                case OC_IR_NEG:
                case OC_IR_BIT_NOT:
                case OC_IR_LOG_NOT:
                case OC_IR_CAST:
                case OC_IR_LOAD:
                case OC_IR_FIELD_ADDR:
                case OC_IR_SLICE_LEN:
                case OC_IR_SLICE_PTR:
                case OC_IR_OPT_SOME:
                case OC_IR_OPT_IS_SOME:
                case OC_IR_OPT_UNWRAP:
                case OC_IR_ERR_OK:
                case OC_IR_ERR_IS_ERR:
                case OC_IR_ERR_UNWRAP_OK:
                case OC_IR_ERR_UNWRAP_ERR:
                case OC_IR_ENUM_TAG:
                case OC_IR_ENUM_PAYLOAD:
                case OC_IR_NULL_CHECK:
                case OC_IR_DIV_ZERO_CHECK:
                    verify_use(&v, inst->op0, blk->id, idx, "op0");
                    break;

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
                case OC_IR_SHR:
                case OC_IR_CMP_EQ:
                case OC_IR_CMP_NE:
                case OC_IR_CMP_LT:
                case OC_IR_CMP_LE:
                case OC_IR_CMP_GT:
                case OC_IR_CMP_GE:
                case OC_IR_STORE:
                case OC_IR_INDEX_ADDR:
                case OC_IR_PTR_ADD:
                case OC_IR_SLICE_MAKE:
                case OC_IR_BOUNDS_CHECK:
                    verify_use(&v, inst->op0, blk->id, idx, "op0");
                    verify_use(&v, inst->op1, blk->id, idx, "op1");
                    if (inst->op >= OC_IR_CMP_EQ && inst->op <= OC_IR_CMP_GE) {
                        if (inst->type == NULL || inst->type->kind != OC_TY_BOOL) {
                            verify_err(&v, "b%" PRIu32 " inst #%zu comparison result must be 'bool'",
                                       blk->id, i);
                        }
                    }
                    if (inst->op == OC_IR_BOUNDS_CHECK &&
                        inst->op0 < fn->val_count && inst->op1 < fn->val_count) {
                        if (!oc_type_is_int(fn->values[inst->op0].type) ||
                            !oc_type_is_int(fn->values[inst->op1].type)) {
                            verify_err(&v, "b%" PRIu32 " inst #%zu bounds_check requires integer operands",
                                       blk->id, i);
                        }
                    }
                    break;

                case OC_IR_ENUM_MAKE:
                case OC_IR_CALL:
                    for (size_t a = 0; a < inst->arg_count; a++) {
                        verify_use(&v, inst->args[a], blk->id, idx, "call/enum arg");
                    }
                    break;

                case OC_IR_CALL_INDIRECT:
                    verify_use(&v, inst->op0, blk->id, idx, "callee");
                    for (size_t a = 0; a < inst->arg_count; a++) {
                        verify_use(&v, inst->args[a], blk->id, idx, "call arg");
                    }
                    break;

                case OC_IR_BR:
                    verify_branch(&v, &inst->br_true, blk->id, idx);
                    break;

                case OC_IR_BR_COND:
                    verify_use(&v, inst->op0, blk->id, idx, "br_cond condition");
                    if (inst->op0 < fn->val_count &&
                        (fn->values[inst->op0].type == NULL ||
                         fn->values[inst->op0].type->kind != OC_TY_BOOL)) {
                        verify_err(&v, "b%" PRIu32 " inst #%zu br_cond condition must be 'bool'",
                                   blk->id, i);
                    }
                    verify_branch(&v, &inst->br_true, blk->id, idx);
                    verify_branch(&v, &inst->br_false, blk->id, idx);
                    break;

                case OC_IR_RET:
                    if (inst->op0 != OC_VAL_INVALID) {
                        verify_use(&v, inst->op0, blk->id, idx, "ret value");
                        if (inst->op0 < fn->val_count && fn->ret_type != NULL &&
                            !oc_type_eq(fn->values[inst->op0].type, fn->ret_type)) {
                            verify_err(&v, "b%" PRIu32 " inst #%zu ret value type mismatch", blk->id, i);
                        }
                    } else if (fn->ret_type != NULL && fn->ret_type->kind != OC_TY_VOID &&
                               fn->ret_type->kind != OC_TY_NORETURN) {
                        verify_err(&v, "b%" PRIu32 " inst #%zu bare 'ret' in non-void function", blk->id, i);
                    }
                    break;
            }
        }
    }

    free(v.reachable);
    free(v.rpo_num);
    free(v.rpo_order);
    free(v.idom);
    return v.ok;
}

bool oc_ir_verify_module(const OcIrModule *mod, OcDiagEngine *diag) {
    OC_ASSERT(mod != NULL);
    bool all_ok = true;
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (!oc_ir_verify_fn(mod->fns[i], diag)) {
            all_ok = false;
        }
    }
    return all_ok;
}
