#include "ir/ir.h"

#include <inttypes.h>
#include <string.h>

void oc_ir_module_init(OcIrModule *mod, const OcSourceFile *source, const OcTypeTable *types) {
    OC_ASSERT(mod != NULL);
    memset(mod, 0, sizeof(*mod));
    oc_arena_init(&mod->arena, OC_ARENA_DEFAULT_BLOCK_SIZE);
    mod->source = source;
    mod->types = types;
}

static void free_inst(OcIrInst *inst) {
    free(inst->args);
    inst->args = NULL;
    inst->arg_count = 0;
    oc_ir_branch_free(&inst->br_true);
    oc_ir_branch_free(&inst->br_false);
}

void oc_ir_fn_free_contents(OcIrFn *fn) {
    if (fn == NULL) return;
    for (size_t b = 0; b < fn->block_count; b++) {
        OcIrBlock *blk = &fn->blocks[b];
        for (size_t i = 0; i < blk->inst_count; i++) {
            free_inst(&blk->insts[i]);
        }
        free(blk->insts);
        free(blk->params);
    }
    free(fn->blocks);
    free(fn->values);
    free(fn->slots);
    fn->blocks = NULL;
    fn->block_count = 0;
    fn->block_cap = 0;
    fn->values = NULL;
    fn->val_count = 0;
    fn->val_cap = 0;
    fn->slots = NULL;
    fn->slot_count = 0;
    fn->slot_cap = 0;
}

void oc_ir_module_destroy(OcIrModule *mod) {
    if (mod == NULL) return;
    for (size_t i = 0; i < mod->fn_count; i++) {
        oc_ir_fn_free_contents(mod->fns[i]);
    }
    free(mod->fns);
    free(mod->globals);
    free((void *)mod->link_libs);
    oc_arena_destroy(&mod->arena);
    memset(mod, 0, sizeof(*mod));
}

OcIrFn *oc_ir_fn_new(OcIrModule *mod, OcStr name, const OcType *const *param_types,
                     size_t param_count, const OcType *ret_type, bool is_extern, OcStr abi) {
    OC_ASSERT(mod != NULL);
    OcIrFn *fn = (OcIrFn *)oc_arena_alloc_zero(&mod->arena, sizeof(OcIrFn));
    OC_ASSERT(fn != NULL);

    char *name_copy = oc_arena_strdup_n(&mod->arena, name.data, name.len);
    fn->name = name_copy != NULL ? oc_str_from_parts(name_copy, name.len) : name;
    fn->ret_type = ret_type;
    fn->param_count = param_count;
    fn->is_extern = is_extern;
    fn->abi = abi;

    if (param_count > 0) {
        const OcType **pt = OC_ARENA_NEW_ARRAY(&mod->arena, const OcType *, param_count);
        OC_ASSERT(pt != NULL);
        memcpy(pt, param_types, param_count * sizeof(const OcType *));
        fn->param_types = pt;
    }

    if (mod->fn_count >= mod->fn_cap) {
        size_t new_cap = mod->fn_cap == 0 ? 16u : mod->fn_cap * 2u;
        OcIrFn **next = (OcIrFn **)realloc(mod->fns, new_cap * sizeof(OcIrFn *));
        OC_ASSERT(next != NULL);
        mod->fns = next;
        mod->fn_cap = new_cap;
    }
    mod->fns[mod->fn_count++] = fn;
    return fn;
}

OcBlockId oc_ir_block_new(OcIrFn *fn, OcStr label) {
    OC_ASSERT(fn != NULL);
    if (fn->block_count >= fn->block_cap) {
        size_t new_cap = fn->block_cap == 0 ? 8u : fn->block_cap * 2u;
        OcIrBlock *next = (OcIrBlock *)realloc(fn->blocks, new_cap * sizeof(OcIrBlock));
        OC_ASSERT(next != NULL);
        fn->blocks = next;
        fn->block_cap = new_cap;
    }
    OcBlockId id = (OcBlockId)fn->block_count++;
    OcIrBlock *b = &fn->blocks[id];
    memset(b, 0, sizeof(*b));
    b->id = id;
    b->label = label;
    return id;
}

OcValId oc_ir_val_new(OcIrFn *fn, const OcType *type, OcValDefKind def_kind,
                      OcBlockId def_block, uint32_t def_index) {
    OC_ASSERT(fn != NULL);
    if (fn->val_count >= fn->val_cap) {
        size_t new_cap = fn->val_cap == 0 ? 32u : fn->val_cap * 2u;
        OcIrValue *next = (OcIrValue *)realloc(fn->values, new_cap * sizeof(OcIrValue));
        OC_ASSERT(next != NULL);
        fn->values = next;
        fn->val_cap = new_cap;
    }
    OcValId id = (OcValId)fn->val_count++;
    fn->values[id] = (OcIrValue){
        .id = id,
        .type = type,
        .def_kind = def_kind,
        .def_block = def_block,
        .def_index = def_index,
        .is_dead = false
    };
    return id;
}

OcValId oc_ir_block_add_param(OcIrFn *fn, OcBlockId bid, const OcType *type) {
    OC_ASSERT(fn != NULL && bid < fn->block_count);
    OcIrBlock *b = &fn->blocks[bid];
    if (b->param_count >= b->param_cap) {
        size_t new_cap = b->param_cap == 0 ? 4u : b->param_cap * 2u;
        OcValId *next = (OcValId *)realloc(b->params, new_cap * sizeof(OcValId));
        OC_ASSERT(next != NULL);
        b->params = next;
        b->param_cap = new_cap;
    }
    uint32_t p_idx = (uint32_t)b->param_count;
    OcValId vid = oc_ir_val_new(fn, type, OC_VAL_BLOCK_PARAM, bid, p_idx);
    b->params[b->param_count++] = vid;
    return vid;
}

OcSlotId oc_ir_slot_new(OcIrFn *fn, OcStr name, const OcType *type) {
    OC_ASSERT(fn != NULL);
    if (fn->slot_count >= fn->slot_cap) {
        size_t new_cap = fn->slot_cap == 0 ? 16u : fn->slot_cap * 2u;
        OcIrSlot *next = (OcIrSlot *)realloc(fn->slots, new_cap * sizeof(OcIrSlot));
        OC_ASSERT(next != NULL);
        fn->slots = next;
        fn->slot_cap = new_cap;
    }
    OcSlotId sid = (OcSlotId)fn->slot_count++;
    fn->slots[sid] = (OcIrSlot){
        .id = sid,
        .name = name,
        .type = type,
        .addr_taken = false,
        .promoted = false
    };
    return sid;
}

void oc_ir_branch_init(OcIrBranch *br, OcBlockId target) {
    br->target = target;
    br->args = NULL;
    br->arg_count = 0;
    br->arg_cap = 0;
}

void oc_ir_branch_free(OcIrBranch *br) {
    if (br == NULL) return;
    free(br->args);
    br->args = NULL;
    br->arg_count = 0;
    br->arg_cap = 0;
}

void oc_ir_branch_push_arg(OcIrBranch *br, OcValId arg) {
    if (br->arg_count >= br->arg_cap) {
        size_t new_cap = br->arg_cap == 0 ? 4u : br->arg_cap * 2u;
        OcValId *next = (OcValId *)realloc(br->args, new_cap * sizeof(OcValId));
        OC_ASSERT(next != NULL);
        br->args = next;
        br->arg_cap = new_cap;
    }
    br->args[br->arg_count++] = arg;
}

void oc_ir_branch_set_args(OcIrBranch *br, const OcValId *args, size_t count) {
    br->arg_count = 0;
    for (size_t i = 0; i < count; i++) {
        oc_ir_branch_push_arg(br, args[i]);
    }
}

OcIrInst *oc_ir_block_append(OcIrFn *fn, OcBlockId bid, OcIrInst inst) {
    OC_ASSERT(fn != NULL && bid < fn->block_count);
    OcIrBlock *b = &fn->blocks[bid];
    if (b->inst_count >= b->inst_cap) {
        size_t new_cap = b->inst_cap == 0 ? 16u : b->inst_cap * 2u;
        OcIrInst *next = (OcIrInst *)realloc(b->insts, new_cap * sizeof(OcIrInst));
        OC_ASSERT(next != NULL);
        b->insts = next;
        b->inst_cap = new_cap;
    }
    uint32_t idx = (uint32_t)b->inst_count;
    if (inst.result != OC_VAL_INVALID && inst.result < fn->val_count) {
        fn->values[inst.result].def_kind = OC_VAL_INST;
        fn->values[inst.result].def_block = bid;
        fn->values[inst.result].def_index = idx;
    }
    b->insts[b->inst_count++] = inst;
    return &b->insts[idx];
}

static OcIrInst make_base_inst(OcIrOp op, OcValId res, const OcType *type) {
    OcIrInst inst;
    memset(&inst, 0, sizeof(inst));
    inst.op = op;
    inst.result = res;
    inst.type = type;
    inst.op0 = OC_VAL_INVALID;
    inst.op1 = OC_VAL_INVALID;
    inst.slot = OC_SLOT_INVALID;
    inst.br_true.target = OC_BLOCK_INVALID;
    inst.br_false.target = OC_BLOCK_INVALID;
    return inst;
}

OcValId oc_ir_emit_const_int(OcIrFn *fn, OcBlockId bid, const OcType *type, uint64_t val) {
    OcValId id = oc_ir_val_new(fn, type, OC_VAL_INST, bid, 0);
    OcIrInst inst = make_base_inst(OC_IR_CONST_INT, id, type);
    inst.imm_u64 = val;
    oc_ir_block_append(fn, bid, inst);
    return id;
}

OcValId oc_ir_emit_const_float(OcIrFn *fn, OcBlockId bid, const OcType *type, double val) {
    OcValId id = oc_ir_val_new(fn, type, OC_VAL_INST, bid, 0);
    OcIrInst inst = make_base_inst(OC_IR_CONST_FLOAT, id, type);
    inst.imm_f64 = val;
    oc_ir_block_append(fn, bid, inst);
    return id;
}

OcValId oc_ir_emit_const_bool(OcIrFn *fn, OcBlockId bid, const OcType *bool_ty, bool val) {
    OcValId id = oc_ir_val_new(fn, bool_ty, OC_VAL_INST, bid, 0);
    OcIrInst inst = make_base_inst(OC_IR_CONST_BOOL, id, bool_ty);
    inst.imm_bool = val;
    oc_ir_block_append(fn, bid, inst);
    return id;
}

OcValId oc_ir_emit_const_null(OcIrFn *fn, OcBlockId bid, const OcType *opt_ty) {
    OcValId id = oc_ir_val_new(fn, opt_ty, OC_VAL_INST, bid, 0);
    OcIrInst inst = make_base_inst(OC_IR_CONST_NULL, id, opt_ty);
    oc_ir_block_append(fn, bid, inst);
    return id;
}

OcValId oc_ir_emit_const_str(OcIrFn *fn, OcBlockId bid, const OcType *str_ty, OcStr text) {
    OcValId id = oc_ir_val_new(fn, str_ty, OC_VAL_INST, bid, 0);
    OcIrInst inst = make_base_inst(OC_IR_CONST_STR, id, str_ty);
    inst.str_val = text;
    oc_ir_block_append(fn, bid, inst);
    return id;
}

OcValId oc_ir_emit_global_addr(OcIrFn *fn, OcBlockId bid, const OcType *ptr_ty, OcStr global_name) {
    OcValId id = oc_ir_val_new(fn, ptr_ty, OC_VAL_INST, bid, (uint32_t)fn->blocks[bid].inst_count);
    OcIrInst inst = make_base_inst(OC_IR_GLOBAL_ADDR, id, ptr_ty);
    inst.str_val = global_name;
    oc_ir_block_append(fn, bid, inst);
    return id;
}

size_t oc_ir_global_add(OcIrModule *mod, OcIrGlobal g) {
    if (mod->global_count >= mod->global_cap) {
        size_t nc = mod->global_cap == 0 ? 16u : mod->global_cap * 2u;
        OcIrGlobal *next = (OcIrGlobal *)realloc(mod->globals, nc * sizeof(OcIrGlobal));
        OC_ASSERT(next != NULL);
        mod->globals = next;
        mod->global_cap = nc;
    }
    mod->globals[mod->global_count] = g;
    return mod->global_count++;
}

const OcIrGlobal *oc_ir_find_global(const OcIrModule *mod, OcStr name) {
    for (size_t i = 0; i < mod->global_count; i++) {
        if (oc_str_eq(mod->globals[i].name, name)) return &mod->globals[i];
    }
    return NULL;
}

OcValId oc_ir_emit_const_fn(OcIrFn *fn, OcBlockId bid, const OcType *fn_ty, OcStr fn_name) {
    OcValId id = oc_ir_val_new(fn, fn_ty, OC_VAL_INST, bid, 0);
    OcIrInst inst = make_base_inst(OC_IR_CONST_FN, id, fn_ty);
    inst.str_val = fn_name;
    oc_ir_block_append(fn, bid, inst);
    return id;
}

OcValId oc_ir_emit_unary(OcIrFn *fn, OcBlockId bid, OcIrOp op, const OcType *type, OcValId op0) {
    OcValId id = oc_ir_val_new(fn, type, OC_VAL_INST, bid, 0);
    OcIrInst inst = make_base_inst(op, id, type);
    inst.op0 = op0;
    oc_ir_block_append(fn, bid, inst);
    return id;
}

OcValId oc_ir_emit_binary(OcIrFn *fn, OcBlockId bid, OcIrOp op, const OcType *type,
                          OcValId op0, OcValId op1) {
    OcValId id = oc_ir_val_new(fn, type, OC_VAL_INST, bid, 0);
    OcIrInst inst = make_base_inst(op, id, type);
    inst.op0 = op0;
    inst.op1 = op1;
    oc_ir_block_append(fn, bid, inst);
    return id;
}

OcValId oc_ir_emit_slot_addr(OcIrFn *fn, OcBlockId bid, const OcType *ptr_ty, OcSlotId slot) {
    OC_ASSERT(slot < fn->slot_count);
    fn->slots[slot].addr_taken = true;
    OcValId id = oc_ir_val_new(fn, ptr_ty, OC_VAL_INST, bid, 0);
    OcIrInst inst = make_base_inst(OC_IR_SLOT_ADDR, id, ptr_ty);
    inst.slot = slot;
    oc_ir_block_append(fn, bid, inst);
    return id;
}

OcValId oc_ir_emit_slot_load(OcIrFn *fn, OcBlockId bid, const OcType *type, OcSlotId slot) {
    OC_ASSERT(slot < fn->slot_count);
    OcValId id = oc_ir_val_new(fn, type, OC_VAL_INST, bid, 0);
    OcIrInst inst = make_base_inst(OC_IR_SLOT_LOAD, id, type);
    inst.slot = slot;
    oc_ir_block_append(fn, bid, inst);
    return id;
}

void oc_ir_emit_slot_store(OcIrFn *fn, OcBlockId bid, OcSlotId slot, OcValId val) {
    OC_ASSERT(slot < fn->slot_count);
    OcIrInst inst = make_base_inst(OC_IR_SLOT_STORE, OC_VAL_INVALID, fn->slots[slot].type);
    inst.slot = slot;
    inst.op0 = val;
    oc_ir_block_append(fn, bid, inst);
}

void oc_ir_emit_bounds_check(OcIrFn *fn, OcBlockId bid, OcValId idx, OcValId len) {
    OcIrInst inst = make_base_inst(OC_IR_BOUNDS_CHECK, OC_VAL_INVALID, NULL);
    inst.op0 = idx;
    inst.op1 = len;
    oc_ir_block_append(fn, bid, inst);
}

void oc_ir_emit_null_check(OcIrFn *fn, OcBlockId bid, OcValId opt_val) {
    OcIrInst inst = make_base_inst(OC_IR_NULL_CHECK, OC_VAL_INVALID, NULL);
    inst.op0 = opt_val;
    oc_ir_block_append(fn, bid, inst);
}

void oc_ir_emit_div_zero_check(OcIrFn *fn, OcBlockId bid, OcValId divisor) {
    OcIrInst inst = make_base_inst(OC_IR_DIV_ZERO_CHECK, OC_VAL_INVALID, NULL);
    inst.op0 = divisor;
    oc_ir_block_append(fn, bid, inst);
}

void oc_ir_emit_br(OcIrFn *fn, OcBlockId bid, OcBlockId target,
                   const OcValId *args, size_t arg_count) {
    OcIrInst inst = make_base_inst(OC_IR_BR, OC_VAL_INVALID, NULL);
    oc_ir_branch_init(&inst.br_true, target);
    oc_ir_branch_set_args(&inst.br_true, args, arg_count);
    oc_ir_block_append(fn, bid, inst);
}

void oc_ir_emit_br_cond(OcIrFn *fn, OcBlockId bid, OcValId cond,
                        OcBlockId then_bb, const OcValId *then_args, size_t then_argc,
                        OcBlockId else_bb, const OcValId *else_args, size_t else_argc) {
    OcIrInst inst = make_base_inst(OC_IR_BR_COND, OC_VAL_INVALID, NULL);
    inst.op0 = cond;
    oc_ir_branch_init(&inst.br_true, then_bb);
    oc_ir_branch_set_args(&inst.br_true, then_args, then_argc);
    oc_ir_branch_init(&inst.br_false, else_bb);
    oc_ir_branch_set_args(&inst.br_false, else_args, else_argc);
    oc_ir_block_append(fn, bid, inst);
}

void oc_ir_emit_ret(OcIrFn *fn, OcBlockId bid, OcValId val) {
    OcIrInst inst = make_base_inst(OC_IR_RET, OC_VAL_INVALID, fn->ret_type);
    inst.op0 = val;
    oc_ir_block_append(fn, bid, inst);
}

void oc_ir_emit_unreachable(OcIrFn *fn, OcBlockId bid) {
    OcIrInst inst = make_base_inst(OC_IR_UNREACHABLE, OC_VAL_INVALID, NULL);
    oc_ir_block_append(fn, bid, inst);
}

void oc_ir_emit_panic(OcIrFn *fn, OcBlockId bid, OcStr msg) {
    OcIrInst inst = make_base_inst(OC_IR_UNREACHABLE, OC_VAL_INVALID, NULL);
    inst.str_val = msg;
    oc_ir_block_append(fn, bid, inst);
}

void oc_ir_emit_panic_value(OcIrFn *fn, OcBlockId bid, OcValId msg) {
    OcIrInst inst = make_base_inst(OC_IR_UNREACHABLE, OC_VAL_INVALID, NULL);
    inst.op0 = msg;
    oc_ir_block_append(fn, bid, inst);
}

bool oc_ir_op_is_terminator(OcIrOp op) {
    return op == OC_IR_BR || op == OC_IR_BR_COND ||
           op == OC_IR_RET || op == OC_IR_UNREACHABLE;
}

bool oc_ir_op_has_side_effects(OcIrOp op) {
    switch (op) {
        case OC_IR_SLOT_STORE:
        case OC_IR_STORE:
        case OC_IR_BOUNDS_CHECK:
        case OC_IR_NULL_CHECK:
        case OC_IR_DIV_ZERO_CHECK:
        case OC_IR_CALL:
        case OC_IR_CALL_INDIRECT:
        case OC_IR_BR:
        case OC_IR_BR_COND:
        case OC_IR_RET:
        case OC_IR_UNREACHABLE:
            return true;
        default:
            return false;
    }
}

bool oc_ir_block_is_terminated(const OcIrFn *fn, OcBlockId bid) {
    OC_ASSERT(fn != NULL && bid < fn->block_count);
    const OcIrBlock *b = &fn->blocks[bid];
    if (b->inst_count == 0) return false;
    return oc_ir_op_is_terminator(b->insts[b->inst_count - 1u].op);
}

bool oc_ir_module_has_main(const OcIrModule *mod) {
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (!mod->fns[i]->is_extern && oc_str_eq_cstr(mod->fns[i]->name, "main")) return true;
    }
    return false;
}

void oc_ir_fn_reindex_defs(OcIrFn *fn) {
    for (size_t v = 0; v < fn->val_count; v++) {
        fn->values[v].is_dead = true;
    }
    for (size_t b = 0; b < fn->block_count; b++) {
        OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed) continue;
        for (size_t p = 0; p < blk->param_count; p++) {
            OcValId vid = blk->params[p];
            if (vid < fn->val_count) {
                fn->values[vid].def_kind = OC_VAL_BLOCK_PARAM;
                fn->values[vid].def_block = (OcBlockId)b;
                fn->values[vid].def_index = (uint32_t)p;
                fn->values[vid].is_dead = false;
            }
        }
        for (size_t i = 0; i < blk->inst_count; i++) {
            OcValId vid = blk->insts[i].result;
            if (vid != OC_VAL_INVALID && vid < fn->val_count && !blk->insts[i].is_dead) {
                fn->values[vid].def_kind = OC_VAL_INST;
                fn->values[vid].def_block = (OcBlockId)b;
                fn->values[vid].def_index = (uint32_t)i;
                fn->values[vid].is_dead = false;
            }
        }
    }
}

const char *oc_ir_op_name(OcIrOp op) {
    switch (op) {
        case OC_IR_CONST_INT:      return "const.int";
        case OC_IR_CONST_FLOAT:    return "const.float";
        case OC_IR_CONST_BOOL:     return "const.bool";
        case OC_IR_CONST_NULL:     return "const.null";
        case OC_IR_CONST_STR:      return "const.str";
        case OC_IR_CONST_FN:       return "const.fn";
        case OC_IR_GLOBAL_ADDR:    return "global.addr";
        case OC_IR_COPY:           return "copy";
        case OC_IR_ADD:            return "add";
        case OC_IR_SUB:            return "sub";
        case OC_IR_MUL:            return "mul";
        case OC_IR_DIV:            return "div";
        case OC_IR_MOD:            return "mod";
        case OC_IR_WRAP_ADD:       return "wadd";
        case OC_IR_WRAP_SUB:       return "wsub";
        case OC_IR_WRAP_MUL:       return "wmul";
        case OC_IR_NEG:            return "neg";
        case OC_IR_BIT_AND:        return "and";
        case OC_IR_BIT_OR:         return "or";
        case OC_IR_BIT_XOR:        return "xor";
        case OC_IR_BIT_NOT:        return "bnot";
        case OC_IR_SHL:            return "shl";
        case OC_IR_SHR:            return "shr";
        case OC_IR_LOG_NOT:        return "not";
        case OC_IR_CMP_EQ:         return "cmp.eq";
        case OC_IR_CMP_NE:         return "cmp.ne";
        case OC_IR_CMP_LT:         return "cmp.lt";
        case OC_IR_CMP_LE:         return "cmp.le";
        case OC_IR_CMP_GT:         return "cmp.gt";
        case OC_IR_CMP_GE:         return "cmp.ge";
        case OC_IR_CAST:           return "cast";
        case OC_IR_SLOT_ADDR:      return "slot.addr";
        case OC_IR_SLOT_LOAD:      return "slot.load";
        case OC_IR_SLOT_STORE:     return "slot.store";
        case OC_IR_LOAD:           return "load";
        case OC_IR_STORE:          return "store";
        case OC_IR_FIELD_ADDR:     return "field.addr";
        case OC_IR_INDEX_ADDR:     return "index.addr";
        case OC_IR_PTR_ADD:        return "ptr.add";
        case OC_IR_SLICE_LEN:      return "slice.len";
        case OC_IR_SLICE_PTR:      return "slice.ptr";
        case OC_IR_SLICE_MAKE:     return "slice.make";
        case OC_IR_OPT_SOME:       return "opt.some";
        case OC_IR_OPT_IS_SOME:    return "opt.is_some";
        case OC_IR_OPT_UNWRAP:     return "opt.unwrap";
        case OC_IR_ERR_OK:         return "err.ok";
        case OC_IR_ERR_FAIL:       return "err.fail";
        case OC_IR_ERR_IS_ERR:     return "err.is_err";
        case OC_IR_ERR_UNWRAP_OK:  return "err.unwrap_ok";
        case OC_IR_ERR_UNWRAP_ERR: return "err.unwrap_err";
        case OC_IR_ENUM_TAG:       return "enum.tag";
        case OC_IR_ENUM_MAKE:      return "enum.make";
        case OC_IR_ENUM_PAYLOAD:   return "enum.payload";
        case OC_IR_BOUNDS_CHECK:   return "bounds_check";
        case OC_IR_NULL_CHECK:     return "null_check";
        case OC_IR_DIV_ZERO_CHECK: return "div_zero_check";
        case OC_IR_CALL:           return "call";
        case OC_IR_CALL_INDIRECT:  return "call.ind";
        case OC_IR_BR:             return "br";
        case OC_IR_BR_COND:        return "br_cond";
        case OC_IR_RET:            return "ret";
        case OC_IR_UNREACHABLE:    return "unreachable";
    }
    return "<unknown>";
}

/* --- IR Pretty Printer --- */

static void format_branch(const OcIrBranch *br, OcStrBuf *out) {
    oc_strbuf_push_fmt(out, "b%" PRIu32, br->target);
    if (br->arg_count > 0) {
        oc_strbuf_push_char(out, '(');
        for (size_t i = 0; i < br->arg_count; i++) {
            if (i > 0) oc_strbuf_push_cstr(out, ", ");
            oc_strbuf_push_fmt(out, "v%" PRIu32, br->args[i]);
        }
        oc_strbuf_push_char(out, ')');
    }
}

static void format_inst(const OcIrInst *inst, OcStrBuf *out) {
    oc_strbuf_push_cstr(out, "    ");
    if (inst->result != OC_VAL_INVALID) {
        oc_strbuf_push_fmt(out, "v%" PRIu32 ": ", inst->result);
        oc_type_format(inst->type, out);
        oc_strbuf_push_cstr(out, " = ");
    }
    oc_strbuf_push_cstr(out, oc_ir_op_name(inst->op));

    switch (inst->op) {
        case OC_IR_CONST_INT:
            if (oc_type_is_signed_int(inst->type)) {
                oc_strbuf_push_fmt(out, " %" PRId64, (int64_t)inst->imm_u64);
            } else {
                oc_strbuf_push_fmt(out, " %" PRIu64, inst->imm_u64);
            }
            break;
        case OC_IR_CONST_FLOAT:
            oc_strbuf_push_fmt(out, " %g", inst->imm_f64);
            break;
        case OC_IR_CONST_BOOL:
            oc_strbuf_push_fmt(out, " %s", inst->imm_bool ? "true" : "false");
            break;
        case OC_IR_CONST_NULL:
            break;
        case OC_IR_CONST_STR:
            oc_strbuf_push_fmt(out, " " OC_STR_FMT, OC_STR_ARG(inst->str_val));
            break;
        case OC_IR_CONST_FN:
        case OC_IR_GLOBAL_ADDR:
            oc_strbuf_push_fmt(out, " @" OC_STR_FMT, OC_STR_ARG(inst->str_val));
            break;
        case OC_IR_SLOT_ADDR:
        case OC_IR_SLOT_LOAD:
            oc_strbuf_push_fmt(out, " s%" PRIu32, inst->slot);
            break;
        case OC_IR_SLOT_STORE:
            oc_strbuf_push_fmt(out, " s%" PRIu32 ", v%" PRIu32, inst->slot, inst->op0);
            break;
        case OC_IR_FIELD_ADDR:
            oc_strbuf_push_fmt(out, " v%" PRIu32 ", #%" PRIu32 " (+%" PRIu64 ")",
                               inst->op0, inst->field_idx, inst->imm_u64);
            break;
        case OC_IR_ENUM_MAKE:
            oc_strbuf_push_fmt(out, " tag=%" PRIu32, inst->field_idx);
            for (size_t i = 0; i < inst->arg_count; i++) {
                oc_strbuf_push_fmt(out, ", v%" PRIu32, inst->args[i]);
            }
            break;
        case OC_IR_ENUM_PAYLOAD:
            oc_strbuf_push_fmt(out, " v%" PRIu32 ", #%" PRIu32, inst->op0, inst->field_idx);
            break;
        case OC_IR_ERR_FAIL:
            oc_strbuf_push_fmt(out, " tag=%" PRIu32, inst->field_idx);
            break;
        case OC_IR_CALL:
            oc_strbuf_push_fmt(out, " @" OC_STR_FMT "(", OC_STR_ARG(inst->str_val));
            for (size_t i = 0; i < inst->arg_count; i++) {
                if (i > 0) oc_strbuf_push_cstr(out, ", ");
                oc_strbuf_push_fmt(out, "v%" PRIu32, inst->args[i]);
            }
            oc_strbuf_push_char(out, ')');
            break;
        case OC_IR_CALL_INDIRECT:
            oc_strbuf_push_fmt(out, " v%" PRIu32 "(", inst->op0);
            for (size_t i = 0; i < inst->arg_count; i++) {
                if (i > 0) oc_strbuf_push_cstr(out, ", ");
                oc_strbuf_push_fmt(out, "v%" PRIu32, inst->args[i]);
            }
            oc_strbuf_push_char(out, ')');
            break;
        case OC_IR_BR:
            oc_strbuf_push_char(out, ' ');
            format_branch(&inst->br_true, out);
            break;
        case OC_IR_BR_COND:
            oc_strbuf_push_fmt(out, " v%" PRIu32 ", ", inst->op0);
            format_branch(&inst->br_true, out);
            oc_strbuf_push_cstr(out, ", ");
            format_branch(&inst->br_false, out);
            break;
        case OC_IR_RET:
            if (inst->op0 != OC_VAL_INVALID) {
                oc_strbuf_push_fmt(out, " v%" PRIu32, inst->op0);
            }
            break;
        case OC_IR_UNREACHABLE:
            if (inst->op0 != OC_VAL_INVALID) {
                oc_strbuf_push_fmt(out, " v%" PRIu32, inst->op0);
            }
            if (inst->str_val.len > 0) {
                oc_strbuf_push_fmt(out, " \"" OC_STR_FMT "\"", OC_STR_ARG(inst->str_val));
            }
            break;
        default:
            if (inst->op0 != OC_VAL_INVALID) {
                oc_strbuf_push_fmt(out, " v%" PRIu32, inst->op0);
                if (inst->op1 != OC_VAL_INVALID) {
                    oc_strbuf_push_fmt(out, ", v%" PRIu32, inst->op1);
                }
            }
            break;
    }
    oc_strbuf_push_char(out, '\n');
}

void oc_ir_format_fn(const OcIrFn *fn, OcStrBuf *out) {
    OC_ASSERT(fn != NULL && out != NULL);
    if (fn->is_extern) {
        oc_strbuf_push_cstr(out, "extern ");
        if (fn->abi.len > 0) {
            oc_strbuf_push_str(out, fn->abi);
            oc_strbuf_push_char(out, ' ');
        }
    }
    oc_strbuf_push_fmt(out, "fn @" OC_STR_FMT "(", OC_STR_ARG(fn->name));
    for (size_t i = 0; i < fn->param_count; i++) {
        if (i > 0) oc_strbuf_push_cstr(out, ", ");
        if (!fn->is_extern && fn->block_count > 0 && i < fn->blocks[0].param_count) {
            oc_strbuf_push_fmt(out, "v%" PRIu32 ": ", fn->blocks[0].params[i]);
        }
        oc_type_format(fn->param_types[i], out);
    }
    oc_strbuf_push_cstr(out, ") -> ");
    oc_type_format(fn->ret_type, out);

    if (fn->is_extern) {
        oc_strbuf_push_char(out, '\n');
        return;
    }

    oc_strbuf_push_cstr(out, " {\n");

    /* Print live stack slots */
    for (size_t s = 0; s < fn->slot_count; s++) {
        if (fn->slots[s].promoted) continue;
        oc_strbuf_push_fmt(out, "  slot s%" PRIu32 " : ", fn->slots[s].id);
        oc_type_format(fn->slots[s].type, out);
        if (fn->slots[s].name.len > 0) {
            oc_strbuf_push_fmt(out, "    ; " OC_STR_FMT, OC_STR_ARG(fn->slots[s].name));
        }
        oc_strbuf_push_char(out, '\n');
    }

    for (size_t b = 0; b < fn->block_count; b++) {
        const OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed) continue;
        oc_strbuf_push_fmt(out, "  b%" PRIu32, blk->id);
        if (blk->param_count > 0) {
            oc_strbuf_push_char(out, '(');
            for (size_t p = 0; p < blk->param_count; p++) {
                if (p > 0) oc_strbuf_push_cstr(out, ", ");
                OcValId vid = blk->params[p];
                oc_strbuf_push_fmt(out, "v%" PRIu32 ": ", vid);
                if (vid < fn->val_count) {
                    oc_type_format(fn->values[vid].type, out);
                } else {
                    oc_strbuf_push_cstr(out, "<invalid>");
                }
            }
            oc_strbuf_push_char(out, ')');
        }
        oc_strbuf_push_char(out, ':');
        if (blk->label.len > 0) {
            oc_strbuf_push_fmt(out, "    ; " OC_STR_FMT, OC_STR_ARG(blk->label));
        }
        oc_strbuf_push_char(out, '\n');

        for (size_t i = 0; i < blk->inst_count; i++) {
            if (blk->insts[i].is_dead) continue;
            format_inst(&blk->insts[i], out);
        }
    }

    oc_strbuf_push_cstr(out, "}\n");
}

void oc_ir_format_module(const OcIrModule *mod, OcStrBuf *out) {
    OC_ASSERT(mod != NULL && out != NULL);
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (i > 0) oc_strbuf_push_char(out, '\n');
        oc_ir_format_fn(mod->fns[i], out);
    }
}

void oc_ir_dump_module(const OcIrModule *mod, FILE *stream) {
    OC_ASSERT(mod != NULL && stream != NULL);
    OcStrBuf buf;
    oc_strbuf_init(&buf);
    oc_ir_format_module(mod, &buf);
    fwrite(oc_strbuf_cstr(&buf), 1u, buf.len, stream);
    oc_strbuf_free(&buf);
}
