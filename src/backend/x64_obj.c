#include "backend/x64_obj.h"

#include <ctype.h>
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
 * Assembler Symbol, Relocation & Operand Structures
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
    char *name;
    AsmSection section;
    uint32_t offset;
    bool defined;
    bool is_global;
    bool is_extern;
    bool is_func;
    bool used_in_reloc;
    uint32_t obj_sym_idx;
} AsmSym;

typedef struct {
    AsmSection section;
    uint32_t patch_off;
    size_t sym_idx;
    AsmRelKind kind;
    int32_t addend;
} AsmFixup;

typedef struct {
    ByteBuf text;
    ByteBuf rodata;
    AsmSection cur_sec;

    AsmSym *syms;
    size_t sym_count;
    size_t sym_cap;

    AsmFixup *fixups;
    size_t fixup_count;
    size_t fixup_cap;

    OcDiagEngine *diag;
    bool had_error;
} AsmState;

static size_t sym_intern(AsmState *st, OcStr name) {
    for (size_t i = 0; i < st->sym_count; i++) {
        if (strlen(st->syms[i].name) == name.len &&
            memcmp(st->syms[i].name, name.data, name.len) == 0) {
            return i;
        }
    }
    if (st->sym_count >= st->sym_cap) {
        size_t nc = st->sym_cap == 0 ? 64u : st->sym_cap * 2u;
        st->syms = (AsmSym *)realloc(st->syms, nc * sizeof(AsmSym));
        OC_ASSERT(st->syms != NULL);
        st->sym_cap = nc;
    }
    size_t id = st->sym_count++;
    memset(&st->syms[id], 0, sizeof(AsmSym));
    st->syms[id].name = (char *)malloc(name.len + 1u);
    OC_ASSERT(st->syms[id].name != NULL);
    memcpy(st->syms[id].name, name.data, name.len);
    st->syms[id].name[name.len] = '\0';
    return id;
}

static void add_fixup(AsmState *st, AsmSection sec, uint32_t patch_off,
                      size_t sym_idx, AsmRelKind kind, int32_t addend) {
    if (st->fixup_count >= st->fixup_cap) {
        size_t nc = st->fixup_cap == 0 ? 64u : st->fixup_cap * 2u;
        st->fixups = (AsmFixup *)realloc(st->fixups, nc * sizeof(AsmFixup));
        OC_ASSERT(st->fixups != NULL);
        st->fixup_cap = nc;
    }
    st->fixups[st->fixup_count++] = (AsmFixup){
        .section = sec,
        .patch_off = patch_off,
        .sym_idx = sym_idx,
        .kind = kind,
        .addend = addend
    };
}

/* --- Operand Parsing --- */

typedef enum {
    OP_NONE = 0,
    OP_GPR,
    OP_XMM,
    OP_IMM,
    OP_MEM,
    OP_LABEL
} OpKind;

typedef struct {
    OpKind kind;
    uint8_t reg;       /* 0..15 */
    uint8_t width;     /* 1, 2, 4, 8, 16 */
    int64_t imm;

    /* Memory operand */
    bool rip_rel;
    bool has_base;
    bool has_index;
    uint8_t base_reg;
    uint8_t index_reg;
    uint8_t scale;     /* 1, 2, 4, 8 */
    int32_t disp;
    OcStr sym_name;
} AsmOp;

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

static bool parse_int64(OcStr s, int64_t *out) {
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
    if (s.len - i > 2u && s.data[i] == '0' && (s.data[i + 1u] == 'x' || s.data[i + 1u] == 'X')) {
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
    return true;
}

static bool parse_operand(OcStr s, AsmOp *out) {
    memset(out, 0, sizeof(*out));
    s = trim_s(s);
    if (s.len == 0) return false;

    uint8_t reg = 0, w = 0;
    if (parse_gpr(s, &reg, &w)) {
        out->kind = OP_GPR;
        out->reg = reg;
        out->width = w;
        return true;
    }
    if (parse_xmm(s, &reg)) {
        out->kind = OP_XMM;
        out->reg = reg;
        out->width = 16u;
        return true;
    }

    int64_t iv = 0;
    if (parse_int64(s, &iv)) {
        out->kind = OP_IMM;
        out->imm = iv;
        return true;
    }

    /* Check for memory operand: optional `<size> ptr [...]` */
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
        out->kind = OP_MEM;
        out->width = mem_w;
        out->scale = 1u;
        OcStr inner = trim_s(oc_str_slice(rest, 1u, rest.len - 1u));

        /* Parse terms separated by '+' or '-' */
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

            /* Check `reg*scale` */
            size_t star = SIZE_MAX;
            for (size_t k = 0; k < term.len; k++) {
                if (term.data[k] == '*') { star = k; break; }
            }
            if (star != SIZE_MAX) {
                OcStr rpart = trim_s(oc_str_slice(term, 0u, star));
                OcStr spart = trim_s(oc_str_slice(term, star + 1u, term.len));
                int64_t sv = 1;
                if (!parse_gpr(rpart, &reg, &w) || !parse_int64(spart, &sv)) return false;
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
            if (parse_int64(term, &dv)) {
                out->disp += (int32_t)(sign * dv);
                continue;
            }

            /* Symbol name (e.g., `[rip + .Lstr_0]`) */
            out->sym_name = term;
        }
        return true;
    }

    /* Otherwise a label / symbol reference */
    out->kind = OP_LABEL;
    out->sym_name = s;
    return true;
}

/* =========================================================================
 * x86-64 Instruction Encoder
 * ========================================================================= */

static void emit_rex(ByteBuf *b, bool w, bool r, bool x, bool b_bit, bool force) {
    uint8_t rex = 0x40u | (w ? 8u : 0u) | (r ? 4u : 0u) | (x ? 2u : 0u) | (b_bit ? 1u : 0u);
    if (rex != 0x40u || force) {
        bb_u8(b, rex);
    }
}

static void emit_modrm_rr(ByteBuf *b, uint8_t reg, uint8_t rm) {
    bb_u8(b, (uint8_t)(0xC0u | ((reg & 7u) << 3u) | (rm & 7u)));
}

static void emit_modrm_mem(AsmState *st, uint8_t reg_field, const AsmOp *mem) {
    ByteBuf *b = &st->text;
    if (mem->rip_rel) {
        bb_u8(b, (uint8_t)(((reg_field & 7u) << 3u) | 5u));
        uint32_t patch = (uint32_t)b->len;
        bb_u32(b, 0u);
        size_t sid = sym_intern(st, mem->sym_name);
        add_fixup(st, SEC_TEXT, patch, sid, REL_PC32, mem->disp);
        return;
    }

    uint8_t base = mem->has_base ? mem->base_reg : 5u;
    bool need_sib = mem->has_index || ((base & 7u) == 4u) || !mem->has_base;

    uint8_t mod = 0;
    if (!mem->has_base) {
        mod = 0u; /* disp32 only */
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

static void emit_rex_for_mem(ByteBuf *b, bool w, uint8_t reg, const AsmOp *mem, bool force) {
    bool r = (reg >= 8u);
    bool x = (mem->has_index && mem->index_reg >= 8u);
    bool b_bit = (mem->has_base && mem->base_reg >= 8u);
    emit_rex(b, w, r, x, b_bit, force);
}

static bool encode_alu_op(AsmState *st, uint8_t alu_idx, const AsmOp *dst, const AsmOp *src) {
    /* alu_idx: 0=add, 1=or, 4=and, 5=sub, 6=xor, 7=cmp */
    ByteBuf *b = &st->text;

    if (dst->kind == OP_GPR && src->kind == OP_GPR) {
        uint8_t w = dst->width;
        if (w == 2u) bb_u8(b, 0x66u);
        bool force = (w == 1u && (dst->reg >= 4u || src->reg >= 4u));
        emit_rex(b, w == 8u, src->reg >= 8u, false, dst->reg >= 8u, force);
        bb_u8(b, (uint8_t)(((unsigned)alu_idx << 3u) | (w == 1u ? 0u : 1u)));
        emit_modrm_rr(b, src->reg, dst->reg);
        return true;
    }
    if (dst->kind == OP_GPR && src->kind == OP_IMM) {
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
    if (dst->kind == OP_MEM && src->kind == OP_IMM) {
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
    if (dst->kind == OP_GPR && src->kind == OP_MEM) {
        uint8_t w = dst->width;
        if (w == 2u) bb_u8(b, 0x66u);
        emit_rex_for_mem(b, w == 8u, dst->reg, src, false);
        bb_u8(b, (uint8_t)(((unsigned)alu_idx << 3u) | (w == 1u ? 2u : 3u)));
        emit_modrm_mem(st, dst->reg, src);
        return true;
    }
    return false;
}

static bool encode_instruction(AsmState *st, OcStr mnem, const AsmOp *ops, size_t nops) {
    ByteBuf *b = &st->text;

    /* 0-operand instructions */
    if (oc_str_eq_cstr(mnem, "ret")) { bb_u8(b, 0xC3u); return true; }
    if (oc_str_eq_cstr(mnem, "ud2")) { bb_u8(b, 0x0Fu); bb_u8(b, 0x0Bu); return true; }
    if (oc_str_eq_cstr(mnem, "cdq")) { bb_u8(b, 0x99u); return true; }
    if (oc_str_eq_cstr(mnem, "cqo")) { bb_u8(b, 0x48u); bb_u8(b, 0x99u); return true; }
    if (oc_str_eq_cstr(mnem, "nop")) { bb_u8(b, 0x90u); return true; }

    /* push / pop */
    if (oc_str_eq_cstr(mnem, "push") && nops == 1u && ops[0].kind == OP_GPR) {
        if (ops[0].reg >= 8u) bb_u8(b, 0x41u);
        bb_u8(b, (uint8_t)(0x50u + (ops[0].reg & 7u)));
        return true;
    }
    if (oc_str_eq_cstr(mnem, "pop") && nops == 1u && ops[0].kind == OP_GPR) {
        if (ops[0].reg >= 8u) bb_u8(b, 0x41u);
        bb_u8(b, (uint8_t)(0x58u + (ops[0].reg & 7u)));
        return true;
    }

    /* call / jmp / jcc */
    if (oc_str_eq_cstr(mnem, "call") && nops == 1u) {
        if (ops[0].kind == OP_LABEL) {
            bb_u8(b, 0xE8u);
            uint32_t patch = (uint32_t)b->len;
            bb_u32(b, 0u);
            size_t sid = sym_intern(st, ops[0].sym_name);
            add_fixup(st, SEC_TEXT, patch, sid, REL_PLT32, 0);
            return true;
        }
        if (ops[0].kind == OP_GPR) {
            if (ops[0].reg >= 8u) bb_u8(b, 0x41u);
            bb_u8(b, 0xFFu);
            emit_modrm_rr(b, 2u, ops[0].reg);
            return true;
        }
        return false;
    }
    if (oc_str_eq_cstr(mnem, "jmp") && nops == 1u && ops[0].kind == OP_LABEL) {
        bb_u8(b, 0xE9u);
        uint32_t patch = (uint32_t)b->len;
        bb_u32(b, 0u);
        size_t sid = sym_intern(st, ops[0].sym_name);
        add_fixup(st, SEC_TEXT, patch, sid, REL_PLT32, 0);
        return true;
    }

    /* Conditional jumps jcc */
    if (mnem.len >= 2u && mnem.data[0] == 'j' && nops == 1u && ops[0].kind == OP_LABEL) {
        static const struct { const char *name; uint8_t cc; } jccs[] = {
            { "je",  0x84u }, { "jz",  0x84u }, { "jne", 0x85u }, { "jnz", 0x85u },
            { "jb",  0x82u }, { "jae", 0x83u }, { "jbe", 0x86u }, { "ja",  0x87u },
            { "jl",  0x8Cu }, { "jge", 0x8Du }, { "jle", 0x8Eu }, { "jg",  0x8Fu },
            { "jo",  0x80u }, { "jno", 0x81u }, { "jc",  0x82u }, { "jnc", 0x83u },
            { "js",  0x88u }, { "jns", 0x89u }
        };
        for (size_t i = 0; i < OC_ARRAY_LEN(jccs); i++) {
            if (oc_str_eq_cstr(mnem, jccs[i].name)) {
                bb_u8(b, 0x0Fu);
                bb_u8(b, jccs[i].cc);
                uint32_t patch = (uint32_t)b->len;
                bb_u32(b, 0u);
                size_t sid = sym_intern(st, ops[0].sym_name);
                add_fixup(st, SEC_TEXT, patch, sid, REL_PC32, 0);
                return true;
            }
        }
    }

    /* setcc */
    if (oc_str_starts_with(mnem, OC_STR_LIT("set")) && nops == 1u && ops[0].kind == OP_GPR) {
        static const struct { const char *name; uint8_t cc; } sccs[] = {
            { "sete",  0x94u }, { "setz",  0x94u }, { "setne", 0x95u }, { "setnz", 0x95u },
            { "setb",  0x92u }, { "setae", 0x93u }, { "setbe", 0x96u }, { "seta",  0x97u },
            { "setp",  0x9Au }, { "setnp", 0x9Bu },
            { "setl",  0x9Cu }, { "setge", 0x9Du }, { "setle", 0x9Eu }, { "setg",  0x9Fu }
        };
        for (size_t i = 0; i < OC_ARRAY_LEN(sccs); i++) {
            if (oc_str_eq_cstr(mnem, sccs[i].name)) {
                bool force = (ops[0].reg >= 4u && ops[0].reg <= 7u);
                emit_rex(b, false, false, false, ops[0].reg >= 8u, force);
                bb_u8(b, 0x0Fu);
                bb_u8(b, sccs[i].cc);
                emit_modrm_rr(b, 0u, ops[0].reg);
                return true;
            }
        }
    }

    /* Unary GPR: neg, not, mul, idiv, div */
    if (nops == 1u && ops[0].kind == OP_GPR) {
        uint8_t ext = 255u;
        if (oc_str_eq_cstr(mnem, "not")) ext = 2u;
        else if (oc_str_eq_cstr(mnem, "neg")) ext = 3u;
        else if (oc_str_eq_cstr(mnem, "mul")) ext = 4u;
        else if (oc_str_eq_cstr(mnem, "div")) ext = 6u;
        else if (oc_str_eq_cstr(mnem, "idiv")) ext = 7u;
        if (ext != 255u) {
            uint8_t w = ops[0].width;
            if (w == 2u) bb_u8(b, 0x66u);
            emit_rex(b, w == 8u, false, false, ops[0].reg >= 8u, w == 1u && ops[0].reg >= 4u);
            bb_u8(b, w == 1u ? 0xF6u : 0xF7u);
            emit_modrm_rr(b, ext, ops[0].reg);
            return true;
        }
    }

    /* mov */
    if (oc_str_eq_cstr(mnem, "mov") && nops == 2u) {
        const AsmOp *dst = &ops[0];
        const AsmOp *src = &ops[1];
        if (dst->kind == OP_GPR && src->kind == OP_GPR) {
            uint8_t w = dst->width;
            if (w == 2u) bb_u8(b, 0x66u);
            bool force = (w == 1u && (dst->reg >= 4u || src->reg >= 4u));
            emit_rex(b, w == 8u, src->reg >= 8u, false, dst->reg >= 8u, force);
            bb_u8(b, w == 1u ? 0x88u : 0x89u);
            emit_modrm_rr(b, src->reg, dst->reg);
            return true;
        }
        if (dst->kind == OP_GPR && src->kind == OP_IMM) {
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
        if (dst->kind == OP_GPR && src->kind == OP_MEM) {
            uint8_t w = dst->width;
            if (w == 2u) bb_u8(b, 0x66u);
            emit_rex_for_mem(b, w == 8u, dst->reg, src, w == 1u && dst->reg >= 4u);
            bb_u8(b, w == 1u ? 0x8Au : 0x8Bu);
            emit_modrm_mem(st, dst->reg, src);
            return true;
        }
        if (dst->kind == OP_MEM && src->kind == OP_GPR) {
            uint8_t w = src->width;
            if (w == 2u) bb_u8(b, 0x66u);
            emit_rex_for_mem(b, w == 8u, src->reg, dst, w == 1u && src->reg >= 4u);
            bb_u8(b, w == 1u ? 0x88u : 0x89u);
            emit_modrm_mem(st, src->reg, dst);
            return true;
        }
        if (dst->kind == OP_MEM && src->kind == OP_IMM) {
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

    /* movabs reg64, imm64 */
    if (oc_str_eq_cstr(mnem, "movabs") && nops == 2u && ops[0].kind == OP_GPR && ops[1].kind == OP_IMM) {
        emit_rex(b, true, false, false, ops[0].reg >= 8u, false);
        bb_u8(b, (uint8_t)(0xB8u + (ops[0].reg & 7u)));
        bb_u64(b, (uint64_t)ops[1].imm);
        return true;
    }

    /* movsx / movzx / movsxd */
    if (oc_str_eq_cstr(mnem, "movsxd") && nops == 2u && ops[0].kind == OP_GPR) {
        if (ops[1].kind == OP_GPR) {
            emit_rex(b, true, ops[0].reg >= 8u, false, ops[1].reg >= 8u, false);
            bb_u8(b, 0x63u);
            emit_modrm_rr(b, ops[0].reg, ops[1].reg);
            return true;
        }
        if (ops[1].kind == OP_MEM) {
            emit_rex_for_mem(b, true, ops[0].reg, &ops[1], false);
            bb_u8(b, 0x63u);
            emit_modrm_mem(st, ops[0].reg, &ops[1]);
            return true;
        }
        return false;
    }
    if ((oc_str_eq_cstr(mnem, "movsx") || oc_str_eq_cstr(mnem, "movzx")) && nops == 2u && ops[0].kind == OP_GPR) {
        bool is_sx = (mnem.data[3] == 's');
        uint8_t sw = ops[1].width > 0 ? ops[1].width : 1u;
        uint8_t op2 = is_sx ? (sw == 1u ? 0xBEu : 0xBFu) : (sw == 1u ? 0xB6u : 0xB7u);
        if (ops[1].kind == OP_GPR) {
            bool force = (sw == 1u && ops[1].reg >= 4u);
            emit_rex(b, ops[0].width == 8u, ops[0].reg >= 8u, false, ops[1].reg >= 8u, force);
            bb_u8(b, 0x0Fu);
            bb_u8(b, op2);
            emit_modrm_rr(b, ops[0].reg, ops[1].reg);
            return true;
        }
        if (ops[1].kind == OP_MEM) {
            emit_rex_for_mem(b, ops[0].width == 8u, ops[0].reg, &ops[1], false);
            bb_u8(b, 0x0Fu);
            bb_u8(b, op2);
            emit_modrm_mem(st, ops[0].reg, &ops[1]);
            return true;
        }
        return false;
    }

    /* lea */
    if (oc_str_eq_cstr(mnem, "lea") && nops == 2u && ops[0].kind == OP_GPR && ops[1].kind == OP_MEM) {
        emit_rex_for_mem(b, ops[0].width == 8u, ops[0].reg, &ops[1], false);
        bb_u8(b, 0x8Du);
        emit_modrm_mem(st, ops[0].reg, &ops[1]);
        return true;
    }

    /* ALU: add, or, and, sub, xor, cmp */
    if (nops == 2u) {
        uint8_t alu_idx = 255u;
        if (oc_str_eq_cstr(mnem, "add")) alu_idx = 0u;
        else if (oc_str_eq_cstr(mnem, "or"))  alu_idx = 1u;
        else if (oc_str_eq_cstr(mnem, "and")) alu_idx = 4u;
        else if (oc_str_eq_cstr(mnem, "sub")) alu_idx = 5u;
        else if (oc_str_eq_cstr(mnem, "xor")) alu_idx = 6u;
        else if (oc_str_eq_cstr(mnem, "cmp")) alu_idx = 7u;
        if (alu_idx != 255u) {
            return encode_alu_op(st, alu_idx, &ops[0], &ops[1]);
        }
    }

    /* test */
    if (oc_str_eq_cstr(mnem, "test") && nops == 2u && ops[0].kind == OP_GPR && ops[1].kind == OP_GPR) {
        uint8_t w = ops[0].width;
        if (w == 2u) bb_u8(b, 0x66u);
        emit_rex(b, w == 8u, ops[1].reg >= 8u, false, ops[0].reg >= 8u, w == 1u && (ops[0].reg >= 4u || ops[1].reg >= 4u));
        bb_u8(b, w == 1u ? 0x84u : 0x85u);
        emit_modrm_rr(b, ops[1].reg, ops[0].reg);
        return true;
    }

    /* imul */
    if (oc_str_eq_cstr(mnem, "imul")) {
        if (nops == 2u && ops[0].kind == OP_GPR && ops[1].kind == OP_GPR) {
            emit_rex(b, ops[0].width == 8u, ops[0].reg >= 8u, false, ops[1].reg >= 8u, false);
            bb_u8(b, 0x0Fu);
            bb_u8(b, 0xAFu);
            emit_modrm_rr(b, ops[0].reg, ops[1].reg);
            return true;
        }
        if (nops == 3u && ops[0].kind == OP_GPR && ops[1].kind == OP_GPR && ops[2].kind == OP_IMM) {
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
    }

    /* Shifts: shl, shr, sar */
    if ((oc_str_eq_cstr(mnem, "shl") || oc_str_eq_cstr(mnem, "shr") || oc_str_eq_cstr(mnem, "sar")) &&
        nops == 2u && ops[0].kind == OP_GPR) {
        uint8_t ext = oc_str_eq_cstr(mnem, "shl") ? 4u : (oc_str_eq_cstr(mnem, "shr") ? 5u : 7u);
        uint8_t w = ops[0].width;
        if (w == 2u) bb_u8(b, 0x66u);
        emit_rex(b, w == 8u, false, false, ops[0].reg >= 8u, w == 1u && ops[0].reg >= 4u);
        if (ops[1].kind == OP_IMM) {
            bb_u8(b, w == 1u ? 0xC0u : 0xC1u);
            emit_modrm_rr(b, ext, ops[0].reg);
            bb_u8(b, (uint8_t)ops[1].imm);
            return true;
        }
        if (ops[1].kind == OP_GPR && ops[1].reg == 1u && ops[1].width == 1u) {
            bb_u8(b, w == 1u ? 0xD2u : 0xD3u);
            emit_modrm_rr(b, ext, ops[0].reg);
            return true;
        }
        return false;
    }

    /* SSE2 scalar & packed instructions */
    if (nops == 2u) {
        /* movss / movsd / movdqu / movupd */
        if (oc_str_eq_cstr(mnem, "movss") || oc_str_eq_cstr(mnem, "movsd") ||
            oc_str_eq_cstr(mnem, "movdqu") || oc_str_eq_cstr(mnem, "movupd")) {
            uint8_t pfx = oc_str_eq_cstr(mnem, "movsd") ? 0xF2u
                        : oc_str_eq_cstr(mnem, "movupd") ? 0x66u : 0xF3u;
            uint8_t op_ld = oc_str_eq_cstr(mnem, "movdqu") ? 0x6Fu : 0x10u;
            uint8_t op_st = oc_str_eq_cstr(mnem, "movdqu") ? 0x7Fu : 0x11u;
            bb_u8(b, pfx);
            if (ops[0].kind == OP_XMM && ops[1].kind == OP_XMM) {
                emit_rex(b, false, ops[0].reg >= 8u, false, ops[1].reg >= 8u, false);
                bb_u8(b, 0x0Fu); bb_u8(b, op_ld);
                emit_modrm_rr(b, ops[0].reg, ops[1].reg);
                return true;
            }
            if (ops[0].kind == OP_XMM && ops[1].kind == OP_MEM) {
                emit_rex_for_mem(b, false, ops[0].reg, &ops[1], false);
                bb_u8(b, 0x0Fu); bb_u8(b, op_ld);
                emit_modrm_mem(st, ops[0].reg, &ops[1]);
                return true;
            }
            if (ops[0].kind == OP_MEM && ops[1].kind == OP_XMM) {
                emit_rex_for_mem(b, false, ops[1].reg, &ops[0], false);
                bb_u8(b, 0x0Fu); bb_u8(b, op_st);
                emit_modrm_mem(st, ops[1].reg, &ops[0]);
                return true;
            }
            return false;
        }

        /* movd xmm, r32 / movd r32, xmm */
        if (oc_str_eq_cstr(mnem, "movd")) {
            bb_u8(b, 0x66u);
            if (ops[0].kind == OP_XMM && ops[1].kind == OP_GPR) {
                emit_rex(b, false, ops[0].reg >= 8u, false, ops[1].reg >= 8u, false);
                bb_u8(b, 0x0Fu); bb_u8(b, 0x6Eu);
                emit_modrm_rr(b, ops[0].reg, ops[1].reg);
                return true;
            }
            if (ops[0].kind == OP_GPR && ops[1].kind == OP_XMM) {
                emit_rex(b, false, ops[1].reg >= 8u, false, ops[0].reg >= 8u, false);
                bb_u8(b, 0x0Fu); bb_u8(b, 0x7Eu);
                emit_modrm_rr(b, ops[1].reg, ops[0].reg);
                return true;
            }
            return false;
        }

        /* psrldq xmm, imm8 */
        if (oc_str_eq_cstr(mnem, "psrldq") && ops[0].kind == OP_XMM && ops[1].kind == OP_IMM) {
            bb_u8(b, 0x66u);
            emit_rex(b, false, false, false, ops[0].reg >= 8u, false);
            bb_u8(b, 0x0Fu); bb_u8(b, 0x73u);
            emit_modrm_rr(b, 3u, ops[0].reg);
            bb_u8(b, (uint8_t)ops[1].imm);
            return true;
        }

        /* General SSE2 2-op: prefix(optional) + REX + 0F + op2 + ModRM */
        static const struct { const char *name; uint8_t pfx; uint8_t op2; bool rex_w; } sse_ops[] = {
            { "addss",   0xF3u, 0x58u, false }, { "subss",   0xF3u, 0x5Cu, false },
            { "mulss",   0xF3u, 0x59u, false }, { "divss",   0xF3u, 0x5Eu, false },
            { "addsd",   0xF2u, 0x58u, false }, { "subsd",   0xF2u, 0x5Cu, false },
            { "mulsd",   0xF2u, 0x59u, false }, { "divsd",   0xF2u, 0x5Eu, false },
            { "addps",   0x00u, 0x58u, false }, { "subps",   0x00u, 0x5Cu, false },
            { "mulps",   0x00u, 0x59u, false },
            { "addpd",   0x66u, 0x58u, false }, { "subpd",   0x66u, 0x5Cu, false },
            { "mulpd",   0x66u, 0x59u, false },
            { "paddd",   0x66u, 0xFEu, false }, { "psubd",   0x66u, 0xFAu, false },
            { "pxor",    0x66u, 0xEFu, false }, { "xorps",   0x00u, 0x57u, false },
            { "xorpd",   0x66u, 0x57u, false },
            { "movhlps", 0x00u, 0x12u, false }, { "unpcklpd",0x66u, 0x14u, false },
            { "unpckhpd",0x66u, 0x15u, false },
            { "ucomiss", 0x00u, 0x2Eu, false }, { "ucomisd", 0x66u, 0x2Eu, false },
            { "cvtss2sd",0xF3u, 0x5Au, false }, { "cvtsd2ss",0xF2u, 0x5Au, false },
            { "cvtsi2ss",0xF3u, 0x2Au, true  }, { "cvtsi2sd",0xF2u, 0x2Au, true  },
            { "cvttss2si",0xF3u,0x2Cu, true  }, { "cvttsd2si",0xF2u,0x2Cu, true  }
        };
        for (size_t i = 0; i < OC_ARRAY_LEN(sse_ops); i++) {
            if (oc_str_eq_cstr(mnem, sse_ops[i].name)) {
                bool rw = sse_ops[i].rex_w &&
                    ((ops[0].kind == OP_GPR && ops[0].width == 8u) ||
                     (ops[1].kind == OP_GPR && ops[1].width == 8u));
                if (sse_ops[i].pfx != 0u) bb_u8(b, sse_ops[i].pfx);
                if (ops[1].kind == OP_MEM) {
                    emit_rex_for_mem(b, rw, ops[0].reg, &ops[1], false);
                    bb_u8(b, 0x0Fu); bb_u8(b, sse_ops[i].op2);
                    emit_modrm_mem(st, ops[0].reg, &ops[1]);
                    return true;
                }
                if (ops[1].kind == OP_XMM || ops[1].kind == OP_GPR) {
                    emit_rex(b, rw, ops[0].reg >= 8u, false, ops[1].reg >= 8u, false);
                    bb_u8(b, 0x0Fu); bb_u8(b, sse_ops[i].op2);
                    emit_modrm_rr(b, ops[0].reg, ops[1].reg);
                    return true;
                }
                return false;
            }
        }
    }

    /* SSE2 3-operand shuffle: pshufd / shufps */
    if (nops == 3u && ops[0].kind == OP_XMM && ops[1].kind == OP_XMM && ops[2].kind == OP_IMM) {
        if (oc_str_eq_cstr(mnem, "pshufd")) {
            bb_u8(b, 0x66u);
            emit_rex(b, false, ops[0].reg >= 8u, false, ops[1].reg >= 8u, false);
            bb_u8(b, 0x0Fu); bb_u8(b, 0x70u);
            emit_modrm_rr(b, ops[0].reg, ops[1].reg);
            bb_u8(b, (uint8_t)ops[2].imm);
            return true;
        }
        if (oc_str_eq_cstr(mnem, "shufps")) {
            emit_rex(b, false, ops[0].reg >= 8u, false, ops[1].reg >= 8u, false);
            bb_u8(b, 0x0Fu); bb_u8(b, 0xC6u);
            emit_modrm_rr(b, ops[0].reg, ops[1].reg);
            bb_u8(b, (uint8_t)ops[2].imm);
            return true;
        }
    }

    return false;
}

/* =========================================================================
 * Line Parser & Directive Handler
 * ========================================================================= */

static bool parse_and_assemble_line(AsmState *st, OcStr line) {
    line = trim_s(line);
    if (line.len == 0) return true;
    if (line.data[0] == '#' || (line.len >= 2u && line.data[0] == '/' && line.data[1] == '/')) {
        return true;
    }

    /* Label definition: `<name>:` */
    if (line.data[line.len - 1u] == ':') {
        OcStr lname = trim_s(oc_str_slice(line, 0u, line.len - 1u));
        size_t sid = sym_intern(st, lname);
        st->syms[sid].defined = true;
        st->syms[sid].section = st->cur_sec;
        st->syms[sid].offset = (uint32_t)(st->cur_sec == SEC_RODATA ? st->rodata.len : st->text.len);
        return true;
    }

    /* Directives starting with '.' */
    if (line.data[0] == '.') {
        if (oc_str_starts_with(line, OC_STR_LIT(".intel_syntax")) ||
            oc_str_starts_with(line, OC_STR_LIT(".file")) ||
            oc_str_starts_with(line, OC_STR_LIT(".loc"))) {
            return true;
        }
        if (oc_str_eq_cstr(line, ".text")) {
            st->cur_sec = SEC_TEXT;
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".section"))) {
            if (strstr(line.data, ".rdata") != NULL || strstr(line.data, ".rodata") != NULL) {
                st->cur_sec = SEC_RODATA;
            } else if (strstr(line.data, ".text") != NULL) {
                st->cur_sec = SEC_TEXT;
            }
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".globl "))) {
            OcStr s = trim_s(oc_str_slice(line, 7u, line.len));
            size_t sid = sym_intern(st, s);
            st->syms[sid].is_global = true;
            st->syms[sid].is_func = true;
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".extern "))) {
            OcStr s = trim_s(oc_str_slice(line, 8u, line.len));
            size_t sid = sym_intern(st, s);
            st->syms[sid].is_extern = true;
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".type "))) {
            OcStr rest = trim_s(oc_str_slice(line, 6u, line.len));
            size_t comma = 0;
            while (comma < rest.len && rest.data[comma] != ',') comma++;
            if (comma < rest.len) {
                size_t sid = sym_intern(st, trim_s(oc_str_slice(rest, 0u, comma)));
                st->syms[sid].is_func = true;
            }
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".balign "))) {
            int64_t al = 1;
            if (parse_int64(oc_str_slice(line, 8u, line.len), &al) && al > 1) {
                ByteBuf *sec = (st->cur_sec == SEC_RODATA) ? &st->rodata : &st->text;
                size_t rem = sec->len % (size_t)al;
                if (rem != 0u) bb_zeros(sec, (size_t)al - rem);
            }
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".byte "))) {
            ByteBuf *sec = (st->cur_sec == SEC_RODATA) ? &st->rodata : &st->text;
            OcStr rest = oc_str_slice(line, 6u, line.len);
            size_t pos = 0;
            while (pos < rest.len) {
                size_t start = pos;
                while (pos < rest.len && rest.data[pos] != ',') pos++;
                int64_t v = 0;
                if (parse_int64(oc_str_slice(rest, start, pos), &v)) {
                    bb_u8(sec, (uint8_t)v);
                }
                if (pos < rest.len) pos++;
            }
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".long "))) {
            ByteBuf *sec = (st->cur_sec == SEC_RODATA) ? &st->rodata : &st->text;
            int64_t v = 0;
            if (parse_int64(oc_str_slice(line, 6u, line.len), &v)) {
                bb_u32(sec, (uint32_t)v);
            }
            return true;
        }
        if (oc_str_starts_with(line, OC_STR_LIT(".quad "))) {
            ByteBuf *sec = (st->cur_sec == SEC_RODATA) ? &st->rodata : &st->text;
            int64_t v = 0;
            if (parse_int64(oc_str_slice(line, 6u, line.len), &v)) {
                bb_u64(sec, (uint64_t)v);
            }
            return true;
        }
        return true;
    }

    /* Split mnemonic and comma-separated operands */
    size_t sp = 0;
    while (sp < line.len && line.data[sp] != ' ' && line.data[sp] != '\t') sp++;
    OcStr mnem = oc_str_slice(line, 0u, sp);
    OcStr rest = trim_s(oc_str_slice(line, sp, line.len));

    AsmOp ops[3];
    size_t nops = 0;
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
            if (!parse_operand(op_str, &ops[nops])) {
                if (st->diag != NULL) {
                    oc_diag_report(st->diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                                   "internal x86-64 encoder: invalid operand '" OC_STR_FMT "' in '" OC_STR_FMT "'",
                                   OC_STR_ARG(op_str), OC_STR_ARG(line));
                }
                st->had_error = true;
                return false;
            }
            nops++;
        }
        if (pos < rest.len && rest.data[pos] == ',') pos++;
    }
    if (pos < rest.len) {
        /* More operands than any supported x86-64 form takes: never drop them silently */
        if (st->diag != NULL) {
            oc_diag_report(st->diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                           "internal x86-64 encoder: too many operands in '" OC_STR_FMT "'",
                           OC_STR_ARG(line));
        }
        st->had_error = true;
        return false;
    }

    if (!encode_instruction(st, mnem, ops, nops)) {
        if (st->diag != NULL) {
            oc_diag_report(st->diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                           "internal x86-64 encoder: unsupported instruction '" OC_STR_FMT "'",
                           OC_STR_ARG(line));
        }
        st->had_error = true;
        return false;
    }
    return true;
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

static bool write_coff_x64(AsmState *st, const char *obj_path) {
    /* Resolve intra-.text branches/calls directly; collect COFF relocations for everything else */
    typedef struct { uint32_t va; uint32_t sym; uint16_t type; } CoffReloc;
    CoffReloc *relocs = NULL;
    size_t reloc_count = 0, reloc_cap = 0;

    for (size_t i = 0; i < st->fixup_count; i++) {
        const AsmFixup *fx = &st->fixups[i];
        AsmSym *sym = &st->syms[fx->sym_idx];

        if (sym->defined && sym->section == SEC_TEXT && !sym->is_global) {
            /* Intra-section local branch/call: patch rel32 directly */
            int32_t rel = (int32_t)sym->offset - (int32_t)(fx->patch_off + 4u) + fx->addend;
            bb_patch_i32(&st->text, fx->patch_off, rel);
            continue;
        }
        if (sym->defined && sym->section == SEC_TEXT && fx->kind == REL_PLT32) {
            /* Direct call to defined function in same .text: patch rel32 directly */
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
            .sym = (uint32_t)fx->sym_idx, /* remapped to COFF sym index below */
            .type = 0x0004u /* IMAGE_REL_AMD64_REL32 */
        };
    }

    bool has_rodata = (st->rodata.len > 0);
    uint16_t num_sections = has_rodata ? 2u : 1u;

    /* Build COFF symbol table */
    ByteBuf symtab, strtab;
    bb_init(&symtab);
    bb_init(&strtab);
    uint32_t num_syms = 0;

    /* Section symbols (index 0 = .text, index 1 = .rdata if present) */
    coff_write_sym_name(&symtab, &strtab, ".text");
    bb_u32(&symtab, 0u); bb_u16(&symtab, 1u); bb_u16(&symtab, 0u); bb_u8(&symtab, 3u); bb_u8(&symtab, 0u);
    num_syms++;
    if (has_rodata) {
        coff_write_sym_name(&symtab, &strtab, ".rdata");
        bb_u32(&symtab, 0u); bb_u16(&symtab, 2u); bb_u16(&symtab, 0u); bb_u8(&symtab, 3u); bb_u8(&symtab, 0u);
        num_syms++;
    }

    for (size_t i = 0; i < st->sym_count; i++) {
        AsmSym *s = &st->syms[i];
        if (!s->is_global && !s->used_in_reloc) continue;
        s->obj_sym_idx = num_syms++;
        coff_write_sym_name(&symtab, &strtab, s->name);
        uint32_t val = s->defined ? s->offset : 0u;
        uint16_t sec_num = 0u;
        if (s->defined) sec_num = (s->section == SEC_RODATA) ? 2u : 1u;
        uint16_t sym_type = s->is_func ? 0x0020u : 0u;
        uint8_t sclass = (s->is_global || !s->defined) ? 2u : 3u; /* EXTERNAL vs STATIC */
        bb_u32(&symtab, val);
        bb_u16(&symtab, sec_num);
        bb_u16(&symtab, sym_type);
        bb_u8(&symtab, sclass);
        bb_u8(&symtab, 0u);
    }

    /* Remap relocation symbol indices */
    for (size_t i = 0; i < reloc_count; i++) {
        relocs[i].sym = st->syms[relocs[i].sym].obj_sym_idx;
    }

    /* Compute layout offsets */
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
    bb_u16(&out, 0x8664u); /* IMAGE_FILE_MACHINE_AMD64 */
    bb_u16(&out, num_sections);
    bb_u32(&out, 0u);
    bb_u32(&out, symtab_off);
    bb_u32(&out, num_syms);
    bb_u16(&out, 0u);
    bb_u16(&out, 0u);

    /* Section 1: .text (40 bytes) */
    bb_bytes(&out, ".text\0\0\0", 8u);
    bb_u32(&out, 0u);
    bb_u32(&out, 0u);
    bb_u32(&out, text_sz);
    bb_u32(&out, text_sz > 0 ? text_off : 0u);
    bb_u32(&out, reloc_count > 0 ? reloc_off : 0u);
    bb_u32(&out, 0u);
    bb_u16(&out, reloc_ovfl ? 0xFFFFu : (uint16_t)reloc_count);
    bb_u16(&out, 0u);
    bb_u32(&out, 0x60500020u | (reloc_ovfl ? 0x01000000u : 0u)); /* CODE | EXECUTE | READ | ALIGN_16BYTES [+ NRELOC_OVFL] */

    /* Section 2: .rdata (40 bytes) */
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
        bb_u32(&out, 0x40400040u); /* INITIALIZED_DATA | READ | ALIGN_8BYTES */
    }

    /* Raw section data */
    bb_bytes(&out, st->text.data, st->text.len);
    if (has_rodata) {
        bb_bytes(&out, st->rodata.data, st->rodata.len);
    }

    /* Relocations */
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

    /* Symbol table & string table */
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
    bb_u64(out, 0u); /* sh_addr */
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

static bool write_elf64_x64(AsmState *st, const char *obj_path) {
    typedef struct { uint64_t off; size_t sym; uint32_t type; int64_t addend; } ElfRel;
    ElfRel *rels = NULL;
    size_t rel_count = 0, rel_cap = 0;

    for (size_t i = 0; i < st->fixup_count; i++) {
        const AsmFixup *fx = &st->fixups[i];
        AsmSym *sym = &st->syms[fx->sym_idx];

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
            .type = (fx->kind == REL_PLT32) ? 4u : 2u, /* R_X86_64_PLT32 : R_X86_64_PC32 */
            .addend = (int64_t)fx->addend - 4
        };
    }

    /* Sections:
     * 0: NULL
     * 1: .text
     * 2: .rodata
     * 3: .rela.text
     * 4: .symtab
     * 5: .strtab
     * 6: .shstrtab
     * 7: .note.GNU-stack
     */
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

    /* ELF symtab: local symbols MUST precede global symbols */
    uint32_t sym_idx = 0;
    elf_emit_sym(&symtab, 0u, 0u, 0u, 0u, 0u, 0u); sym_idx++; /* STN_UNDEF */
    elf_emit_sym(&symtab, 0u, 0u, 3u, 1u, 0u, 0u); sym_idx++; /* .text section */
    elf_emit_sym(&symtab, 0u, 0u, 3u, 2u, 0u, 0u); sym_idx++; /* .rodata section */

    /* Local symbols referenced by relocations */
    for (size_t i = 0; i < st->sym_count; i++) {
        AsmSym *s = &st->syms[i];
        if (!s->defined || s->is_global || !s->used_in_reloc) continue;
        s->obj_sym_idx = sym_idx++;
        uint32_t noff = elf_str_add(&strtab, s->name);
        uint16_t shndx = (s->section == SEC_RODATA) ? 2u : 1u;
        elf_emit_sym(&symtab, noff, 0u /* STB_LOCAL */, 0u, shndx, s->offset, 0u);
    }

    uint32_t first_global = sym_idx;

    /* Global & extern symbols */
    for (size_t i = 0; i < st->sym_count; i++) {
        AsmSym *s = &st->syms[i];
        if (!s->is_global && s->defined) continue;
        if (!s->is_global && !s->used_in_reloc) continue;
        s->obj_sym_idx = sym_idx++;
        uint32_t noff = elf_str_add(&strtab, s->name);
        uint16_t shndx = s->defined ? (s->section == SEC_RODATA ? 2u : 1u) : 0u;
        uint8_t stype = s->is_func ? 2u /* STT_FUNC */ : 0u;
        elf_emit_sym(&symtab, noff, 1u /* STB_GLOBAL */, stype, shndx, s->defined ? s->offset : 0u, 0u);
    }

    /* Emit .rela.text entries (24 bytes each) */
    for (size_t i = 0; i < rel_count; i++) {
        uint64_t r_info = ((uint64_t)st->syms[rels[i].sym].obj_sym_idx << 32u) | (uint64_t)rels[i].type;
        bb_u64(&rela, rels[i].off);
        bb_u64(&rela, r_info);
        bb_u64(&rela, (uint64_t)rels[i].addend);
    }

    /* Assemble full ELF64 file */
    ByteBuf out;
    bb_init(&out);
    bb_zeros(&out, 64u); /* Placeholder for Elf64_Ehdr */

    /* Align helper */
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

    /* 8 section headers (64 bytes each) */
    elf_emit_shdr(&out, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
    elf_emit_shdr(&out, sh_text, 1u /* SHT_PROGBITS */, 6u /* ALLOC|EXEC */, off_text, st->text.len, 0u, 0u, 16u, 0u);
    elf_emit_shdr(&out, sh_rodata, 1u /* SHT_PROGBITS */, 2u /* ALLOC */, off_rodata, st->rodata.len, 0u, 0u, 8u, 0u);
    elf_emit_shdr(&out, sh_rela, 4u /* SHT_RELA */, 0x40u /* INFO_LINK */, off_rela, rela.len, 4u, 1u, 8u, 24u);
    elf_emit_shdr(&out, sh_symtab, 2u /* SHT_SYMTAB */, 0u, off_symtab, symtab.len, 5u, first_global, 8u, 24u);
    elf_emit_shdr(&out, sh_strtab, 3u /* SHT_STRTAB */, 0u, off_strtab, strtab.len, 0u, 0u, 1u, 0u);
    elf_emit_shdr(&out, sh_shstrtab, 3u /* SHT_STRTAB */, 0u, off_shstrtab, shstrtab.len, 0u, 0u, 1u, 0u);
    elf_emit_shdr(&out, sh_gnustack, 1u /* SHT_PROGBITS */, 0u, off_shdrs, 0u, 0u, 0u, 1u, 0u);

    /* Fill Elf64_Ehdr at offset 0 */
    ByteBuf ehdr;
    bb_init(&ehdr);
    bb_u8(&ehdr, 0x7Fu); bb_u8(&ehdr, 'E'); bb_u8(&ehdr, 'L'); bb_u8(&ehdr, 'F');
    bb_u8(&ehdr, 2u); /* ELFCLASS64 */
    bb_u8(&ehdr, 1u); /* ELFDATA2LSB */
    bb_u8(&ehdr, 1u); /* EV_CURRENT */
    bb_zeros(&ehdr, 9u);
    bb_u16(&ehdr, 1u);  /* ET_REL */
    bb_u16(&ehdr, 62u); /* EM_X86_64 */
    bb_u32(&ehdr, 1u);  /* EV_CURRENT */
    bb_u64(&ehdr, 0u);  /* e_entry */
    bb_u64(&ehdr, 0u);  /* e_phoff */
    bb_u64(&ehdr, off_shdrs);
    bb_u32(&ehdr, 0u);  /* e_flags */
    bb_u16(&ehdr, 64u); /* e_ehsize */
    bb_u16(&ehdr, 0u);  /* e_phentsize */
    bb_u16(&ehdr, 0u);  /* e_phnum */
    bb_u16(&ehdr, 64u); /* e_shentsize */
    bb_u16(&ehdr, 8u);  /* e_shnum */
    bb_u16(&ehdr, 6u);  /* e_shstrndx (.shstrtab) */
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
 * Public Entry Point
 * ========================================================================= */

bool oc_x64_assemble_to_object(OcStr asm_text, OcTargetKind target,
                               const char *obj_path, OcDiagEngine *diag) {
    OC_ASSERT(obj_path != NULL);

    AsmState st;
    memset(&st, 0, sizeof(st));
    bb_init(&st.text);
    bb_init(&st.rodata);
    st.cur_sec = SEC_TEXT;
    st.diag = diag;

    const char *p = asm_text.data;
    const char *end = asm_text.data + asm_text.len;
    while (p < end && !st.had_error) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t len = nl != NULL ? (size_t)(nl - p) : (size_t)(end - p);
        parse_and_assemble_line(&st, oc_str_from_parts(p, len));
        p = nl != NULL ? (nl + 1) : end;
    }

    bool ok = false;
    if (!st.had_error) {
        if (target == OC_TARGET_WIN64) {
            ok = write_coff_x64(&st, obj_path);
        } else {
            ok = write_elf64_x64(&st, obj_path);
        }
    }

    for (size_t i = 0; i < st.sym_count; i++) free(st.syms[i].name);
    free(st.syms);
    free(st.fixups);
    bb_free(&st.text);
    bb_free(&st.rodata);
    return ok;
}
