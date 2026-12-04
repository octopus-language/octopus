#ifndef OC_BACKEND_X64_MACH_H
#define OC_BACKEND_X64_MACH_H

#include "backend/target.h"
#include "common/arena.h"
#include "common/common.h"
#include "common/diag.h"
#include "common/map.h"
#include "common/str.h"

/* =========================================================================
 * Structured x86-64 Machine IR
 *
 * Intermediate representation shared between:
 *   - x64_codegen.c (IR -> OcMachModule)
 *   - peephole.c    (OcMachModule -> OcMachModule)
 *   - x64_obj.c     (OcMachModule -> PE/COFF .obj / ELF64 .o)
 *   - x64_mach.c    (OcMachModule <-> Intel-syntax .s text)
 * ========================================================================= */

#define OC_MACH_SYM_NONE UINT32_MAX

typedef enum {
    OC_CC_E = 0,
    OC_CC_NE,
    OC_CC_B,
    OC_CC_AE,
    OC_CC_BE,
    OC_CC_A,
    OC_CC_L,
    OC_CC_GE,
    OC_CC_LE,
    OC_CC_G,
    OC_CC_O,
    OC_CC_NO,
    OC_CC_S,
    OC_CC_NS,
    OC_CC_P,
    OC_CC_NP
} OcMachCC;

typedef enum {
    /* Directives & metadata */
    OC_M_SECTION_TEXT = 0,
    OC_M_SECTION_RODATA,
    OC_M_SECTION_DATA,   /* Initialized mutable data */
    OC_M_SECTION_RELRO,  /* Read-only data that holds addresses (ELF: .data.rel.ro; COFF: .rdata) */
    OC_M_SECTION_BSS,    /* Zero-initialized mutable data */
    OC_M_GLOBL,
    OC_M_EXTERN,
    OC_M_TYPE_FUNC,
    OC_M_LABEL,
    OC_M_BALIGN,
    OC_M_DATA_BYTES,
    OC_M_DATA_U32,
    OC_M_DATA_U64,
    OC_M_DATA_ZERO,      /* aux_u64 zero bytes */
    OC_M_DATA_ADDR64,    /* 8-byte absolute address of sym_id + (int64_t)aux_u64 */
    OC_M_DEBUG_FILE,
    OC_M_DEBUG_LOC,

    /* 0-operand instructions */
    OC_M_RET,
    OC_M_UD2,
    OC_M_CDQ,
    OC_M_CQO,
    OC_M_NOP,

    /* Stack & control flow */
    OC_M_PUSH,
    OC_M_POP,
    OC_M_CALL,
    OC_M_JMP,
    OC_M_JCC,
    OC_M_SETCC,

    /* Data movement & address */
    OC_M_MOV,
    OC_M_MOVABS,
    OC_M_MOVSX,
    OC_M_MOVZX,
    OC_M_MOVSXD,
    OC_M_LEA,

    /* Integer ALU, unary & shifts */
    OC_M_ADD,
    OC_M_OR,
    OC_M_AND,
    OC_M_SUB,
    OC_M_XOR,
    OC_M_CMP,
    OC_M_TEST,
    OC_M_IMUL,
    OC_M_MUL,
    OC_M_IDIV,
    OC_M_DIV,
    OC_M_NEG,
    OC_M_NOT,
    OC_M_SHL,
    OC_M_SHR,
    OC_M_SAR,

    /* SSE2 scalar & packed */
    OC_M_MOVSS,
    OC_M_MOVSD,
    OC_M_MOVDQU,
    OC_M_MOVUPD,
    OC_M_MOVD,
    OC_M_PSRLDQ,
    OC_M_ADDSS,
    OC_M_SUBSS,
    OC_M_MULSS,
    OC_M_DIVSS,
    OC_M_ADDSD,
    OC_M_SUBSD,
    OC_M_MULSD,
    OC_M_DIVSD,
    OC_M_ADDPS,
    OC_M_SUBPS,
    OC_M_MULPS,
    OC_M_ADDPD,
    OC_M_SUBPD,
    OC_M_MULPD,
    OC_M_PADDD,
    OC_M_PSUBD,
    OC_M_PXOR,
    OC_M_XORPS,
    OC_M_XORPD,
    OC_M_MOVHLPS,
    OC_M_UNPCKLPD,
    OC_M_UNPCKHPD,
    OC_M_UCOMISS,
    OC_M_UCOMISD,
    OC_M_CVTSS2SD,
    OC_M_CVTSD2SS,
    OC_M_CVTSI2SS,
    OC_M_CVTSI2SD,
    OC_M_CVTTSS2SI,
    OC_M_CVTTSD2SI,
    OC_M_PSHUFD,
    OC_M_SHUFPS
} OcMachOpcode;

typedef enum {
    OC_MOP_NONE = 0,
    OC_MOP_GPR,
    OC_MOP_XMM,
    OC_MOP_IMM,
    OC_MOP_MEM,
    OC_MOP_SYM
} OcMachOpKind;

typedef struct {
    OcMachOpKind kind;
    uint8_t reg;       /* 0..15 for GPR or XMM */
    uint8_t width;     /* 1, 2, 4, 8, 16; 0 for unsized memory (e.g. lea) */
    bool is_hex;       /* Formatting hint for hex immediates */

    /* Memory operand fields */
    bool rip_rel;
    bool has_base;
    bool has_index;
    uint8_t base_reg;
    uint8_t index_reg;
    uint8_t scale;     /* 1, 2, 4, 8 */
    int32_t disp;

    int64_t imm;
    uint32_t sym_id;   /* Index into OcMachModule.syms (OC_MOP_SYM or RIP-rel OC_MOP_MEM) */
} OcMachOp;

typedef struct {
    OcMachOpcode op;
    OcMachCC cc;
    uint8_t nops;
    bool removed;
    OcMachOp ops[3];

    uint32_t sym_id;
    uint32_t aux_u32;
    uint64_t aux_u64;
    const uint8_t *data_ptr;
    size_t data_len;
} OcMachInst;

typedef struct {
    OcArena arena;
    OcTargetKind target;

    OcMachInst *insts;
    size_t inst_count;
    size_t inst_cap;

    OcStr *syms;
    size_t sym_count;
    size_t sym_cap;
    OcHashIndex sym_index;
} OcMachModule;

/* --- Lifecycle & Symbol Interning --- */

void oc_mach_module_init(OcMachModule *m, OcTargetKind target);
void oc_mach_module_destroy(OcMachModule *m);

uint32_t oc_mach_intern_sym(OcMachModule *m, OcStr name);
uint32_t oc_mach_intern_sym_cstr(OcMachModule *m, const char *name);
uint32_t oc_mach_intern_sym_fmt(OcMachModule *m, const char *fmt, ...);
uint32_t oc_mach_intern_mangled_sym(OcMachModule *m, OcStr name);

/* --- Operand Constructors --- */

static inline OcMachOp oc_mop_gpr(OcX64Reg reg, uint8_t width) {
    OcMachOp op;
    op.kind = OC_MOP_GPR;
    op.reg = (uint8_t)reg;
    op.width = width;
    op.is_hex = false;
    op.rip_rel = false;
    op.has_base = false;
    op.has_index = false;
    op.base_reg = 0;
    op.index_reg = 0;
    op.scale = 1u;
    op.disp = 0;
    op.imm = 0;
    op.sym_id = OC_MACH_SYM_NONE;
    return op;
}

static inline OcMachOp oc_mop_r64(OcX64Reg reg) { return oc_mop_gpr(reg, 8u); }
static inline OcMachOp oc_mop_r32(OcX64Reg reg) { return oc_mop_gpr(reg, 4u); }
static inline OcMachOp oc_mop_r16(OcX64Reg reg) { return oc_mop_gpr(reg, 2u); }
static inline OcMachOp oc_mop_r8(OcX64Reg reg)  { return oc_mop_gpr(reg, 1u); }

static inline OcMachOp oc_mop_xmm(uint8_t xmm) {
    OcMachOp op;
    op.kind = OC_MOP_XMM;
    op.reg = xmm;
    op.width = 16u;
    op.is_hex = false;
    op.rip_rel = false;
    op.has_base = false;
    op.has_index = false;
    op.base_reg = 0;
    op.index_reg = 0;
    op.scale = 1u;
    op.disp = 0;
    op.imm = 0;
    op.sym_id = OC_MACH_SYM_NONE;
    return op;
}

static inline OcMachOp oc_mop_imm(int64_t imm) {
    OcMachOp op;
    op.kind = OC_MOP_IMM;
    op.reg = 0;
    op.width = 0;
    op.is_hex = false;
    op.rip_rel = false;
    op.has_base = false;
    op.has_index = false;
    op.base_reg = 0;
    op.index_reg = 0;
    op.scale = 1u;
    op.disp = 0;
    op.imm = imm;
    op.sym_id = OC_MACH_SYM_NONE;
    return op;
}

static inline OcMachOp oc_mop_imm_hex(uint64_t imm) {
    OcMachOp op = oc_mop_imm((int64_t)imm);
    op.is_hex = true;
    return op;
}

static inline OcMachOp oc_mop_sym(uint32_t sym_id) {
    OcMachOp op;
    op.kind = OC_MOP_SYM;
    op.reg = 0;
    op.width = 0;
    op.is_hex = false;
    op.rip_rel = false;
    op.has_base = false;
    op.has_index = false;
    op.base_reg = 0;
    op.index_reg = 0;
    op.scale = 1u;
    op.disp = 0;
    op.imm = 0;
    op.sym_id = sym_id;
    return op;
}

static inline OcMachOp oc_mop_mem(uint8_t width, OcX64Reg base, int32_t disp) {
    OcMachOp op;
    op.kind = OC_MOP_MEM;
    op.reg = 0;
    op.width = width;
    op.is_hex = false;
    op.rip_rel = false;
    op.has_base = true;
    op.has_index = false;
    op.base_reg = (uint8_t)base;
    op.index_reg = 0;
    op.scale = 1u;
    op.disp = disp;
    op.imm = 0;
    op.sym_id = OC_MACH_SYM_NONE;
    return op;
}

static inline OcMachOp oc_mop_mem_sib(uint8_t width, OcX64Reg base, OcX64Reg index,
                                      uint8_t scale, int32_t disp) {
    OcMachOp op = oc_mop_mem(width, base, disp);
    op.has_index = true;
    op.index_reg = (uint8_t)index;
    op.scale = scale;
    return op;
}

static inline OcMachOp oc_mop_mem_rip(uint8_t width, uint32_t sym_id, int32_t disp) {
    OcMachOp op;
    op.kind = OC_MOP_MEM;
    op.reg = 0;
    op.width = width;
    op.is_hex = false;
    op.rip_rel = true;
    op.has_base = false;
    op.has_index = false;
    op.base_reg = 0;
    op.index_reg = 0;
    op.scale = 1u;
    op.disp = disp;
    op.imm = 0;
    op.sym_id = sym_id;
    return op;
}

bool oc_mop_eq(const OcMachOp *a, const OcMachOp *b);

/* --- Instruction & Directive Emitters --- */

OcMachInst *oc_mach_push_raw(OcMachModule *m, OcMachOpcode op);
void oc_mach_emit0(OcMachModule *m, OcMachOpcode op);
void oc_mach_emit1(OcMachModule *m, OcMachOpcode op, OcMachOp a);
void oc_mach_emit2(OcMachModule *m, OcMachOpcode op, OcMachOp a, OcMachOp b);
void oc_mach_emit3(OcMachModule *m, OcMachOpcode op, OcMachOp a, OcMachOp b, OcMachOp c);
void oc_mach_emit_jcc(OcMachModule *m, OcMachCC cc, uint32_t sym_id);
void oc_mach_emit_setcc(OcMachModule *m, OcMachCC cc, OcMachOp dst);

void oc_mach_emit_section(OcMachModule *m, bool is_rodata);
/* Switches to the section named by a directive opcode (OC_M_SECTION_*) */
void oc_mach_emit_section_op(OcMachModule *m, OcMachOpcode section);
void oc_mach_emit_globl(OcMachModule *m, uint32_t sym_id);
void oc_mach_emit_extern(OcMachModule *m, uint32_t sym_id);
void oc_mach_emit_type_func(OcMachModule *m, uint32_t sym_id);
void oc_mach_emit_label(OcMachModule *m, uint32_t sym_id);
void oc_mach_emit_balign(OcMachModule *m, uint32_t align);
void oc_mach_emit_data_bytes(OcMachModule *m, const uint8_t *bytes, size_t len, bool null_term);
void oc_mach_emit_data_u32(OcMachModule *m, uint32_t val);
void oc_mach_emit_data_u64(OcMachModule *m, uint64_t val);
void oc_mach_emit_data_zero(OcMachModule *m, uint64_t count);
void oc_mach_emit_data_addr64(OcMachModule *m, uint32_t sym_id, int64_t addend);
void oc_mach_emit_debug_file(OcMachModule *m, uint32_t file_id, const char *path);
void oc_mach_emit_debug_loc(OcMachModule *m, uint32_t file_id, uint32_t line);

/* --- Formatting & Parsing (Intel-syntax x86-64 GNU assembly) --- */

/* Formats a complete assembly file (including `.intel_syntax noprefix` and `.note.GNU-stack`). */
void oc_x64_mach_format(const OcMachModule *m, OcStrBuf *out_asm);

/* Formats only the emitted items without adding file-level wrapper directives. */
void oc_x64_mach_format_body(const OcMachModule *m, OcStrBuf *out_asm);

/* Parses Intel-syntax x86-64 assembly text into a structured OcMachModule. */
bool oc_x64_mach_parse_asm(OcStr asm_text, OcTargetKind target,
                           OcMachModule *out_m, OcDiagEngine *diag);

#endif /* OC_BACKEND_X64_MACH_H */
