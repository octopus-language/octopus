#ifndef OC_BACKEND_TARGET_H
#define OC_BACKEND_TARGET_H

#include "common/common.h"
#include "sema/type.h"

typedef enum {
    OC_TARGET_WIN64 = 0, /* Windows x64 PE/COFF ABI */
    OC_TARGET_SYSV       /* System V AMD64 ELF ABI (Linux/Unix) */
} OcTargetKind;

typedef enum {
    OC_REG_RAX = 0,
    OC_REG_RCX,
    OC_REG_RDX,
    OC_REG_RBX,
    OC_REG_RSP,
    OC_REG_RBP,
    OC_REG_RSI,
    OC_REG_RDI,
    OC_REG_R8,
    OC_REG_R9,
    OC_REG_R10,
    OC_REG_R11,
    OC_REG_R12,
    OC_REG_R13,
    OC_REG_R14,
    OC_REG_R15,
    OC_REG_COUNT,
    OC_REG_NONE = 255
} OcX64Reg;

typedef enum {
    OC_VCLASS_VOID = 0,
    OC_VCLASS_INT,       /* <= 8-byte integer, bool, ptr, ?*T, fieldless enum, error set, fn */
    OC_VCLASS_FLOAT,     /* f32 or f64 */
    OC_VCLASS_PAIR,      /* 2x64-bit register pair / 16-byte stack home (slice, str, ?T, T!E) */
    OC_VCLASS_AGGREGATE  /* Struct/array/tagged-enum kept in stack home slot */
} OcValClass;

typedef struct {
    OcTargetKind kind;
    const char *name;
    const char *exe_ext;
    const char *rodata_section;

    /* Calling convention */
    OcX64Reg arg_gprs[6];
    size_t arg_gpr_count;
    size_t arg_xmm_count;
    uint32_t shadow_space; /* 32 bytes on Win64, 0 on SysV */

    /* Allocatable GPRs (excluding rsp, rbp, rax, r10, r11 scratch) */
    OcX64Reg caller_alloc_regs[8];
    size_t caller_alloc_count;
    OcX64Reg callee_alloc_regs[8];
    size_t callee_alloc_count;

    bool is_callee_saved[OC_REG_COUNT];
    bool emit_gnu_stack_note;
} OcTargetInfo;

OcTargetKind oc_target_host_default(void);
bool oc_target_parse(const char *name, OcTargetKind *out_kind);
const OcTargetInfo *oc_target_info(OcTargetKind kind);

/* Register name for width in bytes (1, 2, 4, or 8). */
const char *oc_x64_reg_name(OcX64Reg reg, uint32_t bytes);

/* Classifies an OcType for x86-64 lowering & register allocation. */
OcValClass oc_type_val_class(const OcType *t);
uint32_t oc_type_scalar_bytes(const OcType *t);
uint64_t oc_type_storage_size(const OcType *t);

#endif /* OC_BACKEND_TARGET_H */
