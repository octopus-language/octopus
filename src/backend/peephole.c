#include "backend/peephole.h"

#include <string.h>

/* True when an operand is a full 64-bit location (64-bit GPR or `qword ptr` memory).
 * Moves between narrower locations are never no-ops on x86-64: a 32-bit register
 * write zero-extends into the upper half, so `mov ecx, ecx` must be kept. */
static bool is_full_width_op(const OcMachOp *op) {
    if (op->kind == OC_MOP_GPR) return op->width == 8u;
    if (op->kind == OC_MOP_MEM) return op->width == 8u;
    return false;
}

static bool inst_reads_flags(const OcMachInst *inst) {
    return inst->op == OC_M_JCC || inst->op == OC_M_SETCC;
}

static bool inst_writes_flags_only(const OcMachInst *inst) {
    switch (inst->op) {
        case OC_M_CMP:
        case OC_M_TEST:
        case OC_M_ADD:
        case OC_M_SUB:
        case OC_M_AND:
        case OC_M_OR:
        case OC_M_XOR:
        case OC_M_NEG:
        case OC_M_IMUL:
        case OC_M_SHL:
        case OC_M_SHR:
        case OC_M_SAR:
        case OC_M_UCOMISD:
        case OC_M_UCOMISS:
            return true;
        default:
            return false;
    }
}

static bool inst_preserves_flags(const OcMachInst *inst) {
    switch (inst->op) {
        case OC_M_MOV:
        case OC_M_MOVABS:
        case OC_M_MOVSX:
        case OC_M_MOVZX:
        case OC_M_MOVSXD:
        case OC_M_LEA:
        case OC_M_PUSH:
        case OC_M_POP:
        case OC_M_NOP:
        case OC_M_DEBUG_LOC:
        case OC_M_MOVSS:
        case OC_M_MOVSD:
        case OC_M_MOVDQU:
        case OC_M_MOVUPD:
        case OC_M_MOVD:
            return true;
        default:
            return false;
    }
}

static size_t next_live_inst(const OcMachModule *m, size_t start) {
    for (size_t i = start; i < m->inst_count; i++) {
        if (m->insts[i].removed) continue;
        return i;
    }
    return SIZE_MAX;
}

size_t oc_x64_peephole_optimize_mach(OcMachModule *m) {
    if (m == NULL || m->inst_count == 0u) return 0u;

    size_t edits = 0;

    for (size_t i = 0; i < m->inst_count; i++) {
        OcMachInst *inst = &m->insts[i];
        if (inst->removed) continue;

        /* Rules 1-3: `mov dst, src` */
        if (inst->op == OC_M_MOV && inst->nops == 2u) {
            OcMachOp dst = inst->ops[0];
            OcMachOp src = inst->ops[1];

            /* Rule 1: Redundant 64-bit self-move `mov X, X` */
            if (oc_mop_eq(&dst, &src) && is_full_width_op(&dst)) {
                inst->removed = true;
                edits++;
                continue;
            }

            /* Rule 2: `mov reg64, 0` -> `xor reg32, reg32` when flags are provably dead */
            if (dst.kind == OC_MOP_GPR && dst.width == 8u &&
                dst.reg != (uint8_t)OC_REG_RSP && dst.reg != (uint8_t)OC_REG_RBP &&
                src.kind == OC_MOP_IMM && src.imm == 0) {
                bool flag_sensitive = true;
                for (size_t k = next_live_inst(m, i + 1u); k != SIZE_MAX;
                     k = next_live_inst(m, k + 1u)) {
                    const OcMachInst *ni = &m->insts[k];
                    if (inst_reads_flags(ni)) break;
                    if (inst_writes_flags_only(ni) || ni->op == OC_M_CALL || ni->op == OC_M_RET) {
                        flag_sensitive = false;
                        break;
                    }
                    if (!inst_preserves_flags(ni)) break;
                }
                if (!flag_sensitive) {
                    OcMachOp r32 = oc_mop_r32((OcX64Reg)dst.reg);
                    inst->op = OC_M_XOR;
                    inst->ops[0] = r32;
                    inst->ops[1] = r32;
                    edits++;
                    continue;
                }
            }

            /* Rule 3: `mov A, B` immediately followed by `mov B, A` (full 64-bit operands) */
            size_t nxt_idx = next_live_inst(m, i + 1u);
            if (nxt_idx != SIZE_MAX) {
                OcMachInst *nxt = &m->insts[nxt_idx];
                if (nxt->op == OC_M_MOV && nxt->nops == 2u &&
                    oc_mop_eq(&nxt->ops[0], &src) && oc_mop_eq(&nxt->ops[1], &dst) &&
                    is_full_width_op(&dst) && is_full_width_op(&src)) {
                    nxt->removed = true;
                    edits++;
                }
            }
            continue;
        }

        /* Rule 4: Fallthrough jump `jmp L` directly followed by `L:` */
        if (inst->op == OC_M_JMP && inst->nops == 1u && inst->ops[0].kind == OC_MOP_SYM) {
            size_t nxt_idx = next_live_inst(m, i + 1u);
            if (nxt_idx != SIZE_MAX) {
                const OcMachInst *nxt = &m->insts[nxt_idx];
                if (nxt->op == OC_M_LABEL && nxt->sym_id == inst->ops[0].sym_id) {
                    inst->removed = true;
                    edits++;
                }
            }
        }
    }

    return edits;
}

size_t oc_x64_peephole_optimize(OcStrBuf *asm_buf) {
    if (asm_buf == NULL || asm_buf->len == 0u) return 0u;

    const char *cstr = oc_strbuf_cstr(asm_buf);
    bool has_intel_hdr = (strstr(cstr, ".intel_syntax") != NULL);
    bool has_gnu_stack = (strstr(cstr, ".note.GNU-stack") != NULL);
    OcTargetKind target = has_gnu_stack ? OC_TARGET_SYSV : OC_TARGET_WIN64;

    OcMachModule m;
    if (!oc_x64_mach_parse_asm(oc_strbuf_as_str(asm_buf), target, &m, NULL)) {
        oc_mach_module_destroy(&m);
        return 0u;
    }

    size_t edits = oc_x64_peephole_optimize_mach(&m);
    if (edits > 0u) {
        OcStrBuf rebuilt;
        oc_strbuf_init(&rebuilt);
        if (has_intel_hdr) {
            oc_x64_mach_format(&m, &rebuilt);
        } else {
            oc_x64_mach_format_body(&m, &rebuilt);
        }
        oc_strbuf_free(asm_buf);
        *asm_buf = rebuilt;
    }

    oc_mach_module_destroy(&m);
    return edits;
}
