#ifndef OC_IR_IR_H
#define OC_IR_IR_H

#include "common/arena.h"
#include "common/common.h"
#include "common/diag.h"
#include "common/str.h"
#include "sema/type.h"

typedef uint32_t OcValId;
typedef uint32_t OcBlockId;
typedef uint32_t OcSlotId;

#define OC_VAL_INVALID   UINT32_MAX
#define OC_BLOCK_INVALID UINT32_MAX
#define OC_SLOT_INVALID  UINT32_MAX

typedef enum {
    /* Constants */
    OC_IR_CONST_INT = 0,
    OC_IR_CONST_FLOAT,
    OC_IR_CONST_BOOL,
    OC_IR_CONST_NULL,
    OC_IR_CONST_STR,
    OC_IR_CONST_FN,
    OC_IR_GLOBAL_ADDR,    /* Address of a module global (str_val: its symbol) */

    /* SSA Copy */
    OC_IR_COPY,

    /* Arithmetic */
    OC_IR_ADD,
    OC_IR_SUB,
    OC_IR_MUL,
    OC_IR_DIV,
    OC_IR_MOD,
    OC_IR_WRAP_ADD,
    OC_IR_WRAP_SUB,
    OC_IR_WRAP_MUL,
    OC_IR_NEG,

    /* Bitwise & Shift */
    OC_IR_BIT_AND,
    OC_IR_BIT_OR,
    OC_IR_BIT_XOR,
    OC_IR_BIT_NOT,
    OC_IR_SHL,
    OC_IR_SHR,

    /* Logical */
    OC_IR_LOG_NOT,

    /* Comparisons (result: bool) */
    OC_IR_CMP_EQ,
    OC_IR_CMP_NE,
    OC_IR_CMP_LT,
    OC_IR_CMP_LE,
    OC_IR_CMP_GT,
    OC_IR_CMP_GE,

    /* Casts */
    OC_IR_CAST,

    /* Stack Slots & Memory */
    OC_IR_SLOT_ADDR,
    OC_IR_SLOT_LOAD,
    OC_IR_SLOT_STORE,
    OC_IR_LOAD,
    OC_IR_STORE,
    OC_IR_FIELD_ADDR,
    OC_IR_INDEX_ADDR,
    OC_IR_PTR_ADD,

    /* Slices, Optionals, Error Unions, Enums */
    OC_IR_SLICE_LEN,
    OC_IR_SLICE_PTR,
    OC_IR_SLICE_MAKE,
    OC_IR_OPT_SOME,
    OC_IR_OPT_IS_SOME,
    OC_IR_OPT_UNWRAP,
    OC_IR_ERR_OK,
    OC_IR_ERR_FAIL,
    OC_IR_ERR_IS_ERR,
    OC_IR_ERR_UNWRAP_OK,
    OC_IR_ERR_UNWRAP_ERR,
    OC_IR_ENUM_TAG,
    OC_IR_ENUM_MAKE,
    OC_IR_ENUM_PAYLOAD,

    /* Explicit Runtime Safety Checks (elidable by static analysis) */
    OC_IR_BOUNDS_CHECK,
    OC_IR_NULL_CHECK,
    OC_IR_DIV_ZERO_CHECK,


    /* Calls */
    OC_IR_CALL,
    OC_IR_CALL_INDIRECT,

    /* Block Terminators */
    OC_IR_BR,
    OC_IR_BR_COND,
    OC_IR_RET,
    OC_IR_UNREACHABLE
} OcIrOp;

typedef struct {
    OcBlockId target;
    OcValId *args;
    size_t arg_count;
    size_t arg_cap;
} OcIrBranch;

typedef struct {
    OcIrOp op;
    OcValId result;       /* OC_VAL_INVALID if instruction produces no value */
    const OcType *type;   /* Result type (or stored/checked type for void insts) */

    OcValId op0;
    OcValId op1;

    /* Extra payloads by opcode */
    uint64_t imm_u64;     /* CONST_INT (bit pattern), FIELD_ADDR offset, ENUM_TAG/PAYLOAD idx */
    double imm_f64;       /* CONST_FLOAT */
    bool imm_bool;        /* CONST_BOOL; CALL / CALL_INDIRECT: the callee is C variadic */
    OcStr str_val;        /* CONST_STR, CONST_FN, GLOBAL_ADDR, CALL callee_name */
    OcSlotId slot;        /* SLOT_ADDR, SLOT_LOAD, SLOT_STORE */
    uint32_t field_idx;   /* FIELD_ADDR field index, ENUM_MAKE tag, ENUM_PAYLOAD index */

    /* Call / enum payload argument list */
    OcValId *args;
    size_t arg_count;

    /* Branch targets (BR uses br_true; BR_COND uses br_true and br_false) */
    OcIrBranch br_true;
    OcIrBranch br_false;

    uint32_t debug_line;
    bool is_dead;
} OcIrInst;

typedef enum {
    OC_VAL_BLOCK_PARAM = 0,
    OC_VAL_INST
} OcValDefKind;

typedef struct {
    OcValId id;
    const OcType *type;
    OcValDefKind def_kind;
    OcBlockId def_block;
    uint32_t def_index;
    bool is_dead;
} OcIrValue;

typedef struct {
    OcSlotId id;
    OcStr name;
    const OcType *type;
    bool addr_taken;
    bool promoted;
} OcIrSlot;

typedef struct {
    OcBlockId id;
    OcStr label;

    OcValId *params;
    size_t param_count;
    size_t param_cap;

    OcIrInst *insts;
    size_t inst_count;
    size_t inst_cap;

    bool removed;
} OcIrBlock;

typedef struct {
    OcStr name;
    const OcType *ret_type;
    const OcType **param_types;
    size_t param_count;
    bool is_extern;
    OcStr abi;
    const OcSourceFile *source;
    uint32_t debug_line;

    OcIrSlot *slots;
    size_t slot_count;
    size_t slot_cap;

    OcIrValue *values;
    size_t val_count;
    size_t val_cap;

    OcIrBlock *blocks;
    size_t block_count;
    size_t block_cap;
} OcIrFn;

/* A dynamic-dispatch table: a code label followed by one 8-byte `jmp` thunk per method */
typedef struct {
    OcStr label;
    const OcStr *entries;
    size_t entry_count;
} OcIrVtable;

/* In a global's initializer: the 8 bytes at `offset` hold the address of `sym` + `addend` */
typedef struct {
    uint64_t offset;
    OcStr sym;
    int64_t addend;
} OcIrDataReloc;

/* A statically allocated object: a top-level `var` (mutable), an aggregate `const`, a string
 * or array a constant points into, or a compiler table */
typedef struct {
    OcStr name;               /* Symbol */
    const OcType *type;       /* NULL for raw bytes */
    bool is_mut;              /* .data / .bss; else read-only */
    uint8_t *bytes;           /* `size` bytes of initializer image (arena) */
    uint64_t size;
    uint32_t align;
    OcIrDataReloc *relocs;    /* Sorted by offset (arena) */
    size_t reloc_count;
} OcIrGlobal;

typedef struct {
    OcArena arena;
    const OcSourceFile *source;
    const OcTypeTable *types;

    OcIrFn **fns;
    size_t fn_count;
    size_t fn_cap;

    OcIrVtable *vtables;
    size_t vtable_count;

    OcIrGlobal *globals;
    size_t global_count;
    size_t global_cap;

    /* C libraries named by `@link("name")` on extern declarations, in first-use order */
    const char **link_libs;
    size_t link_lib_count;
    size_t link_lib_cap;
} OcIrModule;

/* Module & function lifecycle */
void oc_ir_module_init(OcIrModule *mod, const OcSourceFile *source, const OcTypeTable *types);
void oc_ir_module_destroy(OcIrModule *mod);

OcIrFn *oc_ir_fn_new(OcIrModule *mod, OcStr name, const OcType *const *param_types,
                     size_t param_count, const OcType *ret_type, bool is_extern, OcStr abi);
void oc_ir_fn_free_contents(OcIrFn *fn);

/* Block, slot, value & instruction builders */
OcBlockId oc_ir_block_new(OcIrFn *fn, OcStr label);
OcValId oc_ir_block_add_param(OcIrFn *fn, OcBlockId bid, const OcType *type);
OcSlotId oc_ir_slot_new(OcIrFn *fn, OcStr name, const OcType *type);

OcValId oc_ir_val_new(OcIrFn *fn, const OcType *type, OcValDefKind def_kind,
                      OcBlockId def_block, uint32_t def_index);

OcIrInst *oc_ir_block_append(OcIrFn *fn, OcBlockId bid, OcIrInst inst);

void oc_ir_branch_init(OcIrBranch *br, OcBlockId target);
void oc_ir_branch_free(OcIrBranch *br);
void oc_ir_branch_push_arg(OcIrBranch *br, OcValId arg);
void oc_ir_branch_set_args(OcIrBranch *br, const OcValId *args, size_t count);

/* Convenience emitters */
OcValId oc_ir_emit_const_int(OcIrFn *fn, OcBlockId bid, const OcType *type, uint64_t val);
OcValId oc_ir_emit_const_float(OcIrFn *fn, OcBlockId bid, const OcType *type, double val);
OcValId oc_ir_emit_const_bool(OcIrFn *fn, OcBlockId bid, const OcType *bool_ty, bool val);
OcValId oc_ir_emit_const_null(OcIrFn *fn, OcBlockId bid, const OcType *opt_ty);
OcValId oc_ir_emit_const_str(OcIrFn *fn, OcBlockId bid, const OcType *str_ty, OcStr text);
OcValId oc_ir_emit_const_fn(OcIrFn *fn, OcBlockId bid, const OcType *fn_ty, OcStr fn_name);
OcValId oc_ir_emit_global_addr(OcIrFn *fn, OcBlockId bid, const OcType *ptr_ty, OcStr global_name);

/* Appends a global to the module and returns its index */
size_t oc_ir_global_add(OcIrModule *mod, OcIrGlobal g);
const OcIrGlobal *oc_ir_find_global(const OcIrModule *mod, OcStr name);

OcValId oc_ir_emit_unary(OcIrFn *fn, OcBlockId bid, OcIrOp op, const OcType *type, OcValId op0);
OcValId oc_ir_emit_binary(OcIrFn *fn, OcBlockId bid, OcIrOp op, const OcType *type,
                          OcValId op0, OcValId op1);
OcValId oc_ir_emit_slot_addr(OcIrFn *fn, OcBlockId bid, const OcType *ptr_ty, OcSlotId slot);
OcValId oc_ir_emit_slot_load(OcIrFn *fn, OcBlockId bid, const OcType *type, OcSlotId slot);
void oc_ir_emit_slot_store(OcIrFn *fn, OcBlockId bid, OcSlotId slot, OcValId val);

void oc_ir_emit_bounds_check(OcIrFn *fn, OcBlockId bid, OcValId idx, OcValId len);
void oc_ir_emit_null_check(OcIrFn *fn, OcBlockId bid, OcValId opt_val);
void oc_ir_emit_div_zero_check(OcIrFn *fn, OcBlockId bid, OcValId divisor);

void oc_ir_emit_br(OcIrFn *fn, OcBlockId bid, OcBlockId target,
                   const OcValId *args, size_t arg_count);
void oc_ir_emit_br_cond(OcIrFn *fn, OcBlockId bid, OcValId cond,
                        OcBlockId then_bb, const OcValId *then_args, size_t then_argc,
                        OcBlockId else_bb, const OcValId *else_args, size_t else_argc);
void oc_ir_emit_ret(OcIrFn *fn, OcBlockId bid, OcValId val);
void oc_ir_emit_unreachable(OcIrFn *fn, OcBlockId bid);
/* `unreachable` that panics with `msg` (string-literal escaped, without quotes) */
void oc_ir_emit_panic(OcIrFn *fn, OcBlockId bid, OcStr msg);
/* Panics with the run-time `str` value `msg` (a terminator) */
void oc_ir_emit_panic_value(OcIrFn *fn, OcBlockId bid, OcValId msg);

/* Queries */
/* True if the module defines the program entry point `main` (a linked program needs one) */
bool oc_ir_module_has_main(const OcIrModule *mod);
bool oc_ir_op_is_terminator(OcIrOp op);
bool oc_ir_op_has_side_effects(OcIrOp op);
const char *oc_ir_op_name(OcIrOp op);
bool oc_ir_block_is_terminated(const OcIrFn *fn, OcBlockId bid);
void oc_ir_fn_reindex_defs(OcIrFn *fn);

/* Formatting & dumping */
void oc_ir_format_fn(const OcIrFn *fn, OcStrBuf *out);
void oc_ir_format_module(const OcIrModule *mod, OcStrBuf *out);
void oc_ir_dump_module(const OcIrModule *mod, FILE *stream);

/* Verifier (implemented in ir_verify.c) */
bool oc_ir_verify_fn(const OcIrFn *fn, OcDiagEngine *diag);
bool oc_ir_verify_module(const OcIrModule *mod, OcDiagEngine *diag);

#endif /* OC_IR_IR_H */
