#include "backend/target.h"

#include <string.h>

static const OcTargetInfo WIN64_INFO = {
    .kind = OC_TARGET_WIN64,
    .name = "win64",
    .exe_ext = ".exe",
    .rodata_section = ".section .rdata,\"dr\"",
    .arg_gprs = { OC_REG_RCX, OC_REG_RDX, OC_REG_R8, OC_REG_R9, OC_REG_NONE, OC_REG_NONE },
    .arg_gpr_count = 4u,
    .arg_xmm_count = 4u,
    .shadow_space = 32u,
    .caller_alloc_regs = { OC_REG_RCX, OC_REG_RDX, OC_REG_R8, OC_REG_R9 },
    .caller_alloc_count = 4u,
    .callee_alloc_regs = { OC_REG_RBX, OC_REG_R12, OC_REG_R13, OC_REG_R14,
                           OC_REG_R15, OC_REG_RSI, OC_REG_RDI },
    .callee_alloc_count = 7u,
    .is_callee_saved = {
        [OC_REG_RBX] = true,
        [OC_REG_RBP] = true,
        [OC_REG_RSI] = true,
        [OC_REG_RDI] = true,
        [OC_REG_R12] = true,
        [OC_REG_R13] = true,
        [OC_REG_R14] = true,
        [OC_REG_R15] = true
    },
    .emit_gnu_stack_note = false
};

static const OcTargetInfo SYSV_INFO = {
    .kind = OC_TARGET_SYSV,
    .name = "sysv",
    .exe_ext = "",
    .rodata_section = ".section .rodata",
    .arg_gprs = { OC_REG_RDI, OC_REG_RSI, OC_REG_RDX, OC_REG_RCX, OC_REG_R8, OC_REG_R9 },
    .arg_gpr_count = 6u,
    .arg_xmm_count = 8u,
    .shadow_space = 0u,
    .caller_alloc_regs = { OC_REG_RCX, OC_REG_RDX, OC_REG_RSI, OC_REG_RDI, OC_REG_R8, OC_REG_R9 },
    .caller_alloc_count = 6u,
    .callee_alloc_regs = { OC_REG_RBX, OC_REG_R12, OC_REG_R13, OC_REG_R14, OC_REG_R15 },
    .callee_alloc_count = 5u,
    .is_callee_saved = {
        [OC_REG_RBX] = true,
        [OC_REG_RBP] = true,
        [OC_REG_R12] = true,
        [OC_REG_R13] = true,
        [OC_REG_R14] = true,
        [OC_REG_R15] = true
    },
    .emit_gnu_stack_note = true
};

OcTargetKind oc_target_host_default(void) {
#if defined(_WIN32)
    return OC_TARGET_WIN64;
#else
    return OC_TARGET_SYSV;
#endif
}

bool oc_target_parse(const char *name, OcTargetKind *out_kind) {
    if (name == NULL || out_kind == NULL) return false;
    if (strcmp(name, "win64") == 0 || strcmp(name, "windows") == 0 ||
        strcmp(name, "x86_64-windows") == 0) {
        *out_kind = OC_TARGET_WIN64;
        return true;
    }
    if (strcmp(name, "sysv") == 0 || strcmp(name, "linux") == 0 ||
        strcmp(name, "x86_64-linux") == 0) {
        *out_kind = OC_TARGET_SYSV;
        return true;
    }
    return false;
}

const OcTargetInfo *oc_target_info(OcTargetKind kind) {
    return kind == OC_TARGET_WIN64 ? &WIN64_INFO : &SYSV_INFO;
}

const char *oc_x64_reg_name(OcX64Reg reg, uint32_t bytes) {
    static const char *const R64[OC_REG_COUNT] = {
        "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
        "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"
    };
    static const char *const R32[OC_REG_COUNT] = {
        "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi",
        "r8d", "r9d", "r10d","r11d","r12d","r13d","r14d","r15d"
    };
    static const char *const R16[OC_REG_COUNT] = {
        "ax",  "cx",  "dx",  "bx",  "sp",  "bp",  "si",  "di",
        "r8w", "r9w", "r10w","r11w","r12w","r13w","r14w","r15w"
    };
    static const char *const R8[OC_REG_COUNT] = {
        "al",  "cl",  "dl",  "bl",  "spl", "bpl", "sil", "dil",
        "r8b", "r9b", "r10b","r11b","r12b","r13b","r14b","r15b"
    };

    OC_ASSERT((int)reg >= 0 && reg < OC_REG_COUNT);
    switch (bytes) {
        case 1u: return R8[reg];
        case 2u: return R16[reg];
        case 4u: return R32[reg];
        default: return R64[reg];
    }
}

OcValClass oc_type_val_class(const OcType *t) {
    if (t == NULL) return OC_VCLASS_VOID;
    switch (t->kind) {
        case OC_TY_VOID:
        case OC_TY_NORETURN:
            return OC_VCLASS_VOID;

        case OC_TY_BOOL:
        case OC_TY_I8:
        case OC_TY_I16:
        case OC_TY_I32:
        case OC_TY_I64:
        case OC_TY_ISIZE:
        case OC_TY_U8:
        case OC_TY_U16:
        case OC_TY_U32:
        case OC_TY_U64:
        case OC_TY_USIZE:
        case OC_TY_PTR:
        case OC_TY_MANY_PTR:
        case OC_TY_FN:
        case OC_TY_ERROR_SET:
        case OC_TY_ANY_ERROR:
            return OC_VCLASS_INT;

        case OC_TY_F32:
        case OC_TY_F64:
            return OC_VCLASS_FLOAT;

        case OC_TY_OPTIONAL: {
            const OcType *inner = t->as.optional.inner;
            if (inner != NULL &&
                (inner->kind == OC_TY_PTR || inner->kind == OC_TY_MANY_PTR)) {
                return OC_VCLASS_INT; /* Null-pointer optimization: single 64-bit pointer */
            }
            if (inner != NULL && oc_type_storage_size(inner) > 8u) {
                return OC_VCLASS_AGGREGATE;
            }
            return OC_VCLASS_PAIR;
        }

        case OC_TY_SLICE:
        case OC_TY_STR:
        case OC_TY_DYN_PTR:
            return OC_VCLASS_PAIR;

        case OC_TY_ERROR_UNION: {
            const OcType *ok = t->as.error_union.ok_type;
            if (ok != NULL && oc_type_storage_size(ok) > 8u) {
                return OC_VCLASS_AGGREGATE;
            }
            return OC_VCLASS_PAIR;
        }

        case OC_TY_ENUM:
            return t->as.enum_info->has_payloads ? OC_VCLASS_AGGREGATE : OC_VCLASS_INT;

        case OC_TY_STRUCT:
        case OC_TY_ARRAY:
            return OC_VCLASS_AGGREGATE;

        default:
            return OC_VCLASS_INT;
    }
}

uint32_t oc_type_scalar_bytes(const OcType *t) {
    if (t == NULL) return 8u;
    switch (t->kind) {
        case OC_TY_BOOL:
        case OC_TY_I8:
        case OC_TY_U8:
            return 1u;
        case OC_TY_I16:
        case OC_TY_U16:
            return 2u;
        case OC_TY_I32:
        case OC_TY_U32:
        case OC_TY_F32:
        case OC_TY_ERROR_SET:
        case OC_TY_ANY_ERROR:
            return 4u;
        case OC_TY_ENUM:
            return t->as.enum_info->tag_size != 0u ? t->as.enum_info->tag_size : 4u;
        default:
            return 8u;
    }
}

uint64_t oc_type_storage_size(const OcType *t) {
    if (t == NULL) return 0u;
    OcValClass vc = oc_type_val_class(t);
    if (vc == OC_VCLASS_VOID) return 0u;
    if (vc == OC_VCLASS_INT || vc == OC_VCLASS_FLOAT) return 8u;
    if (vc == OC_VCLASS_PAIR) return 16u;

    if (t->kind == OC_TY_OPTIONAL) {
        uint64_t isz = oc_type_storage_size(t->as.optional.inner);
        if (isz < 8u) isz = 8u;
        return isz + 8u;
    }

    if (t->kind == OC_TY_ERROR_UNION) {
        uint64_t osz = oc_type_storage_size(t->as.error_union.ok_type);
        if (osz < 8u) osz = 8u;
        return osz + 8u;
    }

    if (t->kind == OC_TY_ENUM && t->as.enum_info->has_payloads) {
        uint64_t max_bytes = 8u;
        for (size_t i = 0; i < t->as.enum_info->variant_count; i++) {
            uint64_t v_bytes = 0u;
            for (size_t j = 0; j < t->as.enum_info->variants[i].payload_count; j++) {
                uint64_t ps = oc_type_storage_size(t->as.enum_info->variants[i].payload_types[j]);
                v_bytes += (ps < 8u ? 8u : ps);
            }
            if (v_bytes > max_bytes) max_bytes = v_bytes;
        }
        return 8u + max_bytes;
    }

    uint64_t sz = 0, al = 1;
    if (oc_type_layout((OcType *)t, &sz, &al)) {
        return sz < 8u ? 8u : ((sz + 7u) & ~UINT64_C(7));
    }
    return 16u;
}
