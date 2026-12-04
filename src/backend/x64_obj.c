#include "backend/x64_obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Byte Buffer Helpers
 * ========================================================================= */

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} ByteBuf;

static void bb_init(ByteBuf *b) {
    memset(b, 0, sizeof(*b));
}

static void bb_free(ByteBuf *b) {
    free(b->data);
    memset(b, 0, sizeof(*b));
}

static void bb_reserve(ByteBuf *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t nc = b->cap == 0 ? 256u : b->cap * 2u;
    while (nc < b->len + extra) nc *= 2u;
    uint8_t *next = (uint8_t *)realloc(b->data, nc);
    OC_ASSERT(next != NULL);
    b->data = next;
    b->cap = nc;
}

static void bb_u8(ByteBuf *b, uint8_t v) {
    bb_reserve(b, 1u);
    b->data[b->len++] = v;
}

static void bb_u16(ByteBuf *b, uint16_t v) {
    bb_u8(b, (uint8_t)(v & 0xFFu));
    bb_u8(b, (uint8_t)((v >> 8u) & 0xFFu));
}

static void bb_u32(ByteBuf *b, uint32_t v) {
    bb_u8(b, (uint8_t)(v & 0xFFu));
    bb_u8(b, (uint8_t)((v >> 8u) & 0xFFu));
    bb_u8(b, (uint8_t)((v >> 16u) & 0xFFu));
    bb_u8(b, (uint8_t)((v >> 24u) & 0xFFu));
}

static void bb_u64(ByteBuf *b, uint64_t v) {
    bb_u32(b, (uint32_t)(v & UINT64_C(0xFFFFFFFF)));
    bb_u32(b, (uint32_t)((v >> 32u) & UINT64_C(0xFFFFFFFF)));
}

static void bb_bytes(ByteBuf *b, const void *src, size_t n) {
    if (n == 0) return;
    bb_reserve(b, n);
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void bb_zeros(ByteBuf *b, size_t n) {
    if (n == 0) return;
    bb_reserve(b, n);
    memset(b->data + b->len, 0, n);
    b->len += n;
}

static void bb_patch_i32(ByteBuf *b, size_t off, int32_t v) {
    uint32_t u = (uint32_t)v;
    b->data[off + 0u] = (uint8_t)(u & 0xFFu);
    b->data[off + 1u] = (uint8_t)((u >> 8u) & 0xFFu);
    b->data[off + 2u] = (uint8_t)((u >> 16u) & 0xFFu);
    b->data[off + 3u] = (uint8_t)((u >> 24u) & 0xFFu);
}

/* =========================================================================
 * Object Emitter State
 * ========================================================================= */

typedef enum {
    SEC_NONE = 0,
    SEC_TEXT = 1,
    SEC_RODATA = 2
} AsmSection;

typedef enum {
    REL_PC32 = 0,  /* RIP-relative data or label reference */
    REL_PLT32 = 1  /* Direct CALL / JMP to external/global symbol */
} AsmRelKind;

typedef struct {
    const char *name; /* Null-terminated string owned by OcMachModule.arena */
    AsmSection section;
    uint32_t offset;
    bool defined;
    bool is_global;
    bool is_extern;
    bool is_func;
    bool used_in_reloc;
    uint32_t obj_sym_idx;
} ObjSym;

typedef struct {
    AsmSection section;
    uint32_t patch_off;
    size_t sym_idx;
    AsmRelKind kind;
    int32_t addend;
} ObjFixup;

typedef struct {
    ByteBuf text;
    ByteBuf rodata;
    AsmSection cur_sec;

    ObjSym *syms;
    size_t sym_count;

    ObjFixup *fixups;
    size_t fixup_count;
    size_t fixup_cap;

    OcDiagEngine *diag;
    bool had_error;
} ObjState;

static void add_fixup(ObjState *st, AsmSection sec, uint32_t patch_off,
                      size_t sym_idx, AsmRelKind kind, int32_t addend) {
    if (st->fixup_count >= st->fixup_cap) {
        size_t nc = st->fixup_cap == 0 ? 64u : st->fixup_cap * 2u;
        st->fixups = (ObjFixup *)realloc(st->fixups, nc * sizeof(ObjFixup));
        OC_ASSERT(st->fixups != NULL);
        st->fixup_cap = nc;
    }
    st->fixups[st->fixup_count++] = (ObjFixup){
        .section = sec,
        .patch_off = patch_off,
        .sym_idx = sym_idx,
        .kind = kind,
        .addend = addend
    };
}

/* =========================================================================
 * Direct x86-64 Instruction Encoder (OcMachInst -> Machine Bytes)
 * ========================================================================= */

static uint8_t cc_code(OcMachCC cc) {
    switch (cc) {
        case OC_CC_O:  return 0x0u;
        case OC_CC_NO: return 0x1u;
        case OC_CC_B:  return 0x2u;
        case OC_CC_AE: return 0x3u;
        case OC_CC_E:  return 0x4u;
        case OC_CC_NE: return 0x5u;
        case OC_CC_BE: return 0x6u;
        case OC_CC_A:  return 0x7u;
        case OC_CC_S:  return 0x8u;
        case OC_CC_NS: return 0x9u;
        case OC_CC_P:  return 0xAu;
        case OC_CC_NP: return 0xBu;
        case OC_CC_L:  return 0xCu;
        case OC_CC_GE: return 0xDu;
        case OC_CC_LE: return 0xEu;
        case OC_CC_G:  return 0xFu;
    }
    return 0x4u;
}

static void emit_rex(ByteBuf *b, bool w, bool r, bool x, bool b_bit, bool force) {
    uint8_t rex = 0x40u | (w ? 8u : 0u) | (r ? 4u : 0u) | (x ? 2u : 0u) | (b_bit ? 1u : 0u);
    if (rex != 0x40u || force) {
        bb_u8(b, rex);
    }
}

static void emit_modrm_rr(ByteBuf *b, uint8_t reg, uint8_t rm) {
    bb_u8(b, (uint8_t)(0xC0u | ((reg & 7u) << 3u) | (rm & 7u)));
}

static void emit_modrm_mem(ObjState *st, uint8_t reg_field, const OcMachOp *mem) {
    ByteBuf *b = &st->text;
    if (mem->rip_rel) {
        bb_u8(b, (uint8_t)(((reg_field & 7u) << 3u) | 5u));
        uint32_t patch = (uint32_t)b->len;
        bb_u32(b, 0u);
        OC_ASSERT(mem->sym_id < st->sym_count);
        add_fixup(st, SEC_TEXT, patch, (size_t)mem->sym_id, REL_PC32, mem->disp);
        return;
    }

    uint8_t base = mem->has_base ? mem->base_reg : 5u;
    bool need_sib = mem->has_index || ((base & 7u) == 4u) || !mem->has_base;

    uint8_t mod = 0;
    if (!mem->has_base) {
        mod = 0u;
    } else if (mem->disp == 0 && (base & 7u) != 5u) {
        mod = 0u;
    } else if (mem->disp >= -128 && mem->disp <= 127) {
        mod = 1u;
    } else {
        mod = 2u;
    }

    if (need_sib) {
        bb_u8(b, (uint8_t)(((unsigned)mod << 6u) | ((reg_field & 7u) << 3u) | 4u));
        uint8_t sc = (mem->scale == 8u) ? 3u : (mem->scale == 4u) ? 2u : (mem->scale == 2u) ? 1u : 0u;
        uint8_t idx = mem->has_index ? (mem->index_reg & 7u) : 4u;
        bb_u8(b, (uint8_t)(((unsigned)sc << 6u) | ((unsigned)idx << 3u) | (base & 7u)));
    } else {
        bb_u8(b, (uint8_t)(((unsigned)mod << 6u) | ((reg_field & 7u) << 3u) | (base & 7u)));
    }

    if (!mem->has_base || mod == 2u) {
        bb_u32(b, (uint32_t)mem->disp);
    } else if (mod == 1u) {
        bb_u8(b, (uint8_t)(int8_t)mem->disp);
    }
}

static void emit_rex_for_mem(ByteBuf *b, bool w, uint8_t reg, const OcMachOp *mem, bool force) {
    bool r = (reg >= 8u);
    bool x = (mem->has_index && mem->index_reg >= 8u);
    bool b_bit = (mem->has_base && mem->base_reg >= 8u);
    emit_rex(b, w, r, x, b_bit, force);
}

static bool encode_alu_op(ObjState *st, uint8_t alu_idx, const OcMachOp *dst, const OcMachOp *src) {
    /* alu_idx: 0=add, 1=or, 4=and, 5=sub, 6=xor, 7=cmp */
    ByteBuf *b = &st->text;

    if (dst->kind == OC_MOP_GPR && src->kind == OC_MOP_GPR) {
        uint8_t w = dst->width;
        if (w == 2u) bb_u8(b, 0x66u);
        bool force = (w == 1u && (dst->reg >= 4u || src->reg >= 4u));
        emit_rex(b, w == 8u, src->reg >= 8u, false, dst->reg >= 8u, force);
        bb_u8(b, (uint8_t)(((unsigned)alu_idx << 3u) | (w == 1u ? 0u : 1u)));
        emit_modrm_rr(b, src->reg, dst->reg);
        return true;
    }
    if (dst->kind == OC_MOP_GPR && src->kind == OC_MOP_IMM) {
        uint8_t w = dst->width;
        if (w == 2u) bb_u8(b, 0x66u);
        bool force = (w == 1u && dst->reg >= 4u);
        emit_rex(b, w == 8u, false, false, dst->reg >= 8u, force);
        if (w == 1u) {
            bb_u8(b, 0x80u);
            emit_modrm_rr(b, alu_idx, dst->reg);
            bb_u8(b, (uint8_t)src->imm);
        } else if (src->imm >= -128 && src->imm <= 127) {
            bb_u8(b, 0x83u);
            emit_modrm_rr(b, alu_idx, dst->reg);
            bb_u8(b, (uint8_t)(int8_t)src->imm);
        } else {
            bb_u8(b, 0x81u);
            emit_modrm_rr(b, alu_idx, dst->reg);
            if (w == 2u) bb_u16(b, (uint16_t)src->imm);
            else bb_u32(b, (uint32_t)src->imm);
        }
        return true;
    }
    if (dst->kind == OC_MOP_MEM && src->kind == OC_MOP_IMM) {
        uint8_t w = dst->width > 0 ? dst->width : 8u;
        if (w == 2u) bb_u8(b, 0x66u);
        emit_rex_for_mem(b, w == 8u, 0u, dst, false);
        if (w == 1u) {
            bb_u8(b, 0x80u);
            emit_modrm_mem(st, alu_idx, dst);
            bb_u8(b, (uint8_t)src->imm);
        } else if (src->imm >= -128 && src->imm <= 127) {
            bb_u8(b, 0x83u);
            emit_modrm_mem(st, alu_idx, dst);
            bb_u8(b, (uint8_t)(int8_t)src->imm);
        } else {
            bb_u8(b, 0x81u);
            emit_modrm_mem(st, alu_idx, dst);
            bb_u32(b, (uint32_t)src->imm);
        }
        return true;
    }
    if (dst->kind == OC_MOP_GPR && src->kind == OC_MOP_MEM) {
        uint8_t w = dst->width;
        if (w == 2u) bb_u8(b, 0x66u);
        emit_rex_for_mem(b, w == 8u, dst->reg, src, false);
        bb_u8(b, (uint8_t)(((unsigned)alu_idx << 3u) | (w == 1u ? 2u : 3u)));
        emit_modrm_mem(st, dst->reg, src);
        return true;
    }
    return false;
}

static bool encode_sse2_2op(ObjState *st, uint8_t pfx, uint8_t op2, bool rex_w,
                            const OcMachOp *dst, const OcMachOp *src) {
    ByteBuf *b = &st->text;
    bool rw = rex_w &&
              ((dst->kind == OC_MOP_GPR && dst->width == 8u) ||
               (src->kind == OC_MOP_GPR && src->width == 8u));
    if (pfx != 0u) bb_u8(b, pfx);
    if (src->kind == OC_MOP_MEM) {
        emit_rex_for_mem(b, rw, dst->reg, src, false);
        bb_u8(b, 0x0Fu);
        bb_u8(b, op2);
        emit_modrm_mem(st, dst->reg, src);
        return true;
    }
    if (src->kind == OC_MOP_XMM || src->kind == OC_MOP_GPR) {
        emit_rex(b, rw, dst->reg >= 8u, false, src->reg >= 8u, false);
        bb_u8(b, 0x0Fu);
        bb_u8(b, op2);
        emit_modrm_rr(b, dst->reg, src->reg);
        return true;
    }
    return false;
}

static bool encode_mach_inst(ObjState *st, const OcMachInst *inst) {
    ByteBuf *b = &st->text;
    const OcMachOp *ops = inst->ops;
    uint8_t nops = inst->nops;

    switch (inst->op) {
        /* Directives & metadata */
        case OC_M_SECTION_TEXT:
            st->cur_sec = SEC_TEXT;
            return true;
        case OC_M_SECTION_RODATA:
            st->cur_sec = SEC_RODATA;
            return true;
        case OC_M_GLOBL:
            OC_ASSERT(inst->sym_id < st->sym_count);
            st->syms[inst->sym_id].is_global = true;
            st->syms[inst->sym_id].is_func = true;
            return true;
        case OC_M_EXTERN:
            OC_ASSERT(inst->sym_id < st->sym_count);
            st->syms[inst->sym_id].is_extern = true;
            return true;
        case OC_M_TYPE_FUNC:
            OC_ASSERT(inst->sym_id < st->sym_count);
            st->syms[inst->sym_id].is_func = true;
            return true;
        case OC_M_LABEL:
            OC_ASSERT(inst->sym_id < st->sym_count);
            st->syms[inst->sym_id].defined = true;
            st->syms[inst->sym_id].section = st->cur_sec;
            st->syms[inst->sym_id].offset = (uint32_t)(st->cur_sec == SEC_RODATA
                                                       ? st->rodata.len
                                                       : st->text.len);
            return true;
        case OC_M_BALIGN:
            if (inst->aux_u32 > 1u) {
                ByteBuf *sec = (st->cur_sec == SEC_RODATA) ? &st->rodata : &st->text;
                size_t rem = sec->len % (size_t)inst->aux_u32;
                if (rem != 0u) bb_zeros(sec, (size_t)inst->aux_u32 - rem);
            }
            return true;
        case OC_M_DATA_BYTES: {
            ByteBuf *sec = (st->cur_sec == SEC_RODATA) ? &st->rodata : &st->text;
            bb_bytes(sec, inst->data_ptr, inst->data_len);
            return true;
        }
        case OC_M_DATA_U32: {
            ByteBuf *sec = (st->cur_sec == SEC_RODATA) ? &st->rodata : &st->text;
            bb_u32(sec, inst->aux_u32);
            return true;
        }
        case OC_M_DATA_U64: {
            ByteBuf *sec = (st->cur_sec == SEC_RODATA) ? &st->rodata : &st->text;
            bb_u64(sec, inst->aux_u64);
            return true;
        }
        case OC_M_DEBUG_FILE:
        case OC_M_DEBUG_LOC:
            return true;

        /* 0-operand instructions */
        case OC_M_RET: bb_u8(b, 0xC3u); return true;
        case OC_M_UD2: bb_u8(b, 0x0Fu); bb_u8(b, 0x0Bu); return true;
        case OC_M_CDQ: bb_u8(b, 0x99u); return true;
        case OC_M_CQO: bb_u8(b, 0x48u); bb_u8(b, 0x99u); return true;
        case OC_M_NOP: bb_u8(b, 0x90u); return true;

        /* push / pop */
        case OC_M_PUSH:
            if (nops != 1u || ops[0].kind != OC_MOP_GPR) return false;
            if (ops[0].reg >= 8u) bb_u8(b, 0x41u);
            bb_u8(b, (uint8_t)(0x50u + (ops[0].reg & 7u)));
            return true;
        case OC_M_POP:
            if (nops != 1u || ops[0].kind != OC_MOP_GPR) return false;
            if (ops[0].reg >= 8u) bb_u8(b, 0x41u);
            bb_u8(b, (uint8_t)(0x58u + (ops[0].reg & 7u)));
            return true;

        /* call / jmp / jcc / setcc */
        case OC_M_CALL:
            if (nops != 1u) return false;
            if (ops[0].kind == OC_MOP_SYM) {
                bb_u8(b, 0xE8u);
                uint32_t patch = (uint32_t)b->len;
                bb_u32(b, 0u);
                OC_ASSERT(ops[0].sym_id < st->sym_count);
                add_fixup(st, SEC_TEXT, patch, (size_t)ops[0].sym_id, REL_PLT32, 0);
                return true;
            }
            if (ops[0].kind == OC_MOP_GPR) {
                if (ops[0].reg >= 8u) bb_u8(b, 0x41u);
                bb_u8(b, 0xFFu);
                emit_modrm_rr(b, 2u, ops[0].reg);
                return true;
            }
            return false;

        case OC_M_JMP:
            if (nops != 1u || ops[0].kind != OC_MOP_SYM) return false;
            bb_u8(b, 0xE9u);
            {
                uint32_t patch = (uint32_t)b->len;
                bb_u32(b, 0u);
                OC_ASSERT(ops[0].sym_id < st->sym_count);
                add_fixup(st, SEC_TEXT, patch, (size_t)ops[0].sym_id, REL_PLT32, 0);
            }
            return true;

        case OC_M_JCC:
            if (nops != 1u || ops[0].kind != OC_MOP_SYM) return false;
            bb_u8(b, 0x0Fu);
            bb_u8(b, (uint8_t)(0x80u + cc_code(inst->cc)));
            {
                uint32_t patch = (uint32_t)b->len;
                bb_u32(b, 0u);
                OC_ASSERT(ops[0].sym_id < st->sym_count);
                add_fixup(st, SEC_TEXT, patch, (size_t)ops[0].sym_id, REL_PC32, 0);
            }
            return true;

        case OC_M_SETCC:
            if (nops != 1u || ops[0].kind != OC_MOP_GPR) return false;
            {
                bool force = (ops[0].reg >= 4u && ops[0].reg <= 7u);
                emit_rex(b, false, false, false, ops[0].reg >= 8u, force);
                bb_u8(b, 0x0Fu);
                bb_u8(b, (uint8_t)(0x90u + cc_code(inst->cc)));
                emit_modrm_rr(b, 0u, ops[0].reg);
            }
            return true;

        /* Unary GPR: not, neg, mul, div, idiv */
        case OC_M_NOT:
        case OC_M_NEG:
        case OC_M_MUL:
        case OC_M_DIV:
        case OC_M_IDIV: {
            if (nops != 1u || ops[0].kind != OC_MOP_GPR) return false;
            uint8_t ext = (inst->op == OC_M_NOT) ? 2u
                        : (inst->op == OC_M_NEG) ? 3u
                        : (inst->op == OC_M_MUL) ? 4u
                        : (inst->op == OC_M_DIV) ? 6u : 7u;
            uint8_t w = ops[0].width;
            if (w == 2u) bb_u8(b, 0x66u);
            emit_rex(b, w == 8u, false, false, ops[0].reg >= 8u, w == 1u && ops[0].reg >= 4u);
            bb_u8(b, w == 1u ? 0xF6u : 0xF7u);
            emit_modrm_rr(b, ext, ops[0].reg);
            return true;
        }

        /* mov */
        case OC_M_MOV: {
            if (nops != 2u) return false;
            const OcMachOp *dst = &ops[0];
            const OcMachOp *src = &ops[1];
            if (dst->kind == OC_MOP_GPR && src->kind == OC_MOP_GPR) {
                uint8_t w = dst->width;
                if (w == 2u) bb_u8(b, 0x66u);
                bool force = (w == 1u && (dst->reg >= 4u || src->reg >= 4u));
                emit_rex(b, w == 8u, src->reg >= 8u, false, dst->reg >= 8u, force);
                bb_u8(b, w == 1u ? 0x88u : 0x89u);
                emit_modrm_rr(b, src->reg, dst->reg);
                return true;
            }
            if (dst->kind == OC_MOP_GPR && src->kind == OC_MOP_IMM) {
                uint8_t w = dst->width;
                if (w == 8u) {
                    if (src->imm >= INT32_MIN && src->imm <= INT32_MAX) {
                        emit_rex(b, true, false, false, dst->reg >= 8u, false);
                        bb_u8(b, 0xC7u);
                        emit_modrm_rr(b, 0u, dst->reg);
                        bb_u32(b, (uint32_t)(int32_t)src->imm);
                    } else {
                        emit_rex(b, true, false, false, dst->reg >= 8u, false);
                        bb_u8(b, (uint8_t)(0xB8u + (dst->reg & 7u)));
                        bb_u64(b, (uint64_t)src->imm);
                    }
                    return true;
                }
                if (w == 4u) {
                    emit_rex(b, false, false, false, dst->reg >= 8u, false);
                    bb_u8(b, (uint8_t)(0xB8u + (dst->reg & 7u)));
                    bb_u32(b, (uint32_t)src->imm);
                    return true;
                }
                if (w == 2u) {
                    bb_u8(b, 0x66u);
                    emit_rex(b, false, false, false, dst->reg >= 8u, false);
                    bb_u8(b, (uint8_t)(0xB8u + (dst->reg & 7u)));
                    bb_u16(b, (uint16_t)src->imm);
                    return true;
                }
                emit_rex(b, false, false, false, dst->reg >= 8u, dst->reg >= 4u);
                bb_u8(b, (uint8_t)(0xB0u + (dst->reg & 7u)));
                bb_u8(b, (uint8_t)src->imm);
                return true;
            }
            if (dst->kind == OC_MOP_GPR && src->kind == OC_MOP_MEM) {
                uint8_t w = dst->width;
                if (w == 2u) bb_u8(b, 0x66u);
                emit_rex_for_mem(b, w == 8u, dst->reg, src, w == 1u && dst->reg >= 4u);
                bb_u8(b, w == 1u ? 0x8Au : 0x8Bu);
                emit_modrm_mem(st, dst->reg, src);
                return true;
            }
            if (dst->kind == OC_MOP_MEM && src->kind == OC_MOP_GPR) {
                uint8_t w = src->width;
                if (w == 2u) bb_u8(b, 0x66u);
                emit_rex_for_mem(b, w == 8u, src->reg, dst, w == 1u && src->reg >= 4u);
                bb_u8(b, w == 1u ? 0x88u : 0x89u);
                emit_modrm_mem(st, src->reg, dst);
                return true;
            }
            if (dst->kind == OC_MOP_MEM && src->kind == OC_MOP_IMM) {
                uint8_t w = dst->width > 0 ? dst->width : 8u;
                if (w == 2u) bb_u8(b, 0x66u);
                emit_rex_for_mem(b, w == 8u, 0u, dst, false);
                bb_u8(b, w == 1u ? 0xC6u : 0xC7u);
                emit_modrm_mem(st, 0u, dst);
                if (w == 1u) bb_u8(b, (uint8_t)src->imm);
                else if (w == 2u) bb_u16(b, (uint16_t)src->imm);
                else bb_u32(b, (uint32_t)(int32_t)src->imm);
                return true;
            }
            return false;
        }

        case OC_M_MOVABS:
            if (nops != 2u || ops[0].kind != OC_MOP_GPR || ops[1].kind != OC_MOP_IMM) return false;
            emit_rex(b, true, false, false, ops[0].reg >= 8u, false);
            bb_u8(b, (uint8_t)(0xB8u + (ops[0].reg & 7u)));
            bb_u64(b, (uint64_t)ops[1].imm);
            return true;

        case OC_M_MOVSXD:
            if (nops != 2u || ops[0].kind != OC_MOP_GPR) return false;
            if (ops[1].kind == OC_MOP_GPR) {
                emit_rex(b, true, ops[0].reg >= 8u, false, ops[1].reg >= 8u, false);
                bb_u8(b, 0x63u);
                emit_modrm_rr(b, ops[0].reg, ops[1].reg);
                return true;
            }
            if (ops[1].kind == OC_MOP_MEM) {
                emit_rex_for_mem(b, true, ops[0].reg, &ops[1], false);
                bb_u8(b, 0x63u);
                emit_modrm_mem(st, ops[0].reg, &ops[1]);
                return true;
            }
            return false;

        case OC_M_MOVSX:
        case OC_M_MOVZX: {
            if (nops != 2u || ops[0].kind != OC_MOP_GPR) return false;
            bool is_sx = (inst->op == OC_M_MOVSX);
            uint8_t sw = ops[1].width > 0 ? ops[1].width : 1u;
            uint8_t op2 = is_sx ? (sw == 1u ? 0xBEu : 0xBFu) : (sw == 1u ? 0xB6u : 0xB7u);
            if (ops[1].kind == OC_MOP_GPR) {
                bool force = (sw == 1u && ops[1].reg >= 4u);
                emit_rex(b, ops[0].width == 8u, ops[0].reg >= 8u, false, ops[1].reg >= 8u, force);
                bb_u8(b, 0x0Fu);
                bb_u8(b, op2);
                emit_modrm_rr(b, ops[0].reg, ops[1].reg);
                return true;
            }
            if (ops[1].kind == OC_MOP_MEM) {
                emit_rex_for_mem(b, ops[0].width == 8u, ops[0].reg, &ops[1], false);
                bb_u8(b, 0x0Fu);
                bb_u8(b, op2);
                emit_modrm_mem(st, ops[0].reg, &ops[1]);
                return true;
            }
            return false;
        }

        case OC_M_LEA:
            if (nops != 2u || ops[0].kind != OC_MOP_GPR || ops[1].kind != OC_MOP_MEM) return false;
            emit_rex_for_mem(b, ops[0].width == 8u, ops[0].reg, &ops[1], false);
            bb_u8(b, 0x8Du);
            emit_modrm_mem(st, ops[0].reg, &ops[1]);
            return true;

        /* ALU */
        case OC_M_ADD: return nops == 2u && encode_alu_op(st, 0u, &ops[0], &ops[1]);
        case OC_M_OR:  return nops == 2u && encode_alu_op(st, 1u, &ops[0], &ops[1]);
        case OC_M_AND: return nops == 2u && encode_alu_op(st, 4u, &ops[0], &ops[1]);
        case OC_M_SUB: return nops == 2u && encode_alu_op(st, 5u, &ops[0], &ops[1]);
        case OC_M_XOR: return nops == 2u && encode_alu_op(st, 6u, &ops[0], &ops[1]);
        case OC_M_CMP: return nops == 2u && encode_alu_op(st, 7u, &ops[0], &ops[1]);

        case OC_M_TEST: {
            if (nops != 2u || ops[0].kind != OC_MOP_GPR || ops[1].kind != OC_MOP_GPR) return false;
            uint8_t w = ops[0].width;
            if (w == 2u) bb_u8(b, 0x66u);
            emit_rex(b, w == 8u, ops[1].reg >= 8u, false, ops[0].reg >= 8u,
                     w == 1u && (ops[0].reg >= 4u || ops[1].reg >= 4u));
            bb_u8(b, w == 1u ? 0x84u : 0x85u);
            emit_modrm_rr(b, ops[1].reg, ops[0].reg);
            return true;
        }

        case OC_M_IMUL:
            if (nops == 2u && ops[0].kind == OC_MOP_GPR && ops[1].kind == OC_MOP_GPR) {
                emit_rex(b, ops[0].width == 8u, ops[0].reg >= 8u, false, ops[1].reg >= 8u, false);
                bb_u8(b, 0x0Fu);
                bb_u8(b, 0xAFu);
                emit_modrm_rr(b, ops[0].reg, ops[1].reg);
                return true;
            }
            if (nops == 3u && ops[0].kind == OC_MOP_GPR && ops[1].kind == OC_MOP_GPR &&
                ops[2].kind == OC_MOP_IMM) {
                emit_rex(b, ops[0].width == 8u, ops[0].reg >= 8u, false, ops[1].reg >= 8u, false);
                if (ops[2].imm >= -128 && ops[2].imm <= 127) {
                    bb_u8(b, 0x6Bu);
                    emit_modrm_rr(b, ops[0].reg, ops[1].reg);
                    bb_u8(b, (uint8_t)(int8_t)ops[2].imm);
                } else {
                    bb_u8(b, 0x69u);
                    emit_modrm_rr(b, ops[0].reg, ops[1].reg);
                    bb_u32(b, (uint32_t)(int32_t)ops[2].imm);
                }
                return true;
            }
            return false;

        case OC_M_SHL:
        case OC_M_SHR:
        case OC_M_SAR: {
            if (nops != 2u || ops[0].kind != OC_MOP_GPR) return false;
            uint8_t ext = (inst->op == OC_M_SHL) ? 4u : (inst->op == OC_M_SHR ? 5u : 7u);
            uint8_t w = ops[0].width;
            if (w == 2u) bb_u8(b, 0x66u);
            emit_rex(b, w == 8u, false, false, ops[0].reg >= 8u, w == 1u && ops[0].reg >= 4u);
            if (ops[1].kind == OC_MOP_IMM) {
                bb_u8(b, w == 1u ? 0xC0u : 0xC1u);
                emit_modrm_rr(b, ext, ops[0].reg);
                bb_u8(b, (uint8_t)ops[1].imm);
                return true;
            }
            if (ops[1].kind == OC_MOP_GPR && ops[1].reg == 1u && ops[1].width == 1u) {
                bb_u8(b, w == 1u ? 0xD2u : 0xD3u);
                emit_modrm_rr(b, ext, ops[0].reg);
                return true;
            }
            return false;
        }

        /* SSE2 moves */
        case OC_M_MOVSS:
        case OC_M_MOVSD:
        case OC_M_MOVDQU:
        case OC_M_MOVUPD: {
            if (nops != 2u) return false;
            uint8_t pfx = (inst->op == OC_M_MOVSD) ? 0xF2u
                        : (inst->op == OC_M_MOVUPD) ? 0x66u : 0xF3u;
            uint8_t op_ld = (inst->op == OC_M_MOVDQU) ? 0x6Fu : 0x10u;
            uint8_t op_st = (inst->op == OC_M_MOVDQU) ? 0x7Fu : 0x11u;
            bb_u8(b, pfx);
            if (ops[0].kind == OC_MOP_XMM && ops[1].kind == OC_MOP_XMM) {
                emit_rex(b, false, ops[0].reg >= 8u, false, ops[1].reg >= 8u, false);
                bb_u8(b, 0x0Fu); bb_u8(b, op_ld);
                emit_modrm_rr(b, ops[0].reg, ops[1].reg);
                return true;
            }
            if (ops[0].kind == OC_MOP_XMM && ops[1].kind == OC_MOP_MEM) {
                emit_rex_for_mem(b, false, ops[0].reg, &ops[1], false);
                bb_u8(b, 0x0Fu); bb_u8(b, op_ld);
                emit_modrm_mem(st, ops[0].reg, &ops[1]);
                return true;
            }
            if (ops[0].kind == OC_MOP_MEM && ops[1].kind == OC_MOP_XMM) {
                emit_rex_for_mem(b, false, ops[1].reg, &ops[0], false);
                bb_u8(b, 0x0Fu); bb_u8(b, op_st);
                emit_modrm_mem(st, ops[1].reg, &ops[0]);
                return true;
            }
            return false;
        }

        case OC_M_MOVD:
            if (nops != 2u) return false;
            bb_u8(b, 0x66u);
            if (ops[0].kind == OC_MOP_XMM && ops[1].kind == OC_MOP_GPR) {
                emit_rex(b, false, ops[0].reg >= 8u, false, ops[1].reg >= 8u, false);
                bb_u8(b, 0x0Fu); bb_u8(b, 0x6Eu);
                emit_modrm_rr(b, ops[0].reg, ops[1].reg);
                return true;
            }
            if (ops[0].kind == OC_MOP_GPR && ops[1].kind == OC_MOP_XMM) {
                emit_rex(b, false, ops[1].reg >= 8u, false, ops[0].reg >= 8u, false);
                bb_u8(b, 0x0Fu); bb_u8(b, 0x7Eu);
                emit_modrm_rr(b, ops[1].reg, ops[0].reg);
                return true;
            }
            return false;

        case OC_M_PSRLDQ:
            if (nops != 2u || ops[0].kind != OC_MOP_XMM || ops[1].kind != OC_MOP_IMM) return false;
            bb_u8(b, 0x66u);
            emit_rex(b, false, false, false, ops[0].reg >= 8u, false);
            bb_u8(b, 0x0Fu); bb_u8(b, 0x73u);
            emit_modrm_rr(b, 3u, ops[0].reg);
            bb_u8(b, (uint8_t)ops[1].imm);
            return true;

        /* General SSE2 2-op */
        case OC_M_ADDSS:    return nops == 2u && encode_sse2_2op(st, 0xF3u, 0x58u, false, &ops[0], &ops[1]);
        case OC_M_SUBSS:    return nops == 2u && encode_sse2_2op(st, 0xF3u, 0x5Cu, false, &ops[0], &ops[1]);
        case OC_M_MULSS:    return nops == 2u && encode_sse2_2op(st, 0xF3u, 0x59u, false, &ops[0], &ops[1]);
        case OC_M_DIVSS:    return nops == 2u && encode_sse2_2op(st, 0xF3u, 0x5Eu, false, &ops[0], &ops[1]);
        case OC_M_ADDSD:    return nops == 2u && encode_sse2_2op(st, 0xF2u, 0x58u, false, &ops[0], &ops[1]);
        case OC_M_SUBSD:    return nops == 2u && encode_sse2_2op(st, 0xF2u, 0x5Cu, false, &ops[0], &ops[1]);
        case OC_M_MULSD:    return nops == 2u && encode_sse2_2op(st, 0xF2u, 0x59u, false, &ops[0], &ops[1]);
        case OC_M_DIVSD:    return nops == 2u && encode_sse2_2op(st, 0xF2u, 0x5Eu, false, &ops[0], &ops[1]);
        case OC_M_ADDPS:    return nops == 2u && encode_sse2_2op(st, 0x00u, 0x58u, false, &ops[0], &ops[1]);
        case OC_M_SUBPS:    return nops == 2u && encode_sse2_2op(st, 0x00u, 0x5Cu, false, &ops[0], &ops[1]);
        case OC_M_MULPS:    return nops == 2u && encode_sse2_2op(st, 0x00u, 0x59u, false, &ops[0], &ops[1]);
        case OC_M_ADDPD:    return nops == 2u && encode_sse2_2op(st, 0x66u, 0x58u, false, &ops[0], &ops[1]);
        case OC_M_SUBPD:    return nops == 2u && encode_sse2_2op(st, 0x66u, 0x5Cu, false, &ops[0], &ops[1]);
        case OC_M_MULPD:    return nops == 2u && encode_sse2_2op(st, 0x66u, 0x59u, false, &ops[0], &ops[1]);
        case OC_M_PADDD:    return nops == 2u && encode_sse2_2op(st, 0x66u, 0xFEu, false, &ops[0], &ops[1]);
        case OC_M_PSUBD:    return nops == 2u && encode_sse2_2op(st, 0x66u, 0xFAu, false, &ops[0], &ops[1]);
        case OC_M_PXOR:     return nops == 2u && encode_sse2_2op(st, 0x66u, 0xEFu, false, &ops[0], &ops[1]);
        case OC_M_XORPS:    return nops == 2u && encode_sse2_2op(st, 0x00u, 0x57u, false, &ops[0], &ops[1]);
        case OC_M_XORPD:    return nops == 2u && encode_sse2_2op(st, 0x66u, 0x57u, false, &ops[0], &ops[1]);
        case OC_M_MOVHLPS:  return nops == 2u && encode_sse2_2op(st, 0x00u, 0x12u, false, &ops[0], &ops[1]);
        case OC_M_UNPCKLPD: return nops == 2u && encode_sse2_2op(st, 0x66u, 0x14u, false, &ops[0], &ops[1]);
        case OC_M_UNPCKHPD: return nops == 2u && encode_sse2_2op(st, 0x66u, 0x15u, false, &ops[0], &ops[1]);
        case OC_M_UCOMISS:  return nops == 2u && encode_sse2_2op(st, 0x00u, 0x2Eu, false, &ops[0], &ops[1]);
        case OC_M_UCOMISD:  return nops == 2u && encode_sse2_2op(st, 0x66u, 0x2Eu, false, &ops[0], &ops[1]);
        case OC_M_CVTSS2SD: return nops == 2u && encode_sse2_2op(st, 0xF3u, 0x5Au, false, &ops[0], &ops[1]);
        case OC_M_CVTSD2SS: return nops == 2u && encode_sse2_2op(st, 0xF2u, 0x5Au, false, &ops[0], &ops[1]);
        case OC_M_CVTSI2SS: return nops == 2u && encode_sse2_2op(st, 0xF3u, 0x2Au, true,  &ops[0], &ops[1]);
        case OC_M_CVTSI2SD: return nops == 2u && encode_sse2_2op(st, 0xF2u, 0x2Au, true,  &ops[0], &ops[1]);
        case OC_M_CVTTSS2SI:return nops == 2u && encode_sse2_2op(st, 0xF3u, 0x2Cu, true,  &ops[0], &ops[1]);
        case OC_M_CVTTSD2SI:return nops == 2u && encode_sse2_2op(st, 0xF2u, 0x2Cu, true,  &ops[0], &ops[1]);

        /* SSE2 3-op shuffles */
        case OC_M_PSHUFD:
            if (nops != 3u || ops[0].kind != OC_MOP_XMM || ops[1].kind != OC_MOP_XMM ||
                ops[2].kind != OC_MOP_IMM) return false;
            bb_u8(b, 0x66u);
            emit_rex(b, false, ops[0].reg >= 8u, false, ops[1].reg >= 8u, false);
            bb_u8(b, 0x0Fu); bb_u8(b, 0x70u);
            emit_modrm_rr(b, ops[0].reg, ops[1].reg);
            bb_u8(b, (uint8_t)ops[2].imm);
            return true;

        case OC_M_SHUFPS:
            if (nops != 3u || ops[0].kind != OC_MOP_XMM || ops[1].kind != OC_MOP_XMM ||
                ops[2].kind != OC_MOP_IMM) return false;
            emit_rex(b, false, ops[0].reg >= 8u, false, ops[1].reg >= 8u, false);
            bb_u8(b, 0x0Fu); bb_u8(b, 0xC6u);
            emit_modrm_rr(b, ops[0].reg, ops[1].reg);
            bb_u8(b, (uint8_t)ops[2].imm);
            return true;
    }

    return false;
}

/* =========================================================================
 * Native PE/COFF x86-64 Writer (.obj for Win64)
 * ========================================================================= */

static void coff_write_sym_name(ByteBuf *out, ByteBuf *strtab, const char *name) {
    size_t len = strlen(name);
    if (len <= 8u) {
        bb_bytes(out, name, len);
        bb_zeros(out, 8u - len);
    } else {
        uint32_t off = (uint32_t)(strtab->len + 4u);
        bb_u32(out, 0u);
        bb_u32(out, off);
        bb_bytes(strtab, name, len + 1u);
    }
}

static bool write_coff_x64(ObjState *st, const char *obj_path) {
    typedef struct { uint32_t va; uint32_t sym; uint16_t type; } CoffReloc;
    CoffReloc *relocs = NULL;
    size_t reloc_count = 0, reloc_cap = 0;

    for (size_t i = 0; i < st->fixup_count; i++) {
        const ObjFixup *fx = &st->fixups[i];
        ObjSym *sym = &st->syms[fx->sym_idx];

        if (sym->defined && sym->section == SEC_TEXT && !sym->is_global) {
            int32_t rel = (int32_t)sym->offset - (int32_t)(fx->patch_off + 4u) + fx->addend;
            bb_patch_i32(&st->text, fx->patch_off, rel);
            continue;
        }
        if (sym->defined && sym->section == SEC_TEXT && fx->kind == REL_PLT32) {
            int32_t rel = (int32_t)sym->offset - (int32_t)(fx->patch_off + 4u) + fx->addend;
            bb_patch_i32(&st->text, fx->patch_off, rel);
            continue;
        }

        sym->used_in_reloc = true;
        if (fx->addend != 0) {
            bb_patch_i32(&st->text, fx->patch_off, fx->addend);
        }
        if (reloc_count >= reloc_cap) {
            reloc_cap = reloc_cap == 0 ? 32u : reloc_cap * 2u;
            relocs = (CoffReloc *)realloc(relocs, reloc_cap * sizeof(CoffReloc));
            OC_ASSERT(relocs != NULL);
        }
        relocs[reloc_count++] = (CoffReloc){
            .va = fx->patch_off,
            .sym = (uint32_t)fx->sym_idx,
            .type = 0x0004u /* IMAGE_REL_AMD64_REL32 */
        };
    }

    bool has_rodata = (st->rodata.len > 0);
    uint16_t num_sections = has_rodata ? 2u : 1u;

    ByteBuf symtab, strtab;
    bb_init(&symtab);
    bb_init(&strtab);
    uint32_t num_syms = 0;

    coff_write_sym_name(&symtab, &strtab, ".text");
    bb_u32(&symtab, 0u); bb_u16(&symtab, 1u); bb_u16(&symtab, 0u); bb_u8(&symtab, 3u); bb_u8(&symtab, 0u);
    num_syms++;
    if (has_rodata) {
        coff_write_sym_name(&symtab, &strtab, ".rdata");
        bb_u32(&symtab, 0u); bb_u16(&symtab, 2u); bb_u16(&symtab, 0u); bb_u8(&symtab, 3u); bb_u8(&symtab, 0u);
        num_syms++;
    }

    for (size_t i = 0; i < st->sym_count; i++) {
        ObjSym *s = &st->syms[i];
        if (!s->is_global && !s->used_in_reloc) continue;
        s->obj_sym_idx = num_syms++;
        coff_write_sym_name(&symtab, &strtab, s->name);
        uint32_t val = s->defined ? s->offset : 0u;
        uint16_t sec_num = 0u;
        if (s->defined) sec_num = (s->section == SEC_RODATA) ? 2u : 1u;
        uint16_t sym_type = s->is_func ? 0x0020u : 0u;
        uint8_t sclass = (s->is_global || !s->defined) ? 2u : 3u;
        bb_u32(&symtab, val);
        bb_u16(&symtab, sec_num);
        bb_u16(&symtab, sym_type);
        bb_u8(&symtab, sclass);
        bb_u8(&symtab, 0u);
    }

    for (size_t i = 0; i < reloc_count; i++) {
        relocs[i].sym = st->syms[relocs[i].sym].obj_sym_idx;
    }

    bool reloc_ovfl = (reloc_count >= 0xFFFFu);
    size_t stored_relocs = reloc_ovfl ? (reloc_count + 1u) : reloc_count;
    uint32_t hdr_size = 20u + (uint32_t)num_sections * 40u;
    uint32_t text_off = hdr_size;
    uint32_t text_sz = (uint32_t)st->text.len;
    uint32_t rodata_off = text_off + text_sz;
    uint32_t rodata_sz = (uint32_t)st->rodata.len;
    uint32_t reloc_off = rodata_off + rodata_sz;
    uint32_t symtab_off = reloc_off + (uint32_t)(stored_relocs * 10u);

    ByteBuf out;
    bb_init(&out);

    /* IMAGE_FILE_HEADER (20 bytes) */
    bb_u16(&out, 0x8664u);
    bb_u16(&out, num_sections);
    bb_u32(&out, 0u);
    bb_u32(&out, symtab_off);
    bb_u32(&out, num_syms);
    bb_u16(&out, 0u);
    bb_u16(&out, 0u);

    /* Section 1: .text */
    bb_bytes(&out, ".text\0\0\0", 8u);
    bb_u32(&out, 0u);
    bb_u32(&out, 0u);
    bb_u32(&out, text_sz);
    bb_u32(&out, text_sz > 0 ? text_off : 0u);
    bb_u32(&out, reloc_count > 0 ? reloc_off : 0u);
    bb_u32(&out, 0u);
    bb_u16(&out, reloc_ovfl ? 0xFFFFu : (uint16_t)reloc_count);
    bb_u16(&out, 0u);
    bb_u32(&out, 0x60500020u | (reloc_ovfl ? 0x01000000u : 0u));

    /* Section 2: .rdata */
    if (has_rodata) {
        bb_bytes(&out, ".rdata\0\0", 8u);
        bb_u32(&out, 0u);
        bb_u32(&out, 0u);
        bb_u32(&out, rodata_sz);
        bb_u32(&out, rodata_off);
        bb_u32(&out, 0u);
        bb_u32(&out, 0u);
        bb_u16(&out, 0u);
        bb_u16(&out, 0u);
        bb_u32(&out, 0x40400040u);
    }

    bb_bytes(&out, st->text.data, st->text.len);
    if (has_rodata) {
        bb_bytes(&out, st->rodata.data, st->rodata.len);
    }

    if (reloc_ovfl) {
        bb_u32(&out, (uint32_t)stored_relocs);
        bb_u32(&out, 0u);
        bb_u16(&out, 0u);
    }
    for (size_t i = 0; i < reloc_count; i++) {
        bb_u32(&out, relocs[i].va);
        bb_u32(&out, relocs[i].sym);
        bb_u16(&out, relocs[i].type);
    }

    bb_bytes(&out, symtab.data, symtab.len);
    bb_u32(&out, (uint32_t)(strtab.len + 4u));
    bb_bytes(&out, strtab.data, strtab.len);

    FILE *fp = fopen(obj_path, "wb");
    bool ok = (fp != NULL && fwrite(out.data, 1u, out.len, fp) == out.len);
    if (fp != NULL && fclose(fp) != 0) ok = false;

    if (!ok && st->diag != NULL) {
        oc_diag_report(st->diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                       "failed writing COFF object file '%s'", obj_path);
    }

    free(relocs);
    bb_free(&symtab);
    bb_free(&strtab);
    bb_free(&out);
    return ok;
}

/* =========================================================================
 * Native ELF64 x86-64 Writer (.o for System V AMD64)
 * ========================================================================= */

static uint32_t elf_str_add(ByteBuf *strtab, const char *s) {
    uint32_t off = (uint32_t)strtab->len;
    bb_bytes(strtab, s, strlen(s) + 1u);
    return off;
}

static void elf_emit_shdr(ByteBuf *out, uint32_t name, uint32_t type, uint64_t flags,
                          uint64_t off, uint64_t size, uint32_t link, uint32_t info,
                          uint64_t align, uint64_t entsize) {
    bb_u32(out, name);
    bb_u32(out, type);
    bb_u64(out, flags);
    bb_u64(out, 0u);
    bb_u64(out, off);
    bb_u64(out, size);
    bb_u32(out, link);
    bb_u32(out, info);
    bb_u64(out, align);
    bb_u64(out, entsize);
}

static void elf_emit_sym(ByteBuf *out, uint32_t name, uint8_t bind, uint8_t type,
                         uint16_t shndx, uint64_t val, uint64_t size) {
    bb_u32(out, name);
    bb_u8(out, (uint8_t)(((unsigned)bind << 4u) | (type & 0xFu)));
    bb_u8(out, 0u);
    bb_u16(out, shndx);
    bb_u64(out, val);
    bb_u64(out, size);
}

static bool write_elf64_x64(ObjState *st, const char *obj_path) {
    typedef struct { uint64_t off; size_t sym; uint32_t type; int64_t addend; } ElfRel;
    ElfRel *rels = NULL;
    size_t rel_count = 0, rel_cap = 0;

    for (size_t i = 0; i < st->fixup_count; i++) {
        const ObjFixup *fx = &st->fixups[i];
        ObjSym *sym = &st->syms[fx->sym_idx];

        if (sym->defined && sym->section == SEC_TEXT && (!sym->is_global || fx->kind == REL_PLT32)) {
            int32_t rel = (int32_t)sym->offset - (int32_t)(fx->patch_off + 4u) + fx->addend;
            bb_patch_i32(&st->text, fx->patch_off, rel);
            continue;
        }
        sym->used_in_reloc = true;
        if (rel_count >= rel_cap) {
            rel_cap = rel_cap == 0 ? 32u : rel_cap * 2u;
            rels = (ElfRel *)realloc(rels, rel_cap * sizeof(ElfRel));
            OC_ASSERT(rels != NULL);
        }
        rels[rel_count++] = (ElfRel){
            .off = fx->patch_off,
            .sym = fx->sym_idx,
            .type = (fx->kind == REL_PLT32) ? 4u : 2u,
            .addend = (int64_t)fx->addend - 4
        };
    }

    ByteBuf shstrtab, strtab, symtab, rela;
    bb_init(&shstrtab);
    bb_init(&strtab);
    bb_init(&symtab);
    bb_init(&rela);

    bb_u8(&shstrtab, 0u);
    bb_u8(&strtab, 0u);

    uint32_t sh_text = elf_str_add(&shstrtab, ".text");
    uint32_t sh_rodata = elf_str_add(&shstrtab, ".rodata");
    uint32_t sh_rela = elf_str_add(&shstrtab, ".rela.text");
    uint32_t sh_symtab = elf_str_add(&shstrtab, ".symtab");
    uint32_t sh_strtab = elf_str_add(&shstrtab, ".strtab");
    uint32_t sh_shstrtab = elf_str_add(&shstrtab, ".shstrtab");
    uint32_t sh_gnustack = elf_str_add(&shstrtab, ".note.GNU-stack");

    uint32_t sym_idx = 0;
    elf_emit_sym(&symtab, 0u, 0u, 0u, 0u, 0u, 0u); sym_idx++;
    elf_emit_sym(&symtab, 0u, 0u, 3u, 1u, 0u, 0u); sym_idx++;
    elf_emit_sym(&symtab, 0u, 0u, 3u, 2u, 0u, 0u); sym_idx++;

    for (size_t i = 0; i < st->sym_count; i++) {
        ObjSym *s = &st->syms[i];
        if (!s->defined || s->is_global || !s->used_in_reloc) continue;
        s->obj_sym_idx = sym_idx++;
        uint32_t noff = elf_str_add(&strtab, s->name);
        uint16_t shndx = (s->section == SEC_RODATA) ? 2u : 1u;
        elf_emit_sym(&symtab, noff, 0u, 0u, shndx, s->offset, 0u);
    }

    uint32_t first_global = sym_idx;

    for (size_t i = 0; i < st->sym_count; i++) {
        ObjSym *s = &st->syms[i];
        if (!s->is_global && s->defined) continue;
        if (!s->is_global && !s->used_in_reloc) continue;
        s->obj_sym_idx = sym_idx++;
        uint32_t noff = elf_str_add(&strtab, s->name);
        uint16_t shndx = s->defined ? (s->section == SEC_RODATA ? 2u : 1u) : 0u;
        uint8_t stype = s->is_func ? 2u : 0u;
        elf_emit_sym(&symtab, noff, 1u, stype, shndx, s->defined ? s->offset : 0u, 0u);
    }

    for (size_t i = 0; i < rel_count; i++) {
        uint64_t r_info = ((uint64_t)st->syms[rels[i].sym].obj_sym_idx << 32u) | (uint64_t)rels[i].type;
        bb_u64(&rela, rels[i].off);
        bb_u64(&rela, r_info);
        bb_u64(&rela, (uint64_t)rels[i].addend);
    }

    ByteBuf out;
    bb_init(&out);
    bb_zeros(&out, 64u);

    while (out.len % 16u != 0u) bb_u8(&out, 0u);
    uint64_t off_text = out.len;
    bb_bytes(&out, st->text.data, st->text.len);

    while (out.len % 8u != 0u) bb_u8(&out, 0u);
    uint64_t off_rodata = out.len;
    bb_bytes(&out, st->rodata.data, st->rodata.len);

    while (out.len % 8u != 0u) bb_u8(&out, 0u);
    uint64_t off_rela = out.len;
    bb_bytes(&out, rela.data, rela.len);

    while (out.len % 8u != 0u) bb_u8(&out, 0u);
    uint64_t off_symtab = out.len;
    bb_bytes(&out, symtab.data, symtab.len);

    uint64_t off_strtab = out.len;
    bb_bytes(&out, strtab.data, strtab.len);

    uint64_t off_shstrtab = out.len;
    bb_bytes(&out, shstrtab.data, shstrtab.len);

    while (out.len % 8u != 0u) bb_u8(&out, 0u);
    uint64_t off_shdrs = out.len;

    elf_emit_shdr(&out, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
    elf_emit_shdr(&out, sh_text, 1u, 6u, off_text, st->text.len, 0u, 0u, 16u, 0u);
    elf_emit_shdr(&out, sh_rodata, 1u, 2u, off_rodata, st->rodata.len, 0u, 0u, 8u, 0u);
    elf_emit_shdr(&out, sh_rela, 4u, 0x40u, off_rela, rela.len, 4u, 1u, 8u, 24u);
    elf_emit_shdr(&out, sh_symtab, 2u, 0u, off_symtab, symtab.len, 5u, first_global, 8u, 24u);
    elf_emit_shdr(&out, sh_strtab, 3u, 0u, off_strtab, strtab.len, 0u, 0u, 1u, 0u);
    elf_emit_shdr(&out, sh_shstrtab, 3u, 0u, off_shstrtab, shstrtab.len, 0u, 0u, 1u, 0u);
    elf_emit_shdr(&out, sh_gnustack, 1u, 0u, off_shdrs, 0u, 0u, 0u, 1u, 0u);

    ByteBuf ehdr;
    bb_init(&ehdr);
    bb_u8(&ehdr, 0x7Fu); bb_u8(&ehdr, 'E'); bb_u8(&ehdr, 'L'); bb_u8(&ehdr, 'F');
    bb_u8(&ehdr, 2u);
    bb_u8(&ehdr, 1u);
    bb_u8(&ehdr, 1u);
    bb_zeros(&ehdr, 9u);
    bb_u16(&ehdr, 1u);
    bb_u16(&ehdr, 62u);
    bb_u32(&ehdr, 1u);
    bb_u64(&ehdr, 0u);
    bb_u64(&ehdr, 0u);
    bb_u64(&ehdr, off_shdrs);
    bb_u32(&ehdr, 0u);
    bb_u16(&ehdr, 64u);
    bb_u16(&ehdr, 0u);
    bb_u16(&ehdr, 0u);
    bb_u16(&ehdr, 64u);
    bb_u16(&ehdr, 8u);
    bb_u16(&ehdr, 6u);
    memcpy(out.data, ehdr.data, 64u);

    FILE *fp = fopen(obj_path, "wb");
    bool ok = (fp != NULL && fwrite(out.data, 1u, out.len, fp) == out.len);
    if (fp != NULL && fclose(fp) != 0) ok = false;

    if (!ok && st->diag != NULL) {
        oc_diag_report(st->diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                       "failed writing ELF64 object file '%s'", obj_path);
    }

    free(rels);
    bb_free(&ehdr);
    bb_free(&shstrtab);
    bb_free(&strtab);
    bb_free(&symtab);
    bb_free(&rela);
    bb_free(&out);
    return ok;
}

/* =========================================================================
 * Public Entry Points
 * ========================================================================= */

bool oc_x64_emit_object(const OcMachModule *mach, OcTargetKind target,
                        const char *obj_path, OcDiagEngine *diag) {
    OC_ASSERT(mach != NULL && obj_path != NULL);

    ObjState st;
    memset(&st, 0, sizeof(st));
    bb_init(&st.text);
    bb_init(&st.rodata);
    st.cur_sec = SEC_TEXT;
    st.diag = diag;

    st.sym_count = mach->sym_count;
    if (st.sym_count > 0u) {
        st.syms = (ObjSym *)calloc(st.sym_count, sizeof(ObjSym));
        OC_ASSERT(st.syms != NULL);
        for (size_t i = 0; i < st.sym_count; i++) {
            st.syms[i].name = mach->syms[i].data != NULL ? mach->syms[i].data : "";
        }
    }

    for (size_t i = 0; i < mach->inst_count && !st.had_error; i++) {
        const OcMachInst *inst = &mach->insts[i];
        if (inst->removed) continue;
        if (!encode_mach_inst(&st, inst)) {
            if (diag != NULL) {
                oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                               "internal x86-64 encoder: unsupported machine instruction (opcode %d)",
                               (int)inst->op);
            }
            st.had_error = true;
        }
    }

    bool ok = false;
    if (!st.had_error) {
        if (target == OC_TARGET_WIN64) {
            ok = write_coff_x64(&st, obj_path);
        } else {
            ok = write_elf64_x64(&st, obj_path);
        }
    }

    free(st.syms);
    free(st.fixups);
    bb_free(&st.text);
    bb_free(&st.rodata);
    return ok;
}

bool oc_x64_assemble_to_object(OcStr asm_text, OcTargetKind target,
                               const char *obj_path, OcDiagEngine *diag) {
    OC_ASSERT(obj_path != NULL);
    OcMachModule mach;
    bool ok = oc_x64_mach_parse_asm(asm_text, target, &mach, diag);
    if (ok) {
        ok = oc_x64_emit_object(&mach, target, obj_path, diag);
    }
    oc_mach_module_destroy(&mach);
    return ok;
}
