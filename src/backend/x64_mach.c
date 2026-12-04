#include "backend/x64_mach.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Lifecycle & O(1) Symbol Interning
 * ========================================================================= */

void oc_mach_module_init(OcMachModule *m, OcTargetKind target) {
    OC_ASSERT(m != NULL);
    memset(m, 0, sizeof(*m));
    oc_arena_init(&m->arena, 16384u);
    m->target = target;
    oc_hash_index_init(&m->sym_index);
}

void oc_mach_module_destroy(OcMachModule *m) {
    if (m == NULL) return;
    free(m->insts);
    free(m->syms);
    oc_hash_index_free(&m->sym_index);
    oc_arena_destroy(&m->arena);
    memset(m, 0, sizeof(*m));
}

uint32_t oc_mach_intern_sym(OcMachModule *m, OcStr name) {
    OC_ASSERT(m != NULL);
    uint64_t h = oc_str_hash(name);
    if (m->sym_index.cap > 0u) {
        size_t mask = m->sym_index.cap - 1u;
        for (size_t pos = (size_t)(h & (uint64_t)mask); ; pos = (pos + 1u) & mask) {
            OcHashIndexSlot sl = m->sym_index.slots[pos];
            if (sl.index_plus_1 == 0u) break;
            if (sl.hash == h && oc_str_eq(m->syms[sl.index_plus_1 - 1u], name)) {
                return (uint32_t)(sl.index_plus_1 - 1u);
            }
        }
    }

    if (m->sym_count >= m->sym_cap) {
        size_t nc = m->sym_cap == 0u ? 64u : m->sym_cap * 2u;
        OcStr *next = (OcStr *)realloc(m->syms, nc * sizeof(OcStr));
        OC_ASSERT(next != NULL);
        m->syms = next;
        m->sym_cap = nc;
    }

    char *copy = oc_arena_strdup_n(&m->arena, name.data != NULL ? name.data : "", name.len);
    OC_ASSERT(copy != NULL);
    size_t id = m->sym_count++;
    m->syms[id] = oc_str_from_parts(copy, name.len);
    oc_hash_index_insert(&m->sym_index, h, id);
    return (uint32_t)id;
}

uint32_t oc_mach_intern_sym_cstr(OcMachModule *m, const char *name) {
    return oc_mach_intern_sym(m, oc_str_from_cstr(name));
}

uint32_t oc_mach_intern_sym_fmt(OcMachModule *m, const char *fmt, ...) {
    char stack_buf[128];
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(stack_buf, sizeof(stack_buf), fmt, ap);
    va_end(ap);

    if (n >= 0 && (size_t)n < sizeof(stack_buf)) {
        va_end(ap2);
        return oc_mach_intern_sym(m, oc_str_from_parts(stack_buf, (size_t)n));
    }

    size_t need = n > 0 ? (size_t)n + 1u : 256u;
    char *heap_buf = (char *)malloc(need);
    OC_ASSERT(heap_buf != NULL);
    int n2 = vsnprintf(heap_buf, need, fmt, ap2);
    va_end(ap2);
    uint32_t id = oc_mach_intern_sym(m, oc_str_from_parts(heap_buf, n2 > 0 ? (size_t)n2 : 0u));
    free(heap_buf);
    return id;
}

uint32_t oc_mach_intern_mangled_sym(OcMachModule *m, OcStr name) {
    OcStrBuf buf;
    oc_strbuf_init(&buf);
    for (size_t i = 0; i < name.len; i++) {
        char c = name.data[i];
        if (c == '.') {
            oc_strbuf_push_cstr(&buf, "__");
        } else {
            oc_strbuf_push_char(&buf, c);
        }
    }
    uint32_t id = oc_mach_intern_sym(m, oc_strbuf_as_str(&buf));
    oc_strbuf_free(&buf);
    return id;
}

/* =========================================================================
 * Operand Equality & Instruction Builders
 * ========================================================================= */

bool oc_mop_eq(const OcMachOp *a, const OcMachOp *b) {
    if (a->kind != b->kind) return false;
    switch (a->kind) {
        case OC_MOP_NONE:
            return true;
        case OC_MOP_GPR:
            return a->reg == b->reg && a->width == b->width;
        case OC_MOP_XMM:
            return a->reg == b->reg;
        case OC_MOP_IMM:
            return a->imm == b->imm;
        case OC_MOP_SYM:
            return a->sym_id == b->sym_id;
        case OC_MOP_MEM:
            return a->width == b->width &&
                   a->rip_rel == b->rip_rel &&
                   a->has_base == b->has_base &&
                   (!a->has_base || a->base_reg == b->base_reg) &&
                   a->has_index == b->has_index &&
                   (!a->has_index || (a->index_reg == b->index_reg && a->scale == b->scale)) &&
                   a->disp == b->disp &&
                   a->sym_id == b->sym_id;
    }
    return false;
}

OcMachInst *oc_mach_push_raw(OcMachModule *m, OcMachOpcode op) {
    OC_ASSERT(m != NULL);
    if (m->inst_count >= m->inst_cap) {
        size_t nc = m->inst_cap == 0u ? 256u : m->inst_cap * 2u;
        OcMachInst *next = (OcMachInst *)realloc(m->insts, nc * sizeof(OcMachInst));
        OC_ASSERT(next != NULL);
        m->insts = next;
        m->inst_cap = nc;
    }
    OcMachInst *inst = &m->insts[m->inst_count++];
    memset(inst, 0, sizeof(*inst));
    inst->op = op;
    inst->sym_id = OC_MACH_SYM_NONE;
    return inst;
}

void oc_mach_emit0(OcMachModule *m, OcMachOpcode op) {
    (void)oc_mach_push_raw(m, op);
}

void oc_mach_emit1(OcMachModule *m, OcMachOpcode op, OcMachOp a) {
    OcMachInst *inst = oc_mach_push_raw(m, op);
    inst->nops = 1u;
    inst->ops[0] = a;
}

void oc_mach_emit2(OcMachModule *m, OcMachOpcode op, OcMachOp a, OcMachOp b) {
    OcMachInst *inst = oc_mach_push_raw(m, op);
    inst->nops = 2u;
    inst->ops[0] = a;
    inst->ops[1] = b;
}

void oc_mach_emit3(OcMachModule *m, OcMachOpcode op, OcMachOp a, OcMachOp b, OcMachOp c) {
    OcMachInst *inst = oc_mach_push_raw(m, op);
    inst->nops = 3u;
    inst->ops[0] = a;
    inst->ops[1] = b;
    inst->ops[2] = c;
}

void oc_mach_emit_jcc(OcMachModule *m, OcMachCC cc, uint32_t sym_id) {
    OcMachInst *inst = oc_mach_push_raw(m, OC_M_JCC);
    inst->cc = cc;
    inst->nops = 1u;
    inst->ops[0] = oc_mop_sym(sym_id);
}

void oc_mach_emit_setcc(OcMachModule *m, OcMachCC cc, OcMachOp dst) {
    OcMachInst *inst = oc_mach_push_raw(m, OC_M_SETCC);
    inst->cc = cc;
    inst->nops = 1u;
    inst->ops[0] = dst;
}

void oc_mach_emit_section(OcMachModule *m, bool is_rodata) {
    (void)oc_mach_push_raw(m, is_rodata ? OC_M_SECTION_RODATA : OC_M_SECTION_TEXT);
}

void oc_mach_emit_section_op(OcMachModule *m, OcMachOpcode section) {
    OC_ASSERT(section == OC_M_SECTION_TEXT || section == OC_M_SECTION_RODATA ||
              section == OC_M_SECTION_DATA || section == OC_M_SECTION_RELRO ||
              section == OC_M_SECTION_BSS);
    (void)oc_mach_push_raw(m, section);
}

void oc_mach_emit_globl(OcMachModule *m, uint32_t sym_id) {
    OcMachInst *inst = oc_mach_push_raw(m, OC_M_GLOBL);
    inst->sym_id = sym_id;
}

void oc_mach_emit_extern(OcMachModule *m, uint32_t sym_id) {
    OcMachInst *inst = oc_mach_push_raw(m, OC_M_EXTERN);
    inst->sym_id = sym_id;
}

void oc_mach_emit_type_func(OcMachModule *m, uint32_t sym_id) {
    OcMachInst *inst = oc_mach_push_raw(m, OC_M_TYPE_FUNC);
    inst->sym_id = sym_id;
}

void oc_mach_emit_label(OcMachModule *m, uint32_t sym_id) {
    OcMachInst *inst = oc_mach_push_raw(m, OC_M_LABEL);
    inst->sym_id = sym_id;
}

void oc_mach_emit_balign(OcMachModule *m, uint32_t align) {
    OcMachInst *inst = oc_mach_push_raw(m, OC_M_BALIGN);
    inst->aux_u32 = align;
}

void oc_mach_emit_data_bytes(OcMachModule *m, const uint8_t *bytes, size_t len, bool null_term) {
    size_t total = len + (null_term ? 1u : 0u);
    uint8_t *copy = NULL;
    if (total > 0u) {
        copy = (uint8_t *)oc_arena_alloc(&m->arena, total);
        OC_ASSERT(copy != NULL);
        if (len > 0u) memcpy(copy, bytes, len);
        if (null_term) copy[len] = 0u;
    }
    OcMachInst *inst = oc_mach_push_raw(m, OC_M_DATA_BYTES);
    inst->data_ptr = copy;
    inst->data_len = total;
}

void oc_mach_emit_data_u32(OcMachModule *m, uint32_t val) {
    OcMachInst *inst = oc_mach_push_raw(m, OC_M_DATA_U32);
    inst->aux_u32 = val;
}

void oc_mach_emit_data_u64(OcMachModule *m, uint64_t val) {
    OcMachInst *inst = oc_mach_push_raw(m, OC_M_DATA_U64);
    inst->aux_u64 = val;
}

void oc_mach_emit_data_zero(OcMachModule *m, uint64_t count) {
    OcMachInst *inst = oc_mach_push_raw(m, OC_M_DATA_ZERO);
    inst->aux_u64 = count;
}

void oc_mach_emit_data_addr64(OcMachModule *m, uint32_t sym_id, int64_t addend) {
    OcMachInst *inst = oc_mach_push_raw(m, OC_M_DATA_ADDR64);
    inst->sym_id = sym_id;
    inst->aux_u64 = (uint64_t)addend;
}

void oc_mach_emit_debug_file(OcMachModule *m, uint32_t file_id, const char *path) {
    size_t len = path != NULL ? strlen(path) : 0u;
    char *copy = oc_arena_strdup_n(&m->arena, path != NULL ? path : "", len);
    OC_ASSERT(copy != NULL);
    OcMachInst *inst = oc_mach_push_raw(m, OC_M_DEBUG_FILE);
    inst->aux_u32 = file_id;
    inst->data_ptr = (const uint8_t *)copy;
    inst->data_len = len;
}

void oc_mach_emit_debug_loc(OcMachModule *m, uint32_t file_id, uint32_t line) {
    OcMachInst *inst = oc_mach_push_raw(m, OC_M_DEBUG_LOC);
    inst->aux_u32 = file_id;
    inst->aux_u64 = (uint64_t)line;
}

/* =========================================================================
 * Intel-Syntax Formatter (OcMachModule -> GNU Intel Assembly Text)
 * ========================================================================= */

static const char *cc_suffix(OcMachCC cc) {
    switch (cc) {
        case OC_CC_E:  return "e";
        case OC_CC_NE: return "ne";
        case OC_CC_B:  return "b";
        case OC_CC_AE: return "ae";
        case OC_CC_BE: return "be";
        case OC_CC_A:  return "a";
        case OC_CC_L:  return "l";
        case OC_CC_GE: return "ge";
        case OC_CC_LE: return "le";
        case OC_CC_G:  return "g";
        case OC_CC_O:  return "o";
        case OC_CC_NO: return "no";
        case OC_CC_S:  return "s";
        case OC_CC_NS: return "ns";
        case OC_CC_P:  return "p";
        case OC_CC_NP: return "np";
    }
    return "e";
}

static const char *opcode_mnemonic(OcMachOpcode op) {
    switch (op) {
        case OC_M_RET:      return "ret";
        case OC_M_UD2:      return "ud2";
        case OC_M_CDQ:      return "cdq";
        case OC_M_CQO:      return "cqo";
        case OC_M_NOP:      return "nop";
        case OC_M_PUSH:     return "push";
        case OC_M_POP:      return "pop";
        case OC_M_CALL:     return "call";
        case OC_M_JMP:      return "jmp";
        case OC_M_MOV:      return "mov";
        case OC_M_MOVABS:   return "movabs";
        case OC_M_MOVSX:    return "movsx";
        case OC_M_MOVZX:    return "movzx";
        case OC_M_MOVSXD:   return "movsxd";
        case OC_M_LEA:      return "lea";
        case OC_M_ADD:      return "add";
        case OC_M_OR:       return "or";
        case OC_M_AND:      return "and";
        case OC_M_SUB:      return "sub";
        case OC_M_XOR:      return "xor";
        case OC_M_CMP:      return "cmp";
        case OC_M_TEST:     return "test";
        case OC_M_IMUL:     return "imul";
        case OC_M_MUL:      return "mul";
        case OC_M_IDIV:     return "idiv";
        case OC_M_DIV:      return "div";
        case OC_M_NEG:      return "neg";
        case OC_M_NOT:      return "not";
        case OC_M_SHL:      return "shl";
        case OC_M_SHR:      return "shr";
        case OC_M_SAR:      return "sar";
        case OC_M_MOVSS:    return "movss";
        case OC_M_MOVSD:    return "movsd";
        case OC_M_MOVDQU:   return "movdqu";
        case OC_M_MOVUPD:   return "movupd";
        case OC_M_MOVD:     return "movd";
        case OC_M_PSRLDQ:   return "psrldq";
        case OC_M_ADDSS:    return "addss";
        case OC_M_SUBSS:    return "subss";
        case OC_M_MULSS:    return "mulss";
        case OC_M_DIVSS:    return "divss";
        case OC_M_ADDSD:    return "addsd";
        case OC_M_SUBSD:    return "subsd";
        case OC_M_MULSD:    return "mulsd";
        case OC_M_DIVSD:    return "divsd";
        case OC_M_ADDPS:    return "addps";
        case OC_M_SUBPS:    return "subps";
        case OC_M_MULPS:    return "mulps";
        case OC_M_ADDPD:    return "addpd";
        case OC_M_SUBPD:    return "subpd";
        case OC_M_MULPD:    return "mulpd";
        case OC_M_PADDD:    return "paddd";
        case OC_M_PSUBD:    return "psubd";
        case OC_M_PXOR:     return "pxor";
        case OC_M_XORPS:    return "xorps";
        case OC_M_XORPD:    return "xorpd";
        case OC_M_MOVHLPS:  return "movhlps";
        case OC_M_UNPCKLPD: return "unpcklpd";
        case OC_M_UNPCKHPD: return "unpckhpd";
        case OC_M_UCOMISS:  return "ucomiss";
        case OC_M_UCOMISD:  return "ucomisd";
        case OC_M_CVTSS2SD: return "cvtss2sd";
        case OC_M_CVTSD2SS: return "cvtsd2ss";
        case OC_M_CVTSI2SS: return "cvtsi2ss";
        case OC_M_CVTSI2SD: return "cvtsi2sd";
        case OC_M_CVTTSS2SI:return "cvttss2si";
        case OC_M_CVTTSD2SI:return "cvttsd2si";
        case OC_M_PSHUFD:   return "pshufd";
        case OC_M_SHUFPS:   return "shufps";
        default:            return "";
    }
}

static void format_operand(const OcMachModule *m, const OcMachOp *op, OcStrBuf *out) {
    switch (op->kind) {
        case OC_MOP_NONE:
            break;
        case OC_MOP_GPR:
            oc_strbuf_push_cstr(out, oc_x64_reg_name((OcX64Reg)op->reg, op->width));
            break;
        case OC_MOP_XMM:
            oc_strbuf_push_fmt(out, "xmm%u", (unsigned)op->reg);
            break;
        case OC_MOP_IMM:
            if (op->is_hex) {
                oc_strbuf_push_fmt(out, "0x%" PRIx64, (uint64_t)op->imm);
            } else {
                oc_strbuf_push_fmt(out, "%" PRId64, op->imm);
            }
            break;
        case OC_MOP_SYM:
            if (op->sym_id < m->sym_count) {
                oc_strbuf_push_str(out, m->syms[op->sym_id]);
            }
            break;
        case OC_MOP_MEM: {
            switch (op->width) {
                case 1u:  oc_strbuf_push_cstr(out, "byte ptr "); break;
                case 2u:  oc_strbuf_push_cstr(out, "word ptr "); break;
                case 4u:  oc_strbuf_push_cstr(out, "dword ptr "); break;
                case 8u:  oc_strbuf_push_cstr(out, "qword ptr "); break;
                case 16u: oc_strbuf_push_cstr(out, "xmmword ptr "); break;
                default:  break;
            }
            oc_strbuf_push_char(out, '[');
            bool any = false;
            if (op->rip_rel) {
                oc_strbuf_push_cstr(out, "rip");
                any = true;
                if (op->sym_id < m->sym_count) {
                    oc_strbuf_push_cstr(out, " + ");
                    oc_strbuf_push_str(out, m->syms[op->sym_id]);
                }
            }
            if (op->has_base) {
                if (any) oc_strbuf_push_cstr(out, " + ");
                oc_strbuf_push_cstr(out, oc_x64_reg_name((OcX64Reg)op->base_reg, 8u));
                any = true;
            }
            if (op->has_index) {
                if (any) oc_strbuf_push_cstr(out, " + ");
                oc_strbuf_push_cstr(out, oc_x64_reg_name((OcX64Reg)op->index_reg, 8u));
                if (op->scale > 1u) {
                    oc_strbuf_push_fmt(out, "*%u", (unsigned)op->scale);
                }
                any = true;
            }
            if (op->disp != 0 || !any) {
                if (!any) {
                    oc_strbuf_push_fmt(out, "%" PRId32, op->disp);
                } else if (op->disp > 0) {
                    oc_strbuf_push_fmt(out, " + %" PRId32, op->disp);
                } else {
                    uint32_t mag = (uint32_t)(-(int64_t)op->disp);
                    oc_strbuf_push_fmt(out, " - %" PRIu32, mag);
                }
            }
            oc_strbuf_push_char(out, ']');
            break;
        }
    }
}

void oc_x64_mach_format_body(const OcMachModule *m, OcStrBuf *out) {
    OC_ASSERT(m != NULL && out != NULL);
    const OcTargetInfo *t = oc_target_info(m->target);

    for (size_t i = 0; i < m->inst_count; i++) {
        const OcMachInst *inst = &m->insts[i];
        if (inst->removed) continue;

        switch (inst->op) {
            case OC_M_SECTION_TEXT:
                oc_strbuf_push_cstr(out, ".text\n");
                break;
            case OC_M_SECTION_RODATA:
                oc_strbuf_push_fmt(out, "%s\n", t->rodata_section);
                break;
            case OC_M_SECTION_DATA:
                oc_strbuf_push_cstr(out, ".data\n");
                break;
            case OC_M_SECTION_RELRO:
                oc_strbuf_push_cstr(out, m->target == OC_TARGET_WIN64
                                             ? ".section .rdata,\"dr\"\n"
                                             : ".section .data.rel.ro,\"aw\"\n");
                break;
            case OC_M_SECTION_BSS:
                oc_strbuf_push_cstr(out, ".bss\n");
                break;
            case OC_M_DATA_ZERO:
                oc_strbuf_push_fmt(out, "    .zero %" PRIu64 "\n", inst->aux_u64);
                break;
            case OC_M_DATA_ADDR64: {
                int64_t add = (int64_t)inst->aux_u64;
                oc_strbuf_push_cstr(out, "    .quad ");
                oc_strbuf_push_str(out, m->syms[inst->sym_id]);
                if (add > 0) oc_strbuf_push_fmt(out, " + %" PRId64, add);
                else if (add < 0) oc_strbuf_push_fmt(out, " - %" PRIu64, (uint64_t)0u - (uint64_t)add);
                oc_strbuf_push_char(out, '\n');
                break;
            }
            case OC_M_GLOBL:
                oc_strbuf_push_cstr(out, ".globl ");
                oc_strbuf_push_str(out, m->syms[inst->sym_id]);
                oc_strbuf_push_char(out, '\n');
                break;
            case OC_M_EXTERN:
                oc_strbuf_push_cstr(out, ".extern ");
                oc_strbuf_push_str(out, m->syms[inst->sym_id]);
                oc_strbuf_push_char(out, '\n');
                break;
            case OC_M_TYPE_FUNC:
                oc_strbuf_push_cstr(out, ".type ");
                oc_strbuf_push_str(out, m->syms[inst->sym_id]);
                oc_strbuf_push_cstr(out, ", @function\n");
                break;
            case OC_M_LABEL:
                oc_strbuf_push_str(out, m->syms[inst->sym_id]);
                oc_strbuf_push_cstr(out, ":\n");
                break;
            case OC_M_BALIGN:
                oc_strbuf_push_fmt(out, ".balign %" PRIu32 "\n", inst->aux_u32);
                break;
            case OC_M_DATA_BYTES:
                if (inst->data_len > 0u) {
                    oc_strbuf_push_cstr(out, "    .byte ");
                    for (size_t b = 0; b < inst->data_len; b++) {
                        if (b > 0u) oc_strbuf_push_cstr(out, ", ");
                        oc_strbuf_push_fmt(out, "%u", (unsigned)inst->data_ptr[b]);
                    }
                    oc_strbuf_push_char(out, '\n');
                }
                break;
            case OC_M_DATA_U32:
                oc_strbuf_push_fmt(out, "    .long 0x%" PRIx32 "\n", inst->aux_u32);
                break;
            case OC_M_DATA_U64:
                oc_strbuf_push_fmt(out, "    .quad 0x%" PRIx64 "\n", inst->aux_u64);
                break;
            case OC_M_DEBUG_FILE:
                oc_strbuf_push_fmt(out, ".file %" PRIu32 " \"", inst->aux_u32);
                for (size_t k = 0; k < inst->data_len; k++) {
                    char c = (char)inst->data_ptr[k];
                    if (c == '\\') oc_strbuf_push_char(out, '/');
                    else if (c == '"') oc_strbuf_push_cstr(out, "\\\"");
                    else oc_strbuf_push_char(out, c);
                }
                oc_strbuf_push_cstr(out, "\"\n");
                break;
            case OC_M_DEBUG_LOC:
                oc_strbuf_push_fmt(out, "    .loc %" PRIu32 " %" PRIu64 " 0\n",
                                   inst->aux_u32, inst->aux_u64);
                break;
            case OC_M_JCC:
                oc_strbuf_push_fmt(out, "    j%s ", cc_suffix(inst->cc));
                format_operand(m, &inst->ops[0], out);
                oc_strbuf_push_char(out, '\n');
                break;
            case OC_M_SETCC:
                oc_strbuf_push_fmt(out, "    set%s ", cc_suffix(inst->cc));
                format_operand(m, &inst->ops[0], out);
                oc_strbuf_push_char(out, '\n');
                break;
            default:
                oc_strbuf_push_cstr(out, "    ");
                oc_strbuf_push_cstr(out, opcode_mnemonic(inst->op));
                for (uint8_t k = 0; k < inst->nops; k++) {
                    oc_strbuf_push_cstr(out, k == 0u ? " " : ", ");
                    format_operand(m, &inst->ops[k], out);
                }
                oc_strbuf_push_char(out, '\n');
                break;
        }
    }
}

void oc_x64_mach_format(const OcMachModule *m, OcStrBuf *out_asm) {
    OC_ASSERT(m != NULL && out_asm != NULL);
    const OcTargetInfo *t = oc_target_info(m->target);
    oc_strbuf_push_cstr(out_asm, ".intel_syntax noprefix\n");
    oc_x64_mach_format_body(m, out_asm);
    if (t->emit_gnu_stack_note) {
        oc_strbuf_push_cstr(out_asm, "\n.section .note.GNU-stack,\"\",@progbits\n");
    }
}

/* =========================================================================
 * Intel-Syntax Assembly Parser (GNU Intel Assembly Text -> OcMachModule)
 * ========================================================================= */

static OcStr trim_s(OcStr s) {
    while (s.len > 0 && (s.data[0] == ' ' || s.data[0] == '\t' || s.data[0] == '\r')) {
        s.data++;
        s.len--;
    }
    while (s.len > 0 && (s.data[s.len - 1u] == ' ' || s.data[s.len - 1u] == '\t' || s.data[s.len - 1u] == '\r')) {
        s.len--;
    }
    return s;
}

static bool parse_gpr(OcStr s, uint8_t *out_reg, uint8_t *out_w) {
    static const struct { const char *name; uint8_t r; uint8_t w; } regs[] = {
        { "rax", 0, 8 }, { "rcx", 1, 8 }, { "rdx", 2, 8 }, { "rbx", 3, 8 },
        { "rsp", 4, 8 }, { "rbp", 5, 8 }, { "rsi", 6, 8 }, { "rdi", 7, 8 },
        { "r8",  8, 8 }, { "r9",  9, 8 }, { "r10",10, 8 }, { "r11",11, 8 },
        { "r12",12, 8 }, { "r13",13, 8 }, { "r14",14, 8 }, { "r15",15, 8 },

        { "eax", 0, 4 }, { "ecx", 1, 4 }, { "edx", 2, 4 }, { "ebx", 3, 4 },
        { "esp", 4, 4 }, { "ebp", 5, 4 }, { "esi", 6, 4 }, { "edi", 7, 4 },
        { "r8d", 8, 4 }, { "r9d", 9, 4 }, { "r10d",10,4 }, { "r11d",11,4 },
        { "r12d",12,4 }, { "r13d",13,4 }, { "r14d",14,4 }, { "r15d",15,4 },

        { "ax",  0, 2 }, { "cx",  1, 2 }, { "dx",  2, 2 }, { "bx",  3, 2 },
        { "sp",  4, 2 }, { "bp",  5, 2 }, { "si",  6, 2 }, { "di",  7, 2 },
        { "r8w", 8, 2 }, { "r9w", 9, 2 }, { "r10w",10,2 }, { "r11w",11,2 },
        { "r12w",12,2 }, { "r13w",13,2 }, { "r14w",14,2 }, { "r15w",15,2 },

        { "al",  0, 1 }, { "cl",  1, 1 }, { "dl",  2, 1 }, { "bl",  3, 1 },
        { "spl", 4, 1 }, { "bpl", 5, 1 }, { "sil", 6, 1 }, { "dil", 7, 1 },
        { "r8b", 8, 1 }, { "r9b", 9, 1 }, { "r10b",10,1 }, { "r11b",11,1 },
        { "r12b",12,1 }, { "r13b",13,1 }, { "r14b",14,1 }, { "r15b",15,1 }
    };
    for (size_t i = 0; i < OC_ARRAY_LEN(regs); i++) {
        if (oc_str_eq_cstr(s, regs[i].name)) {
            *out_reg = regs[i].r;
            *out_w = regs[i].w;
            return true;
        }
    }
    return false;
}

static bool parse_xmm(OcStr s, uint8_t *out_reg) {
    if (s.len < 4u || memcmp(s.data, "xmm", 3u) != 0) return false;
    uint32_t v = 0;
    for (size_t i = 3u; i < s.len; i++) {
        if (!isdigit((unsigned char)s.data[i])) return false;
        v = v * 10u + (uint32_t)(s.data[i] - '0');
    }
    if (v > 15u) return false;
    *out_reg = (uint8_t)v;
    return true;
}

static bool parse_int64(OcStr s, int64_t *out, bool *out_hex) {
    s = trim_s(s);
    if (s.len == 0) return false;
    bool neg = false;
    size_t i = 0;
    if (s.data[0] == '-') {
        neg = true;
        i = 1u;
    } else if (s.data[0] == '+') {
        i = 1u;
    }
    if (i >= s.len) return false;
    uint64_t acc = 0;
    bool is_hex = false;
    if (s.len - i > 2u && s.data[i] == '0' && (s.data[i + 1u] == 'x' || s.data[i + 1u] == 'X')) {
        is_hex = true;
        i += 2u;
        if (i >= s.len) return false;
        for (; i < s.len; i++) {
            char c = s.data[i];
            uint64_t d = 0;
            if (c >= '0' && c <= '9') d = (uint64_t)(c - '0');
            else if (c >= 'a' && c <= 'f') d = (uint64_t)(10 + c - 'a');
            else if (c >= 'A' && c <= 'F') d = (uint64_t)(10 + c - 'A');
            else return false;
            acc = (acc << 4u) | d;
        }
    } else {
        for (; i < s.len; i++) {
            char c = s.data[i];
            if (c < '0' || c > '9') return false;
            acc = acc * 10u + (uint64_t)(c - '0');
        }
    }
    *out = neg ? -(int64_t)acc : (int64_t)acc;
    if (out_hex != NULL) *out_hex = is_hex;
    return true;
}

static bool parse_operand(OcMachModule *m, OcStr s, OcMachOp *out) {
    memset(out, 0, sizeof(*out));
    out->sym_id = OC_MACH_SYM_NONE;
    s = trim_s(s);
    if (s.len == 0) return false;

    uint8_t reg = 0, w = 0;
    if (parse_gpr(s, &reg, &w)) {
        *out = oc_mop_gpr((OcX64Reg)reg, w);
        return true;
    }
    if (parse_xmm(s, &reg)) {
        *out = oc_mop_xmm(reg);
        return true;
    }

    int64_t iv = 0;
    bool is_hex = false;
    if (parse_int64(s, &iv, &is_hex)) {
        *out = oc_mop_imm(iv);
        out->is_hex = is_hex;
        return true;
    }

    uint8_t mem_w = 0;
    OcStr rest = s;
    if (oc_str_starts_with(rest, OC_STR_LIT("byte ptr "))) {
        mem_w = 1u; rest = trim_s(oc_str_slice(rest, 9u, rest.len));
    } else if (oc_str_starts_with(rest, OC_STR_LIT("word ptr "))) {
        mem_w = 2u; rest = trim_s(oc_str_slice(rest, 9u, rest.len));
    } else if (oc_str_starts_with(rest, OC_STR_LIT("dword ptr "))) {
        mem_w = 4u; rest = trim_s(oc_str_slice(rest, 10u, rest.len));
    } else if (oc_str_starts_with(rest, OC_STR_LIT("qword ptr "))) {
        mem_w = 8u; rest = trim_s(oc_str_slice(rest, 10u, rest.len));
    } else if (oc_str_starts_with(rest, OC_STR_LIT("xmmword ptr "))) {
        mem_w = 16u; rest = trim_s(oc_str_slice(rest, 12u, rest.len));
    }

    if (rest.len >= 2u && rest.data[0] == '[' && rest.data[rest.len - 1u] == ']') {
        out->kind = OC_MOP_MEM;
        out->width = mem_w;
        out->scale = 1u;
        OcStr inner = trim_s(oc_str_slice(rest, 1u, rest.len - 1u));

        size_t pos = 0;
        int sign = 1;
        while (pos < inner.len) {
            while (pos < inner.len && (inner.data[pos] == ' ' || inner.data[pos] == '\t')) pos++;
            if (pos < inner.len && inner.data[pos] == '+') { sign = 1; pos++; continue; }
            if (pos < inner.len && inner.data[pos] == '-') { sign = -1; pos++; continue; }

            size_t start = pos;
            while (pos < inner.len && inner.data[pos] != '+' && inner.data[pos] != '-') pos++;
            OcStr term = trim_s(oc_str_slice(inner, start, pos));
            if (term.len == 0) continue;

            if (oc_str_eq_cstr(term, "rip")) {
                out->rip_rel = true;
                continue;
            }

            size_t star = SIZE_MAX;
            for (size_t k = 0; k < term.len; k++) {
                if (term.data[k] == '*') { star = k; break; }
            }
            if (star != SIZE_MAX) {
                OcStr rpart = trim_s(oc_str_slice(term, 0u, star));
                OcStr spart = trim_s(oc_str_slice(term, star + 1u, term.len));
                int64_t sv = 1;
                if (!parse_gpr(rpart, &reg, &w) || !parse_int64(spart, &sv, NULL)) return false;
                out->has_index = true;
                out->index_reg = reg;
                out->scale = (uint8_t)sv;
                continue;
            }

            if (parse_gpr(term, &reg, &w)) {
                if (!out->has_base) {
                    out->has_base = true;
                    out->base_reg = reg;
                } else {
                    out->has_index = true;
                    out->index_reg = reg;
                    out->scale = 1u;
                }
                continue;
            }

            int64_t dv = 0;
            if (parse_int64(term, &dv, NULL)) {
                out->disp += (int32_t)(sign * dv);
                continue;
            }

            out->sym_id = oc_mach_intern_sym(m, term);
        }
        return true;
    }

    *out = oc_mop_sym(oc_mach_intern_sym(m, s));
    return true;
}

static bool parse_mnemonic(OcStr mnem, OcMachOpcode *out_op, OcMachCC *out_cc) {
    *out_cc = OC_CC_E;
    static const struct { const char *name; OcMachOpcode op; } table[] = {
        { "ret",       OC_M_RET },       { "ud2",       OC_M_UD2 },
        { "cdq",       OC_M_CDQ },       { "cqo",       OC_M_CQO },
        { "nop",       OC_M_NOP },       { "push",      OC_M_PUSH },
        { "pop",       OC_M_POP },       { "call",      OC_M_CALL },
        { "jmp",       OC_M_JMP },       { "mov",       OC_M_MOV },
        { "movabs",    OC_M_MOVABS },    { "movsx",     OC_M_MOVSX },
        { "movzx",     OC_M_MOVZX },     { "movsxd",    OC_M_MOVSXD },
        { "lea",       OC_M_LEA },       { "add",       OC_M_ADD },
        { "or",        OC_M_OR },        { "and",       OC_M_AND },
        { "sub",       OC_M_SUB },       { "xor",       OC_M_XOR },
        { "cmp",       OC_M_CMP },       { "test",      OC_M_TEST },
        { "imul",      OC_M_IMUL },      { "mul",       OC_M_MUL },
        { "idiv",      OC_M_IDIV },      { "div",       OC_M_DIV },
        { "neg",       OC_M_NEG },       { "not",       OC_M_NOT },
        { "shl",       OC_M_SHL },       { "shr",       OC_M_SHR },
        { "sar",       OC_M_SAR },       { "movss",     OC_M_MOVSS },
        { "movsd",     OC_M_MOVSD },     { "movdqu",    OC_M_MOVDQU },
        { "movupd",    OC_M_MOVUPD },    { "movd",      OC_M_MOVD },
        { "psrldq",    OC_M_PSRLDQ },    { "addss",     OC_M_ADDSS },
        { "subss",     OC_M_SUBSS },     { "mulss",     OC_M_MULSS },
        { "divss",     OC_M_DIVSS },     { "addsd",     OC_M_ADDSD },
        { "subsd",     OC_M_SUBSD },     { "mulsd",     OC_M_MULSD },
        { "divsd",     OC_M_DIVSD },     { "addps",     OC_M_ADDPS },
        { "subps",     OC_M_SUBPS },     { "mulps",     OC_M_MULPS },
        { "addpd",     OC_M_ADDPD },     { "subpd",     OC_M_SUBPD },
        { "mulpd",     OC_M_MULPD },     { "paddd",     OC_M_PADDD },
        { "psubd",     OC_M_PSUBD },     { "pxor",      OC_M_PXOR },
        { "xorps",     OC_M_XORPS },     { "xorpd",     OC_M_XORPD },
        { "movhlps",   OC_M_MOVHLPS },   { "unpcklpd",  OC_M_UNPCKLPD },
        { "unpckhpd",  OC_M_UNPCKHPD },  { "ucomiss",   OC_M_UCOMISS },
        { "ucomisd",   OC_M_UCOMISD },   { "cvtss2sd",  OC_M_CVTSS2SD },
        { "cvtsd2ss",  OC_M_CVTSD2SS },  { "cvtsi2ss",  OC_M_CVTSI2SS },
        { "cvtsi2sd",  OC_M_CVTSI2SD },  { "cvttss2si", OC_M_CVTTSS2SI },
        { "cvttsd2si", OC_M_CVTTSD2SI }, { "pshufd",    OC_M_PSHUFD },
        { "shufps",    OC_M_SHUFPS }
    };
    for (size_t i = 0; i < OC_ARRAY_LEN(table); i++) {
        if (oc_str_eq_cstr(mnem, table[i].name)) {
            *out_op = table[i].op;
            return true;
        }
    }

    if (mnem.len >= 2u && mnem.data[0] == 'j') {
        static const struct { const char *name; OcMachCC cc; } jccs[] = {
            { "je",  OC_CC_E },  { "jz",  OC_CC_E },  { "jne", OC_CC_NE }, { "jnz", OC_CC_NE },
            { "jb",  OC_CC_B },  { "jc",  OC_CC_B },  { "jae", OC_CC_AE }, { "jnc", OC_CC_AE },
            { "jbe", OC_CC_BE }, { "ja",  OC_CC_A },  { "jl",  OC_CC_L },  { "jge", OC_CC_GE },
            { "jle", OC_CC_LE }, { "jg",  OC_CC_G },  { "jo",  OC_CC_O },  { "jno", OC_CC_NO },
            { "js",  OC_CC_S },  { "jns", OC_CC_NS }, { "jp",  OC_CC_P },  { "jnp", OC_CC_NP }
        };
        for (size_t i = 0; i < OC_ARRAY_LEN(jccs); i++) {
            if (oc_str_eq_cstr(mnem, jccs[i].name)) {
                *out_op = OC_M_JCC;
                *out_cc = jccs[i].cc;
                return true;
            }
        }
    }

    if (oc_str_starts_with(mnem, OC_STR_LIT("set"))) {
        static const struct { const char *name; OcMachCC cc; } sccs[] = {
            { "sete",  OC_CC_E },  { "setz",  OC_CC_E },  { "setne", OC_CC_NE }, { "setnz", OC_CC_NE },
            { "setb",  OC_CC_B },  { "setae", OC_CC_AE }, { "setbe", OC_CC_BE }, { "seta",  OC_CC_A },
            { "setp",  OC_CC_P },  { "setnp", OC_CC_NP }, { "setl",  OC_CC_L },  { "setge", OC_CC_GE },
            { "setle", OC_CC_LE }, { "setg",  OC_CC_G }
        };
        for (size_t i = 0; i < OC_ARRAY_LEN(sccs); i++) {
            if (oc_str_eq_cstr(mnem, sccs[i].name)) {
                *out_op = OC_M_SETCC;
                *out_cc = sccs[i].cc;
                return true;
            }
        }
    }

    return false;
}

static bool parse_line(OcMachModule *m, OcStr line, OcDiagEngine *diag) {
    line = trim_s(line);
    if (line.len == 0) return true;
    if (line.data[0] == '#' || (line.len >= 2u && line.data[0] == '/' && line.data[1] == '/')) {
        return true;
    }

    /* Label definition: `<name>:` */
    if (line.data[line.len - 1u] == ':') {
        OcStr lname = trim_s(oc_str_slice(line, 0u, line.len - 1u));
        oc_mach_emit_label(m, oc_mach_intern_sym(m, lname));
        return true;
    }

    /* Directives */
    if (line.data[0] == '.') {
        if (oc_str_starts_with(line, OC_STR_LIT(".intel_syntax"))) {
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".file "))) {
            OcStr rest = trim_s(oc_str_slice(line, 6u, line.len));
            size_t sp = 0;
            while (sp < rest.len && rest.data[sp] != ' ' && rest.data[sp] != '\t') sp++;
            int64_t fid = 0;
            if (parse_int64(oc_str_slice(rest, 0u, sp), &fid, NULL)) {
                OcStr pstr = trim_s(oc_str_slice(rest, sp, rest.len));
                if (pstr.len >= 2u && pstr.data[0] == '"' && pstr.data[pstr.len - 1u] == '"') {
                    pstr = oc_str_slice(pstr, 1u, pstr.len - 1u);
                }
                char *copy = oc_arena_strdup_n(&m->arena, pstr.data, pstr.len);
                oc_mach_emit_debug_file(m, (uint32_t)fid, copy);
            }
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".loc "))) {
            OcStr rest = trim_s(oc_str_slice(line, 5u, line.len));
            size_t sp1 = 0;
            while (sp1 < rest.len && rest.data[sp1] != ' ' && rest.data[sp1] != '\t') sp1++;
            OcStr after1 = trim_s(oc_str_slice(rest, sp1, rest.len));
            size_t sp2 = 0;
            while (sp2 < after1.len && after1.data[sp2] != ' ' && after1.data[sp2] != '\t') sp2++;
            int64_t fid = 0, ln = 0;
            if (parse_int64(oc_str_slice(rest, 0u, sp1), &fid, NULL) &&
                parse_int64(oc_str_slice(after1, 0u, sp2), &ln, NULL)) {
                oc_mach_emit_debug_loc(m, (uint32_t)fid, (uint32_t)ln);
            }
            return true;
        }
        if (oc_str_eq_cstr(line, ".text")) {
            oc_mach_emit_section(m, false);
            return true;
        }
        if (oc_str_eq_cstr(line, ".data")) {
            oc_mach_emit_section_op(m, OC_M_SECTION_DATA);
            return true;
        }
        if (oc_str_eq_cstr(line, ".bss")) {
            oc_mach_emit_section_op(m, OC_M_SECTION_BSS);
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".zero "))) {
            int64_t n = 0;
            if (parse_int64(trim_s(oc_str_slice(line, 6u, line.len)), &n, NULL) && n >= 0) {
                oc_mach_emit_data_zero(m, (uint64_t)n);
            }
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".section"))) {
            /* Check within `line` bounds (line is not guaranteed null-terminated) */
            OcStr rest = oc_str_slice(line, 8u, line.len);
            bool is_ro = false, is_txt = false;
            for (size_t i = 0; i + 6u <= rest.len; i++) {
                if (i + 12u <= rest.len && memcmp(rest.data + i, ".data.rel.ro", 12u) == 0) {
                    oc_mach_emit_section_op(m, OC_M_SECTION_RELRO);
                    return true;
                }
                if (memcmp(rest.data + i, ".rdata", 6u) == 0) { is_ro = true; break; }
                if (i + 7u <= rest.len && memcmp(rest.data + i, ".rodata", 7u) == 0) { is_ro = true; break; }
                if (i + 5u <= rest.len && memcmp(rest.data + i, ".text", 5u) == 0) { is_txt = true; break; }
            }
            if (is_ro) oc_mach_emit_section(m, true);
            else if (is_txt) oc_mach_emit_section(m, false);
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".globl "))) {
            OcStr s = trim_s(oc_str_slice(line, 7u, line.len));
            oc_mach_emit_globl(m, oc_mach_intern_sym(m, s));
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".extern "))) {
            OcStr s = trim_s(oc_str_slice(line, 8u, line.len));
            oc_mach_emit_extern(m, oc_mach_intern_sym(m, s));
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".type "))) {
            OcStr rest = trim_s(oc_str_slice(line, 6u, line.len));
            size_t comma = 0;
            while (comma < rest.len && rest.data[comma] != ',') comma++;
            if (comma < rest.len) {
                oc_mach_emit_type_func(m, oc_mach_intern_sym(m, trim_s(oc_str_slice(rest, 0u, comma))));
            }
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".balign "))) {
            int64_t al = 1;
            if (parse_int64(oc_str_slice(line, 8u, line.len), &al, NULL) && al > 0) {
                oc_mach_emit_balign(m, (uint32_t)al);
            }
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".byte "))) {
            OcStr rest = oc_str_slice(line, 6u, line.len);
            size_t bcap = 32u, blen = 0u;
            uint8_t *bytes = (uint8_t *)malloc(bcap);
            OC_ASSERT(bytes != NULL);
            size_t pos = 0;
            while (pos < rest.len) {
                size_t start = pos;
                while (pos < rest.len && rest.data[pos] != ',') pos++;
                int64_t v = 0;
                if (parse_int64(oc_str_slice(rest, start, pos), &v, NULL)) {
                    if (blen >= bcap) {
                        bcap *= 2u;
                        bytes = (uint8_t *)realloc(bytes, bcap);
                        OC_ASSERT(bytes != NULL);
                    }
                    bytes[blen++] = (uint8_t)v;
                }
                if (pos < rest.len) pos++;
            }
            oc_mach_emit_data_bytes(m, bytes, blen, false);
            free(bytes);
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".long "))) {
            int64_t v = 0;
            if (parse_int64(oc_str_slice(line, 6u, line.len), &v, NULL)) {
                oc_mach_emit_data_u32(m, (uint32_t)v);
            }
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".quad "))) {
            OcStr arg = trim_s(oc_str_slice(line, 6u, line.len));
            int64_t v = 0;
            if (parse_int64(arg, &v, NULL)) {
                oc_mach_emit_data_u64(m, (uint64_t)v);
                return true;
            }
            /* `sym`, `sym + N` or `sym - N`: an absolute address */
            size_t k = 0;
            while (k < arg.len && arg.data[k] != ' ' && arg.data[k] != '+' && arg.data[k] != '-') k++;
            OcStr sym = oc_str_slice(arg, 0u, k);
            OcStr tail = trim_s(oc_str_slice(arg, k, arg.len));
            int64_t add = 0;
            if (tail.len > 1u && (tail.data[0] == '+' || tail.data[0] == '-')) {
                int64_t mag = 0;
                if (parse_int64(trim_s(oc_str_slice(tail, 1u, tail.len)), &mag, NULL)) {
                    add = tail.data[0] == '-' ? -mag : mag;
                }
            }
            oc_mach_emit_data_addr64(m, oc_mach_intern_sym(m, sym), add);
            return true;
        }
        return true;
    }

    /* Split mnemonic and comma-separated operands */
    size_t sp = 0;
    while (sp < line.len && line.data[sp] != ' ' && line.data[sp] != '\t') sp++;
    OcStr mnem = oc_str_slice(line, 0u, sp);
    OcStr rest = trim_s(oc_str_slice(line, sp, line.len));

    OcMachOpcode op = OC_M_NOP;
    OcMachCC cc = OC_CC_E;
    if (!parse_mnemonic(mnem, &op, &cc)) {
        if (diag != NULL) {
            oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                           "internal x86-64 encoder: unsupported instruction '" OC_STR_FMT "'",
                           OC_STR_ARG(line));
        }
        return false;
    }

    OcMachOp ops[3];
    uint8_t nops = 0;
    size_t pos = 0;
    while (pos < rest.len && nops < 3u) {
        size_t start = pos;
        int bracket = 0;
        while (pos < rest.len && (rest.data[pos] != ',' || bracket > 0)) {
            if (rest.data[pos] == '[') bracket++;
            else if (rest.data[pos] == ']') bracket--;
            pos++;
        }
        OcStr op_str = trim_s(oc_str_slice(rest, start, pos));
        if (op_str.len > 0) {
            if (!parse_operand(m, op_str, &ops[nops])) {
                if (diag != NULL) {
                    oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                                   "internal x86-64 encoder: invalid operand '" OC_STR_FMT "' in '" OC_STR_FMT "'",
                                   OC_STR_ARG(op_str), OC_STR_ARG(line));
                }
                return false;
            }
            nops++;
        }
        if (pos < rest.len && rest.data[pos] == ',') pos++;
    }
    if (pos < rest.len) {
        if (diag != NULL) {
            oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                           "internal x86-64 encoder: too many operands in '" OC_STR_FMT "'",
                           OC_STR_ARG(line));
        }
        return false;
    }

    OcMachInst *inst = oc_mach_push_raw(m, op);
    inst->cc = cc;
    inst->nops = nops;
    for (uint8_t k = 0; k < nops; k++) {
        inst->ops[k] = ops[k];
    }
    return true;
}

bool oc_x64_mach_parse_asm(OcStr asm_text, OcTargetKind target,
                           OcMachModule *out_m, OcDiagEngine *diag) {
    OC_ASSERT(out_m != NULL);
    oc_mach_module_init(out_m, target);

    const char *p = asm_text.data;
    const char *end = asm_text.data + asm_text.len;
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t len = nl != NULL ? (size_t)(nl - p) : (size_t)(end - p);
        if (!parse_line(out_m, oc_str_from_parts(p, len), diag)) {
            return false;
        }
        p = nl != NULL ? (nl + 1) : end;
    }
    return true;
}
