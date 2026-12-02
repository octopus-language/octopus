#include "backend/x64_codegen.h"
#include "backend/peephole.h"
#include "backend/regalloc.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t id;
    uint8_t *bytes;
    size_t len;
} OcStrPoolEntry;

typedef struct {
    uint32_t id;
    uint64_t bits;
    bool is_f32;
} OcFloatPoolEntry;

typedef struct {
    const OcIrModule *mod;
    const OcTargetInfo *target;
    OcStrBuf *out;
    OcCodegenStats *stats;
    OcDiagEngine *diag;
    bool emit_debug_info;
    uint32_t last_debug_line;

    OcStrPoolEntry *strings;
    size_t string_count;
    size_t string_cap;

    OcFloatPoolEntry *floats;
    size_t float_count;
    size_t float_cap;

    /* Per-function state */
    const OcIrFn *fn;
    uint32_t fn_idx;
    OcRegAllocResult ra;
    bool need_trap_label;
    uint32_t edge_label_counter;
    bool *fused_cmp_val; /* Values fused directly into br_cond */
} OcX64Ctx;

/* --- Symbol & Pool Helpers --- */

static void emit_mangled_name(OcStrBuf *out, OcStr name) {
    for (size_t i = 0; i < name.len; i++) {
        char c = name.data[i];
        if (c == '.') {
            oc_strbuf_push_cstr(out, "__");
        } else {
            oc_strbuf_push_char(out, c);
        }
    }
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static uint32_t intern_string_lit(OcX64Ctx *cg, OcStr lexeme, size_t *out_decoded_len) {
    /* Strip surrounding quotes and decode escape sequences */
    const char *s = lexeme.data;
    size_t n = lexeme.len;
    if (n >= 2u && s[0] == '"' && s[n - 1u] == '"') {
        s++;
        n -= 2u;
    }

    uint8_t *buf = (uint8_t *)malloc(n + 4u);
    OC_ASSERT(buf != NULL);
    size_t len = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\\' && i + 1u < n) {
            i++;
            switch (s[i]) {
                case 'n':  buf[len++] = '\n'; break;
                case 'r':  buf[len++] = '\r'; break;
                case 't':  buf[len++] = '\t'; break;
                case '\\': buf[len++] = '\\'; break;
                case '"':  buf[len++] = '"'; break;
                case '\'': buf[len++] = '\''; break;
                case '0':  buf[len++] = 0u; break;
                case 'x':
                    if (i + 2u < n) {
                        int h1 = hex_val(s[i + 1u]);
                        int h2 = hex_val(s[i + 2u]);
                        if (h1 >= 0 && h2 >= 0) {
                            buf[len++] = (uint8_t)((h1 << 4) | h2);
                            i += 2u;
                        }
                    }
                    break;
                default:
                    buf[len++] = (uint8_t)s[i];
                    break;
            }
        } else {
            buf[len++] = (uint8_t)s[i];
        }
    }

    /* Check if identical byte sequence already exists */
    for (size_t i = 0; i < cg->string_count; i++) {
        if (cg->strings[i].len == len &&
            (len == 0 || memcmp(cg->strings[i].bytes, buf, len) == 0)) {
            free(buf);
            if (out_decoded_len != NULL) *out_decoded_len = len;
            return cg->strings[i].id;
        }
    }

    if (cg->string_count >= cg->string_cap) {
        size_t nc = cg->string_cap == 0 ? 16u : cg->string_cap * 2u;
        cg->strings = (OcStrPoolEntry *)realloc(cg->strings, nc * sizeof(OcStrPoolEntry));
        OC_ASSERT(cg->strings != NULL);
        cg->string_cap = nc;
    }
    uint32_t id = (uint32_t)cg->string_count;
    cg->strings[cg->string_count++] = (OcStrPoolEntry){ .id = id, .bytes = buf, .len = len };
    if (out_decoded_len != NULL) *out_decoded_len = len;
    return id;
}

static uint32_t intern_float_const(OcX64Ctx *cg, double val, bool is_f32) {
    uint64_t bits = 0;
    if (is_f32) {
        float fv = (float)val;
        uint32_t b32 = 0;
        memcpy(&b32, &fv, sizeof(b32));
        bits = (uint64_t)b32;
    } else {
        memcpy(&bits, &val, sizeof(bits));
    }

    for (size_t i = 0; i < cg->float_count; i++) {
        if (cg->floats[i].is_f32 == is_f32 && cg->floats[i].bits == bits) {
            return cg->floats[i].id;
        }
    }
    if (cg->float_count >= cg->float_cap) {
        size_t nc = cg->float_cap == 0 ? 16u : cg->float_cap * 2u;
        cg->floats = (OcFloatPoolEntry *)realloc(cg->floats, nc * sizeof(OcFloatPoolEntry));
        OC_ASSERT(cg->floats != NULL);
        cg->float_cap = nc;
    }
    uint32_t id = (uint32_t)cg->float_count;
    cg->floats[cg->float_count++] = (OcFloatPoolEntry){ .id = id, .bits = bits, .is_f32 = is_f32 };
    return id;
}

/* --- Low-Level Register/Stack Move Helpers --- */

static void emit_mov_rr(OcX64Ctx *cg, OcX64Reg dst, OcX64Reg src) {
    if (dst == src) return;
    oc_strbuf_push_fmt(cg->out, "    mov %s, %s\n",
                       oc_x64_reg_name(dst, 8u), oc_x64_reg_name(src, 8u));
}

static void emit_load_val_to_reg(OcX64Ctx *cg, OcValId v, OcX64Reg dst) {
    const OcValLoc *loc = &cg->ra.val_locs[v];
    if (loc->kind == OC_LOC_REG) {
        emit_mov_rr(cg, dst, loc->reg);
    } else if (loc->kind == OC_LOC_STACK) {
        oc_strbuf_push_fmt(cg->out, "    mov %s, qword ptr [rbp - %" PRIu32 "]\n",
                           oc_x64_reg_name(dst, 8u), loc->stack_off);
    }
}

/* Returns the physical register holding `v` if already in a reg, else loads into `scratch`. */
static OcX64Reg get_val_in_reg(OcX64Ctx *cg, OcValId v, OcX64Reg scratch) {
    const OcValLoc *loc = &cg->ra.val_locs[v];
    if (loc->kind == OC_LOC_REG) {
        return loc->reg;
    }
    emit_load_val_to_reg(cg, v, scratch);
    return scratch;
}

static void emit_store_reg_to_val(OcX64Ctx *cg, OcX64Reg src, OcValId v) {
    const OcValLoc *loc = &cg->ra.val_locs[v];
    if (loc->kind == OC_LOC_REG) {
        emit_mov_rr(cg, loc->reg, src);
    } else if (loc->kind == OC_LOC_STACK) {
        oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], %s\n",
                           loc->stack_off, oc_x64_reg_name(src, 8u));
    }
}

static void emit_load_imm64(OcX64Ctx *cg, OcX64Reg dst, uint64_t val) {
    if (val == 0u) {
        oc_strbuf_push_fmt(cg->out, "    xor %s, %s\n",
                           oc_x64_reg_name(dst, 4u), oc_x64_reg_name(dst, 4u));
    } else if (val <= UINT64_C(0x7FFFFFFF)) {
        oc_strbuf_push_fmt(cg->out, "    mov %s, %" PRIu64 "\n",
                           oc_x64_reg_name(dst, 4u), val);
    } else if ((int64_t)val >= INT32_MIN && (int64_t)val <= INT32_MAX) {
        oc_strbuf_push_fmt(cg->out, "    mov %s, %" PRId64 "\n",
                           oc_x64_reg_name(dst, 8u), (int64_t)val);
    } else {
        oc_strbuf_push_fmt(cg->out, "    movabs %s, 0x%" PRIx64 "\n",
                           oc_x64_reg_name(dst, 8u), val);
    }
}

static void emit_mem_copy_words(OcX64Ctx *cg, OcX64Reg dst_ptr, uint32_t dst_disp,
                                OcX64Reg src_ptr, uint32_t src_disp, uint32_t bytes,
                                bool dst_neg_rbp, bool src_neg_rbp) {
    for (uint32_t off = 0; off < bytes; off += 8u) {
        if (src_neg_rbp) {
            oc_strbuf_push_fmt(cg->out, "    mov rax, qword ptr [rbp - %" PRIu32 "]\n",
                               src_disp - off);
        } else {
            oc_strbuf_push_fmt(cg->out, "    mov rax, qword ptr [%s + %" PRIu32 "]\n",
                               oc_x64_reg_name(src_ptr, 8u), src_disp + off);
        }
        if (dst_neg_rbp) {
            oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], rax\n",
                               dst_disp - off);
        } else {
            oc_strbuf_push_fmt(cg->out, "    mov qword ptr [%s + %" PRIu32 "], rax\n",
                               oc_x64_reg_name(dst_ptr, 8u), dst_disp + off);
        }
    }
}

/* --- Parallel Copy Resolver (handles cycles like rbx <-> r12 cleanly via r11!) --- */

typedef struct {
    OcValLoc dst;
    OcValLoc src;
    bool done;
} OcCopyOp;

static bool loc_eq(OcValLoc a, OcValLoc b) {
    if (a.kind != b.kind) return false;
    if (a.kind == OC_LOC_REG) return a.reg == b.reg;
    if (a.kind == OC_LOC_STACK) return a.stack_off == b.stack_off;
    return true;
}

static void emit_single_loc_copy(OcX64Ctx *cg, OcValLoc dst, OcValLoc src) {
    if (loc_eq(dst, src) || dst.kind == OC_LOC_NONE || src.kind == OC_LOC_NONE) return;
    if (dst.kind == OC_LOC_REG && src.kind == OC_LOC_REG) {
        emit_mov_rr(cg, dst.reg, src.reg);
    } else if (dst.kind == OC_LOC_REG && src.kind == OC_LOC_STACK) {
        oc_strbuf_push_fmt(cg->out, "    mov %s, qword ptr [rbp - %" PRIu32 "]\n",
                           oc_x64_reg_name(dst.reg, 8u), src.stack_off);
    } else if (dst.kind == OC_LOC_STACK && src.kind == OC_LOC_REG) {
        oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], %s\n",
                           dst.stack_off, oc_x64_reg_name(src.reg, 8u));
    } else if (dst.kind == OC_LOC_STACK && src.kind == OC_LOC_STACK) {
        uint32_t sz = dst.size > 0 ? dst.size : 8u;
        emit_mem_copy_words(cg, OC_REG_RBP, dst.stack_off, OC_REG_RBP, src.stack_off,
                            sz, true, true);
    }
}

static void emit_parallel_copies(OcX64Ctx *cg, OcCopyOp *copies, size_t count) {
    size_t remaining = 0;
    for (size_t i = 0; i < count; i++) {
        if (loc_eq(copies[i].dst, copies[i].src) ||
            copies[i].dst.kind == OC_LOC_NONE || copies[i].src.kind == OC_LOC_NONE) {
            copies[i].done = true;
        } else {
            copies[i].done = false;
            remaining++;
        }
    }

    while (remaining > 0) {
        bool progressed = false;
        for (size_t i = 0; i < count; i++) {
            if (copies[i].done) continue;
            /* Safe to emit if copies[i].dst is NOT a src of any other pending copy */
            bool blocked = false;
            for (size_t j = 0; j < count; j++) {
                if (i == j || copies[j].done) continue;
                if (loc_eq(copies[i].dst, copies[j].src)) {
                    blocked = true;
                    break;
                }
            }
            if (!blocked) {
                emit_single_loc_copy(cg, copies[i].dst, copies[i].src);
                copies[i].done = true;
                remaining--;
                progressed = true;
            }
        }
        if (!progressed) {
            /* Break cycle using scratch register r11 */
            size_t cyc = 0;
            while (cyc < count && copies[cyc].done) cyc++;
            OcValLoc saved_src = copies[cyc].src;
            OcValLoc tmp = { .kind = OC_LOC_REG, .reg = OC_REG_R11, .stack_off = 0, .size = 8u };
            emit_single_loc_copy(cg, tmp, saved_src);
            for (size_t j = 0; j < count; j++) {
                if (!copies[j].done && loc_eq(copies[j].src, saved_src)) {
                    copies[j].src = tmp;
                }
            }
        }
    }
}

/* --- Constant & Compare-Fusion Queries --- */

static const OcIrInst *find_local_def(const OcIrFn *fn, OcBlockId bid, OcValId v) {
    if (v == OC_VAL_INVALID || v >= fn->val_count) return NULL;
    const OcIrValue *val = &fn->values[v];
    if (val->is_dead || val->def_kind != OC_VAL_INST || val->def_block != bid) return NULL;
    return &fn->blocks[bid].insts[val->def_index];
}

static bool get_const_int(const OcIrFn *fn, OcValId v, uint64_t *out_u) {
    if (v == OC_VAL_INVALID || v >= fn->val_count) return false;
    const OcIrValue *val = &fn->values[v];
    if (val->is_dead || val->def_kind != OC_VAL_INST) return false;
    const OcIrBlock *blk = &fn->blocks[val->def_block];
    if (blk->removed || val->def_index >= blk->inst_count) return false;
    const OcIrInst *inst = &blk->insts[val->def_index];
    if (inst->op == OC_IR_CONST_INT) {
        if (out_u != NULL) *out_u = inst->imm_u64;
        return true;
    }
    return false;
}

static const char *cmp_jcc(OcIrOp op, const OcType *ty, bool invert) {
    bool is_signed = oc_type_is_signed_int(ty);
    if (invert) {
        switch (op) {
            case OC_IR_CMP_EQ: op = OC_IR_CMP_NE; break;
            case OC_IR_CMP_NE: op = OC_IR_CMP_EQ; break;
            case OC_IR_CMP_LT: op = OC_IR_CMP_GE; break;
            case OC_IR_CMP_LE: op = OC_IR_CMP_GT; break;
            case OC_IR_CMP_GT: op = OC_IR_CMP_LE; break;
            case OC_IR_CMP_GE: op = OC_IR_CMP_LT; break;
            default: break;
        }
    }
    switch (op) {
        case OC_IR_CMP_EQ: return "je";
        case OC_IR_CMP_NE: return "jne";
        case OC_IR_CMP_LT: return is_signed ? "jl" : "jb";
        case OC_IR_CMP_LE: return is_signed ? "jle" : "jbe";
        case OC_IR_CMP_GT: return is_signed ? "jg" : "ja";
        case OC_IR_CMP_GE: return is_signed ? "jge" : "jae";
        default:           return "jne";
    }
}

static const char *cmp_setcc(OcIrOp op, const OcType *ty) {
    bool is_signed = oc_type_is_signed_int(ty);
    switch (op) {
        case OC_IR_CMP_EQ: return "sete";
        case OC_IR_CMP_NE: return "setne";
        case OC_IR_CMP_LT: return is_signed ? "setl" : "setb";
        case OC_IR_CMP_LE: return is_signed ? "setle" : "setbe";
        case OC_IR_CMP_GT: return is_signed ? "setg" : "seta";
        case OC_IR_CMP_GE: return is_signed ? "setge" : "setae";
        default:           return "setne";
    }
}

static void emit_int_cmp_flags(OcX64Ctx *cg, OcValId a, OcValId b, const OcType *ty) {
    uint32_t w = oc_type_scalar_bytes(ty);
    if (w < 4u) w = 4u; /* Zero/sign-extended scalars compare cleanly at 32- or 64-bit */
    if (oc_type_scalar_bytes(ty) < 4u) {
        /* Explicitly sign/zero extend narrow operands into rax / r10 before comparing */
        w = 4u;
    }
    OcX64Reg ra = get_val_in_reg(cg, a, OC_REG_RAX);
    uint64_t imm = 0;
    if (get_const_int(cg->fn, b, &imm)) {
        int64_t simm = oc_type_is_signed_int(ty)
            ? (w == 4u ? (int64_t)(int32_t)imm : (int64_t)imm)
            : (int64_t)imm;
        if (simm == 0) {
            oc_strbuf_push_fmt(cg->out, "    test %s, %s\n",
                               oc_x64_reg_name(ra, w), oc_x64_reg_name(ra, w));
            return;
        }
        if (simm >= INT32_MIN && simm <= INT32_MAX &&
            (oc_type_is_signed_int(ty) || imm <= (uint64_t)INT32_MAX)) {
            oc_strbuf_push_fmt(cg->out, "    cmp %s, %" PRId64 "\n",
                               oc_x64_reg_name(ra, w), simm);
            return;
        }
    }
    OcX64Reg rb = get_val_in_reg(cg, b, OC_REG_R10);
    oc_strbuf_push_fmt(cg->out, "    cmp %s, %s\n",
                       oc_x64_reg_name(ra, w), oc_x64_reg_name(rb, w));
}

static void emit_float_cmp_flags(OcX64Ctx *cg, OcValId a, OcValId b, const OcType *ty) {
    bool is_f32 = (ty->kind == OC_TY_F32);
    const OcValLoc *la = &cg->ra.val_locs[a];
    const OcValLoc *lb = &cg->ra.val_locs[b];
    if (is_f32) {
        oc_strbuf_push_fmt(cg->out, "    movss xmm0, dword ptr [rbp - %" PRIu32 "]\n", la->stack_off);
        oc_strbuf_push_fmt(cg->out, "    ucomiss xmm0, dword ptr [rbp - %" PRIu32 "]\n", lb->stack_off);
    } else {
        oc_strbuf_push_fmt(cg->out, "    movsd xmm0, qword ptr [rbp - %" PRIu32 "]\n", la->stack_off);
        oc_strbuf_push_fmt(cg->out, "    ucomisd xmm0, qword ptr [rbp - %" PRIu32 "]\n", lb->stack_off);
    }
}

/* --- Branch Edge Copies --- */

static void emit_edge_copies(OcX64Ctx *cg, const OcIrBranch *br) {
    const OcIrBlock *dst = &cg->fn->blocks[br->target];
    if (br->arg_count == 0 || dst->param_count == 0) return;

    OcCopyOp *ops = (OcCopyOp *)malloc(br->arg_count * sizeof(OcCopyOp));
    OC_ASSERT(ops != NULL);
    for (size_t i = 0; i < br->arg_count; i++) {
        ops[i] = (OcCopyOp){
            .dst = cg->ra.val_locs[dst->params[i]],
            .src = cg->ra.val_locs[br->args[i]],
            .done = false
        };
    }
    emit_parallel_copies(cg, ops, br->arg_count);
    free(ops);
}

static void emit_block_label(OcX64Ctx *cg, OcBlockId bid) {
    oc_strbuf_push_fmt(cg->out, ".Lf%" PRIu32 "_b%" PRIu32, cg->fn_idx, bid);
}

/* --- Call Emission --- */

static bool type_uses_sret(const OcType *t) {
    return t != NULL && oc_type_val_class(t) == OC_VCLASS_AGGREGATE &&
           oc_type_storage_size(t) > 16u;
}

static void emit_call(OcX64Ctx *cg, const OcIrInst *inst) {
    const OcTargetInfo *t = cg->target;

    /* Separate register arguments (up to arg_gpr_count / arg_xmm_count) and stack arguments */
    OcCopyOp reg_copies[16];
    size_t reg_copy_count = 0;
    struct { OcX64Reg reg; uint32_t rbp_off; } post_leas[8];
    size_t post_lea_count = 0;

    uint32_t gpr_idx = 0;
    uint32_t xmm_idx = 0;
    uint32_t stack_slot = 0;

    bool uses_sret = (inst->result != OC_VAL_INVALID && type_uses_sret(inst->type));
    if (uses_sret) {
        post_leas[post_lea_count].reg = t->arg_gprs[gpr_idx++];
        post_leas[post_lea_count].rbp_off = cg->ra.val_locs[inst->result].stack_off;
        post_lea_count++;
    }

    for (size_t i = 0; i < inst->arg_count; i++) {
        OcValId av = inst->args[i];
        const OcType *at = cg->fn->values[av].type;
        OcValClass vc = oc_type_val_class(at);
        const OcValLoc *aloc = &cg->ra.val_locs[av];

        if (vc == OC_VCLASS_FLOAT) {
            uint32_t slot_idx = (t->kind == OC_TARGET_WIN64) ? gpr_idx : xmm_idx;
            if (slot_idx < t->arg_xmm_count) {
                if (at->kind == OC_TY_F32) {
                    oc_strbuf_push_fmt(cg->out, "    movss xmm%" PRIu32 ", dword ptr [rbp - %" PRIu32 "]\n",
                                       slot_idx, aloc->stack_off);
                } else {
                    oc_strbuf_push_fmt(cg->out, "    movsd xmm%" PRIu32 ", qword ptr [rbp - %" PRIu32 "]\n",
                                       slot_idx, aloc->stack_off);
                }
                if (t->kind == OC_TARGET_WIN64) gpr_idx++;
                xmm_idx++;
            } else {
                oc_strbuf_push_fmt(cg->out, "    mov rax, qword ptr [rbp - %" PRIu32 "]\n", aloc->stack_off);
                oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rsp + %" PRIu32 "], rax\n",
                                   t->shadow_space + stack_slot * 8u);
                stack_slot++;
            }
        } else if (vc == OC_VCLASS_PAIR) {
            /* 16-byte value passed as 2 consecutive 64-bit words */
            for (uint32_t w = 0; w < 2u; w++) {
                uint32_t word_off = aloc->stack_off - w * 8u;
                if (gpr_idx < t->arg_gpr_count) {
                    OcValLoc d = { .kind = OC_LOC_REG, .reg = t->arg_gprs[gpr_idx], .size = 8u };
                    OcValLoc s = { .kind = OC_LOC_STACK, .stack_off = word_off, .size = 8u };
                    reg_copies[reg_copy_count++] = (OcCopyOp){ .dst = d, .src = s, .done = false };
                    gpr_idx++;
                } else {
                    oc_strbuf_push_fmt(cg->out, "    mov rax, qword ptr [rbp - %" PRIu32 "]\n", word_off);
                    oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rsp + %" PRIu32 "], rax\n",
                                       t->shadow_space + stack_slot * 8u);
                    stack_slot++;
                }
            }
        } else if (vc == OC_VCLASS_AGGREGATE) {
            /* Pass address of aggregate stack slot (or first word if <= 8 bytes) */
            uint32_t sz = aloc->size;
            if (sz <= 8u) {
                if (gpr_idx < t->arg_gpr_count) {
                    OcValLoc d = { .kind = OC_LOC_REG, .reg = t->arg_gprs[gpr_idx], .size = 8u };
                    OcValLoc s = { .kind = OC_LOC_STACK, .stack_off = aloc->stack_off, .size = 8u };
                    reg_copies[reg_copy_count++] = (OcCopyOp){ .dst = d, .src = s, .done = false };
                    gpr_idx++;
                } else {
                    oc_strbuf_push_fmt(cg->out, "    mov rax, qword ptr [rbp - %" PRIu32 "]\n", aloc->stack_off);
                    oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rsp + %" PRIu32 "], rax\n",
                                       t->shadow_space + stack_slot * 8u);
                    stack_slot++;
                }
            } else {
                if (gpr_idx < t->arg_gpr_count) {
                    post_leas[post_lea_count].reg = t->arg_gprs[gpr_idx++];
                    post_leas[post_lea_count].rbp_off = aloc->stack_off;
                    post_lea_count++;
                } else {
                    oc_strbuf_push_fmt(cg->out, "    lea rax, [rbp - %" PRIu32 "]\n", aloc->stack_off);
                    oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rsp + %" PRIu32 "], rax\n",
                                       t->shadow_space + stack_slot * 8u);
                    stack_slot++;
                }
            }
        } else {
            /* Scalar integer / pointer */
            if (gpr_idx < t->arg_gpr_count) {
                OcValLoc d = { .kind = OC_LOC_REG, .reg = t->arg_gprs[gpr_idx], .size = 8u };
                reg_copies[reg_copy_count++] = (OcCopyOp){ .dst = d, .src = *aloc, .done = false };
                gpr_idx++;
            } else {
                emit_load_val_to_reg(cg, av, OC_REG_RAX);
                oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rsp + %" PRIu32 "], rax\n",
                                   t->shadow_space + stack_slot * 8u);
                stack_slot++;
            }
        }
    }

    /* For indirect call, stash callee address in r10 BEFORE parallel arg copies overwrite arg regs */
    if (inst->op == OC_IR_CALL_INDIRECT) {
        emit_load_val_to_reg(cg, inst->op0, OC_REG_R10);
    }

    emit_parallel_copies(cg, reg_copies, reg_copy_count);
    for (size_t i = 0; i < post_lea_count; i++) {
        oc_strbuf_push_fmt(cg->out, "    lea %s, [rbp - %" PRIu32 "]\n",
                           oc_x64_reg_name(post_leas[i].reg, 8u), post_leas[i].rbp_off);
    }

    if (inst->op == OC_IR_CALL) {
        oc_strbuf_push_cstr(cg->out, "    call ");
        emit_mangled_name(cg->out, inst->str_val);
        oc_strbuf_push_char(cg->out, '\n');
    } else {
        oc_strbuf_push_cstr(cg->out, "    call r10\n");
    }

    /* Capture return value */
    if (inst->result != OC_VAL_INVALID) {
        OcValClass rvc = oc_type_val_class(inst->type);
        const OcValLoc *rloc = &cg->ra.val_locs[inst->result];
        if (rvc == OC_VCLASS_INT) {
            emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
        } else if (rvc == OC_VCLASS_FLOAT) {
            if (inst->type->kind == OC_TY_F32) {
                oc_strbuf_push_fmt(cg->out, "    movss dword ptr [rbp - %" PRIu32 "], xmm0\n", rloc->stack_off);
            } else {
                oc_strbuf_push_fmt(cg->out, "    movsd qword ptr [rbp - %" PRIu32 "], xmm0\n", rloc->stack_off);
            }
        } else if (rvc == OC_VCLASS_PAIR) {
            oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], rax\n", rloc->stack_off);
            oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], rdx\n", rloc->stack_off - 8u);
        } else if (rvc == OC_VCLASS_AGGREGATE) {
            if (rloc->size <= 8u) {
                oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], rax\n", rloc->stack_off);
            } else if (rloc->size <= 16u) {
                oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], rax\n", rloc->stack_off);
                oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], rdx\n", rloc->stack_off - 8u);
            }
            /* For size > 16 (sret), callee wrote directly into [rbp - rloc->stack_off] */
        }
    }
}

/* --- Instruction Emission --- */

static void emit_epilogue(OcX64Ctx *cg) {
    /* Restore saved callee-saved registers from [rbp - (local_bytes + 8*(k+1))] */
    for (size_t k = 0; k < cg->ra.used_callee_count; k++) {
        uint32_t off = cg->ra.local_bytes + (uint32_t)((k + 1u) * 8u);
        oc_strbuf_push_fmt(cg->out, "    mov %s, qword ptr [rbp - %" PRIu32 "]\n",
                           oc_x64_reg_name(cg->ra.used_callee_regs[k], 8u), off);
    }
    oc_strbuf_push_cstr(cg->out, "    mov rsp, rbp\n    pop rbp\n    ret\n");
}

static void emit_inst(OcX64Ctx *cg, OcBlockId bid, const OcIrInst *inst, OcBlockId next_emit_bb) {
    if (inst->is_dead) return;
    if (inst->result != OC_VAL_INVALID && cg->fused_cmp_val[inst->result]) {
        return; /* Emitted directly inside fused br_cond */
    }

    switch (inst->op) {
        case OC_IR_CONST_INT: {
            OcValLoc loc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = loc.kind == OC_LOC_REG ? loc.reg : OC_REG_RAX;
            uint64_t val = inst->imm_u64;
            if (oc_type_is_signed_int(inst->type)) {
                uint32_t sb = oc_type_scalar_bytes(inst->type);
                if (sb == 1u) val = (uint64_t)(int64_t)(int8_t)val;
                else if (sb == 2u) val = (uint64_t)(int64_t)(int16_t)val;
                else if (sb == 4u) val = (uint64_t)(int64_t)(int32_t)val;
            }
            emit_load_imm64(cg, dst, val);
            if (loc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_CONST_BOOL: {
            OcValLoc loc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = loc.kind == OC_LOC_REG ? loc.reg : OC_REG_RAX;
            emit_load_imm64(cg, dst, inst->imm_bool ? 1u : 0u);
            if (loc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_CONST_FLOAT: {
            bool is_f32 = (inst->type->kind == OC_TY_F32);
            uint32_t fid = intern_float_const(cg, inst->imm_f64, is_f32);
            const OcValLoc *loc = &cg->ra.val_locs[inst->result];
            if (is_f32) {
                oc_strbuf_push_fmt(cg->out, "    movss xmm0, dword ptr [rip + .Lflt_%" PRIu32 "]\n", fid);
                oc_strbuf_push_fmt(cg->out, "    movss dword ptr [rbp - %" PRIu32 "], xmm0\n", loc->stack_off);
            } else {
                oc_strbuf_push_fmt(cg->out, "    movsd xmm0, qword ptr [rip + .Lflt_%" PRIu32 "]\n", fid);
                oc_strbuf_push_fmt(cg->out, "    movsd qword ptr [rbp - %" PRIu32 "], xmm0\n", loc->stack_off);
            }
            break;
        }

        case OC_IR_CONST_NULL: {
            OcValClass vc = oc_type_val_class(inst->type);
            const OcValLoc *loc = &cg->ra.val_locs[inst->result];
            if (vc == OC_VCLASS_INT) {
                OcX64Reg dst = loc->kind == OC_LOC_REG ? loc->reg : OC_REG_RAX;
                emit_load_imm64(cg, dst, 0u);
                if (loc->kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            } else {
                uint32_t sz = loc->size >= 8u ? loc->size : 16u;
                for (uint32_t off = 0; off < sz; off += 8u) {
                    oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], 0\n",
                                       loc->stack_off - off);
                }
            }
            break;
        }

        case OC_IR_CONST_STR: {
            size_t dlen = 0;
            uint32_t sid = intern_string_lit(cg, inst->str_val, &dlen);
            const OcValLoc *loc = &cg->ra.val_locs[inst->result];
            oc_strbuf_push_fmt(cg->out, "    lea rax, [rip + .Lstr_%" PRIu32 "]\n", sid);
            oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], rax\n", loc->stack_off);
            emit_load_imm64(cg, OC_REG_R10, (uint64_t)dlen);
            oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], r10\n", loc->stack_off - 8u);
            break;
        }

        case OC_IR_CONST_FN: {
            OcValLoc loc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = loc.kind == OC_LOC_REG ? loc.reg : OC_REG_RAX;
            oc_strbuf_push_fmt(cg->out, "    lea %s, [rip + ", oc_x64_reg_name(dst, 8u));
            emit_mangled_name(cg->out, inst->str_val);
            oc_strbuf_push_cstr(cg->out, "]\n");
            if (loc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_COPY:
            emit_single_loc_copy(cg, cg->ra.val_locs[inst->result], cg->ra.val_locs[inst->op0]);
            break;

        case OC_IR_ADD:
        case OC_IR_WRAP_ADD:
        case OC_IR_SUB:
        case OC_IR_WRAP_SUB:
        case OC_IR_MUL:
        case OC_IR_WRAP_MUL: {
            if (oc_type_is_float(inst->type)) {
                bool f32 = (inst->type->kind == OC_TY_F32);
                const char *sfx = f32 ? "ss" : "sd";
                const char *sz = f32 ? "dword" : "qword";
                const char *opn = (inst->op == OC_IR_ADD) ? "add"
                                : (inst->op == OC_IR_SUB) ? "sub" : "mul";
                oc_strbuf_push_fmt(cg->out, "    mov%s xmm0, %s ptr [rbp - %" PRIu32 "]\n",
                                   sfx, sz, cg->ra.val_locs[inst->op0].stack_off);
                oc_strbuf_push_fmt(cg->out, "    %s%s xmm0, %s ptr [rbp - %" PRIu32 "]\n",
                                   opn, sfx, sz, cg->ra.val_locs[inst->op1].stack_off);
                oc_strbuf_push_fmt(cg->out, "    mov%s %s ptr [rbp - %" PRIu32 "], xmm0\n",
                                   sfx, sz, cg->ra.val_locs[inst->result].stack_off);
                break;
            }

            uint32_t w = oc_type_scalar_bytes(inst->type);
            if (w < 4u) w = 4u;
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;

            /* LEA folding for ADD(a, b) / ADD(a, imm) and MUL(a, 3|5|9) */
            if (inst->op == OC_IR_ADD || inst->op == OC_IR_WRAP_ADD) {
                uint64_t imm = 0;
                if (get_const_int(cg->fn, inst->op1, &imm) &&
                    (int64_t)imm >= INT32_MIN && (int64_t)imm <= INT32_MAX) {
                    OcX64Reg ra = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
                    int32_t disp = (int32_t)imm;
                    if (disp >= 0) {
                        oc_strbuf_push_fmt(cg->out, "    lea %s, [%s + %" PRId32 "]\n",
                                           oc_x64_reg_name(dst, w), oc_x64_reg_name(ra, 8u), disp);
                    } else {
                        oc_strbuf_push_fmt(cg->out, "    lea %s, [%s - %" PRId64 "]\n",
                                           oc_x64_reg_name(dst, w), oc_x64_reg_name(ra, 8u), -(int64_t)disp);
                    }
                    if (cg->stats != NULL) cg->stats->lea_folded++;
                    if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
                    break;
                }
                OcX64Reg ra = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
                OcX64Reg rb = get_val_in_reg(cg, inst->op1, OC_REG_R10);
                if (dst != ra && dst != rb) {
                    oc_strbuf_push_fmt(cg->out, "    lea %s, [%s + %s]\n",
                                       oc_x64_reg_name(dst, w),
                                       oc_x64_reg_name(ra, 8u), oc_x64_reg_name(rb, 8u));
                    if (cg->stats != NULL) cg->stats->lea_folded++;
                    if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
                    break;
                }
            } else if (inst->op == OC_IR_MUL || inst->op == OC_IR_WRAP_MUL) {
                uint64_t imm = 0;
                if (get_const_int(cg->fn, inst->op1, &imm) && (imm == 3u || imm == 5u || imm == 9u)) {
                    OcX64Reg ra = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
                    oc_strbuf_push_fmt(cg->out, "    lea %s, [%s + %s*%" PRIu64 "]\n",
                                       oc_x64_reg_name(dst, w), oc_x64_reg_name(ra, 8u),
                                       oc_x64_reg_name(ra, 8u), imm - 1u);
                    if (cg->stats != NULL) cg->stats->lea_folded++;
                    if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
                    break;
                }
            }

            /* Standard 2-address x86-64 arithmetic (guarding dst == rb) */
            OcX64Reg ra = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
            OcX64Reg rb = get_val_in_reg(cg, inst->op1, OC_REG_R10);
            OcX64Reg work = dst;
            if (work == rb && work != ra) {
                work = OC_REG_RAX;
            }
            emit_mov_rr(cg, work, ra);
            const char *mnem = (inst->op == OC_IR_ADD || inst->op == OC_IR_WRAP_ADD) ? "add"
                             : (inst->op == OC_IR_SUB || inst->op == OC_IR_WRAP_SUB) ? "sub"
                             : "imul";
            oc_strbuf_push_fmt(cg->out, "    %s %s, %s\n", mnem,
                               oc_x64_reg_name(work, w), oc_x64_reg_name(rb, w));
            if (work != dst) emit_mov_rr(cg, dst, work);
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_DIV:
        case OC_IR_MOD: {
            if (oc_type_is_float(inst->type)) {
                bool f32 = (inst->type->kind == OC_TY_F32);
                const char *sfx = f32 ? "ss" : "sd";
                const char *sz = f32 ? "dword" : "qword";
                oc_strbuf_push_fmt(cg->out, "    mov%s xmm0, %s ptr [rbp - %" PRIu32 "]\n",
                                   sfx, sz, cg->ra.val_locs[inst->op0].stack_off);
                oc_strbuf_push_fmt(cg->out, "    div%s xmm0, %s ptr [rbp - %" PRIu32 "]\n",
                                   sfx, sz, cg->ra.val_locs[inst->op1].stack_off);
                oc_strbuf_push_fmt(cg->out, "    mov%s %s ptr [rbp - %" PRIu32 "], xmm0\n",
                                   sfx, sz, cg->ra.val_locs[inst->result].stack_off);
                break;
            }
            uint32_t w = oc_type_scalar_bytes(inst->type);
            if (w < 4u) w = 4u;
            bool is_signed = oc_type_is_signed_int(inst->type);
            uint64_t div_imm = 0;

            /* Strength reduction for division/modulo by compile-time constant d >= 2 */
            if (get_const_int(cg->fn, inst->op1, &div_imm)) {
                int64_t simm = (w == 4u) ? (int64_t)(int32_t)(div_imm & UINT64_C(0xFFFFFFFF))
                                         : (int64_t)div_imm;
                uint64_t uimm = (w == 4u) ? (div_imm & UINT64_C(0xFFFFFFFF)) : div_imm;

                /* 1. Unsigned power of two: shr / and */
                if (!is_signed && uimm >= 2u && (uimm & (uimm - 1u)) == 0u) {
                    uint32_t sh = 0;
                    while ((uimm >> sh) > 1u) sh++;
                    emit_load_val_to_reg(cg, inst->op0, OC_REG_RAX);
                    if (inst->op == OC_IR_DIV) {
                        oc_strbuf_push_fmt(cg->out, "    shr %s, %" PRIu32 "\n",
                                           oc_x64_reg_name(OC_REG_RAX, w), sh);
                    } else if (uimm - 1u <= (uint64_t)INT32_MAX) {
                        oc_strbuf_push_fmt(cg->out, "    and %s, %" PRIu64 "\n",
                                           oc_x64_reg_name(OC_REG_RAX, w), uimm - 1u);
                    } else {
                        emit_load_imm64(cg, OC_REG_R10, uimm - 1u);
                        oc_strbuf_push_cstr(cg->out, "    and rax, r10\n");
                    }
                    emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
                    if (cg->stats != NULL) cg->stats->div_strength_reduced++;
                    break;
                }

                /* 2. Signed positive power of two: branchless bias + sar */
                if (is_signed && simm >= 2 && ((uint64_t)simm & ((uint64_t)simm - 1u)) == 0u) {
                    uint32_t sh = 0;
                    uint64_t d = (uint64_t)simm;
                    while ((d >> sh) > 1u) sh++;
                    uint32_t bits = w * 8u;
                    emit_load_val_to_reg(cg, inst->op0, OC_REG_RAX);
                    if (inst->op == OC_IR_MOD) {
                        oc_strbuf_push_fmt(cg->out, "    mov %s, %s\n",
                                           oc_x64_reg_name(OC_REG_R11, w),
                                           oc_x64_reg_name(OC_REG_RAX, w));
                    }
                    oc_strbuf_push_fmt(cg->out, "    mov %s, %s\n",
                                       oc_x64_reg_name(OC_REG_R10, w),
                                       oc_x64_reg_name(OC_REG_RAX, w));
                    oc_strbuf_push_fmt(cg->out, "    sar %s, %" PRIu32 "\n",
                                       oc_x64_reg_name(OC_REG_R10, w), bits - 1u);
                    oc_strbuf_push_fmt(cg->out, "    shr %s, %" PRIu32 "\n",
                                       oc_x64_reg_name(OC_REG_R10, w), bits - sh);
                    oc_strbuf_push_fmt(cg->out, "    add %s, %s\n",
                                       oc_x64_reg_name(OC_REG_RAX, w),
                                       oc_x64_reg_name(OC_REG_R10, w));
                    oc_strbuf_push_fmt(cg->out, "    sar %s, %" PRIu32 "\n",
                                       oc_x64_reg_name(OC_REG_RAX, w), sh);
                    if (inst->op == OC_IR_MOD) {
                        oc_strbuf_push_fmt(cg->out, "    shl %s, %" PRIu32 "\n",
                                           oc_x64_reg_name(OC_REG_RAX, w), sh);
                        oc_strbuf_push_fmt(cg->out, "    sub %s, %s\n",
                                           oc_x64_reg_name(OC_REG_R11, w),
                                           oc_x64_reg_name(OC_REG_RAX, w));
                        oc_strbuf_push_fmt(cg->out, "    mov %s, %s\n",
                                           oc_x64_reg_name(OC_REG_RAX, w),
                                           oc_x64_reg_name(OC_REG_R11, w));
                    }
                    emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
                    if (cg->stats != NULL) cg->stats->div_strength_reduced++;
                    break;
                }

                /* 3. Unsigned 32-bit magic-multiply for general constant d >= 3 */
                if (!is_signed && w == 4u && uimm >= 3u) {
                    uint64_t magic = 0;
                    uint32_t shift = 0;
                    bool found_magic = false;
                    for (uint32_t s = 0; s <= 31u; s++) {
                        uint64_t pow_p = UINT64_C(1) << (32u + s);
                        uint64_t m = (pow_p + uimm - 1u) / uimm;
                        if (m > UINT32_MAX) continue;
                        uint64_t rem = m * uimm - pow_p;
                        uint64_t qmax = UINT32_MAX / uimm;
                        if (qmax <= (pow_p - 1u) / (rem > 0 ? rem : 1u) &&
                            qmax * rem + (uimm - 1u) * m < pow_p) {
                            magic = m;
                            shift = 32u + s;
                            found_magic = true;
                            break;
                        }
                    }
                    if (found_magic) {
                        emit_load_val_to_reg(cg, inst->op0, OC_REG_RAX);
                        oc_strbuf_push_cstr(cg->out, "    mov eax, eax\n");
                        if (inst->op == OC_IR_MOD) {
                            oc_strbuf_push_cstr(cg->out, "    mov r11d, eax\n");
                        }
                        emit_load_imm64(cg, OC_REG_R10, magic);
                        oc_strbuf_push_cstr(cg->out, "    imul rax, r10\n");
                        oc_strbuf_push_fmt(cg->out, "    shr rax, %" PRIu32 "\n", shift);
                        if (inst->op == OC_IR_MOD) {
                            oc_strbuf_push_fmt(cg->out, "    imul r10d, eax, %" PRIu64 "\n", uimm);
                            oc_strbuf_push_cstr(cg->out, "    sub r11d, r10d\n    mov eax, r11d\n");
                        }
                        emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
                        if (cg->stats != NULL) cg->stats->div_strength_reduced++;
                        break;
                    }
                }

                /* 4. Signed 32-bit magic-multiply (Hacker's Delight) for general constant d >= 3 */
                if (is_signed && w == 4u && simm >= 3 && simm <= INT32_MAX) {
                    uint64_t d = (uint64_t)simm;
                    uint64_t magic = 0;
                    uint32_t shift = 0;
                    bool found_magic = false;
                    /* Find smallest s in 0..30 where m = ceil(2^(32+s)/d) < 2^31 and exact for [-2^31, 2^31-1] */
                    for (uint32_t s = 0; s <= 30u; s++) {
                        uint64_t pow_p = UINT64_C(1) << (32u + s);
                        uint64_t m = (pow_p + d - 1u) / d;
                        if (m >= (UINT64_C(1) << 31)) continue;
                        uint64_t rem = m * d - pow_p;
                        uint64_t max_mag = (uint64_t)INT32_MAX + 1u;
                        uint64_t qmax = max_mag / d;
                        if (qmax * rem + (d - 1u) * m < pow_p) {
                            magic = m;
                            shift = 32u + s;
                            found_magic = true;
                            break;
                        }
                    }
                    if (found_magic) {
                        emit_load_val_to_reg(cg, inst->op0, OC_REG_RAX);
                        if (inst->op == OC_IR_MOD) {
                            oc_strbuf_push_cstr(cg->out, "    mov r11d, eax\n");
                        }
                        oc_strbuf_push_cstr(cg->out, "    movsxd rax, eax\n");
                        emit_load_imm64(cg, OC_REG_R10, magic);
                        oc_strbuf_push_cstr(cg->out, "    imul rax, r10\n");
                        oc_strbuf_push_fmt(cg->out, "    sar rax, %" PRIu32 "\n", shift);
                        oc_strbuf_push_cstr(cg->out, "    mov r10d, eax\n    shr r10d, 31\n    add eax, r10d\n");
                        if (inst->op == OC_IR_MOD) {
                            oc_strbuf_push_fmt(cg->out, "    imul r10d, eax, %" PRId64 "\n", simm);
                            oc_strbuf_push_cstr(cg->out, "    sub r11d, r10d\n    mov eax, r11d\n");
                        }
                        emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
                        if (cg->stats != NULL) cg->stats->div_strength_reduced++;
                        break;
                    }
                }
            }

            emit_load_val_to_reg(cg, inst->op0, OC_REG_RAX);
            emit_load_val_to_reg(cg, inst->op1, OC_REG_R10);
            if (is_signed) {
                oc_strbuf_push_cstr(cg->out, w == 4u ? "    cdq\n" : "    cqo\n");
                oc_strbuf_push_fmt(cg->out, "    idiv %s\n", oc_x64_reg_name(OC_REG_R10, w));
            } else {
                oc_strbuf_push_cstr(cg->out, "    xor edx, edx\n");
                oc_strbuf_push_fmt(cg->out, "    div %s\n", oc_x64_reg_name(OC_REG_R10, w));
            }
            emit_store_reg_to_val(cg, inst->op == OC_IR_DIV ? OC_REG_RAX : OC_REG_RDX, inst->result);
            break;
        }

        case OC_IR_NEG: {
            if (oc_type_is_float(inst->type)) {
                bool f32 = (inst->type->kind == OC_TY_F32);
                const char *sfx = f32 ? "ss" : "sd";
                const char *sz = f32 ? "dword" : "qword";
                oc_strbuf_push_cstr(cg->out, "    xorpd xmm0, xmm0\n");
                oc_strbuf_push_fmt(cg->out, "    sub%s xmm0, %s ptr [rbp - %" PRIu32 "]\n",
                                   sfx, sz, cg->ra.val_locs[inst->op0].stack_off);
                oc_strbuf_push_fmt(cg->out, "    mov%s %s ptr [rbp - %" PRIu32 "], xmm0\n",
                                   sfx, sz, cg->ra.val_locs[inst->result].stack_off);
                break;
            }
            uint32_t w = oc_type_scalar_bytes(inst->type);
            if (w < 4u) w = 4u;
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            emit_load_val_to_reg(cg, inst->op0, dst);
            oc_strbuf_push_fmt(cg->out, "    neg %s\n", oc_x64_reg_name(dst, w));
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_BIT_NOT: {
            uint32_t w = oc_type_scalar_bytes(inst->type);
            if (w < 4u) w = 4u;
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            emit_load_val_to_reg(cg, inst->op0, dst);
            oc_strbuf_push_fmt(cg->out, "    not %s\n", oc_x64_reg_name(dst, w));
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_LOG_NOT: {
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            emit_load_val_to_reg(cg, inst->op0, dst);
            oc_strbuf_push_fmt(cg->out, "    xor %s, 1\n", oc_x64_reg_name(dst, 4u));
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_BIT_AND:
        case OC_IR_BIT_OR:
        case OC_IR_BIT_XOR: {
            uint32_t w = oc_type_scalar_bytes(inst->type);
            if (w < 4u) w = 4u;
            const char *mnem = (inst->op == OC_IR_BIT_AND) ? "and"
                             : (inst->op == OC_IR_BIT_OR)  ? "or" : "xor";
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            OcX64Reg ra = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
            uint64_t imm = 0;
            if (get_const_int(cg->fn, inst->op1, &imm) && imm <= (uint64_t)INT32_MAX) {
                emit_mov_rr(cg, dst, ra);
                oc_strbuf_push_fmt(cg->out, "    %s %s, %" PRIu64 "\n",
                                   mnem, oc_x64_reg_name(dst, w), imm);
                if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
                break;
            }
            OcX64Reg rb = get_val_in_reg(cg, inst->op1, OC_REG_R10);
            OcX64Reg work = (dst == rb && dst != ra) ? OC_REG_RAX : dst;
            emit_mov_rr(cg, work, ra);
            oc_strbuf_push_fmt(cg->out, "    %s %s, %s\n", mnem,
                               oc_x64_reg_name(work, w), oc_x64_reg_name(rb, w));
            if (work != dst) emit_mov_rr(cg, dst, work);
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_SHL:
        case OC_IR_SHR: {
            uint32_t w = oc_type_scalar_bytes(inst->type);
            if (w < 4u) w = 4u;
            const char *mnem = (inst->op == OC_IR_SHL) ? "shl"
                             : (oc_type_is_signed_int(inst->type) ? "sar" : "shr");
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            uint64_t imm = 0;
            if (get_const_int(cg->fn, inst->op1, &imm)) {
                emit_load_val_to_reg(cg, inst->op0, dst);
                oc_strbuf_push_fmt(cg->out, "    %s %s, %" PRIu64 "\n",
                                   mnem, oc_x64_reg_name(dst, w), imm & 63u);
            } else {
                emit_load_val_to_reg(cg, inst->op0, OC_REG_RAX);
                emit_load_val_to_reg(cg, inst->op1, OC_REG_RCX);
                oc_strbuf_push_fmt(cg->out, "    %s %s, cl\n",
                                   mnem, oc_x64_reg_name(OC_REG_RAX, w));
                emit_mov_rr(cg, dst, OC_REG_RAX);
            }
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_CMP_EQ:
        case OC_IR_CMP_NE:
        case OC_IR_CMP_LT:
        case OC_IR_CMP_LE:
        case OC_IR_CMP_GT:
        case OC_IR_CMP_GE: {
            const OcType *op_ty = cg->fn->values[inst->op0].type;
            if (oc_type_is_float(op_ty)) {
                emit_float_cmp_flags(cg, inst->op0, inst->op1, op_ty);
                const char *sc = (inst->op == OC_IR_CMP_EQ) ? "sete"
                               : (inst->op == OC_IR_CMP_NE) ? "setne"
                               : (inst->op == OC_IR_CMP_LT) ? "setb"
                               : (inst->op == OC_IR_CMP_LE) ? "setbe"
                               : (inst->op == OC_IR_CMP_GT) ? "seta" : "setae";
                oc_strbuf_push_fmt(cg->out, "    %s al\n    movzx eax, al\n", sc);
            } else {
                emit_int_cmp_flags(cg, inst->op0, inst->op1, op_ty);
                oc_strbuf_push_fmt(cg->out, "    %s al\n    movzx eax, al\n",
                                   cmp_setcc(inst->op, op_ty));
            }
            emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
            break;
        }

        case OC_IR_CAST: {
            const OcType *src_ty = cg->fn->values[inst->op0].type;
            const OcType *dst_ty = inst->type;
            OcValClass svc = oc_type_val_class(src_ty);
            OcValClass dvc = oc_type_val_class(dst_ty);

            if (svc == OC_VCLASS_INT && dvc == OC_VCLASS_INT) {
                OcValLoc dloc = cg->ra.val_locs[inst->result];
                OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
                uint32_t sw = oc_type_scalar_bytes(src_ty);
                uint32_t dw = oc_type_scalar_bytes(dst_ty);
                emit_load_val_to_reg(cg, inst->op0, dst);
                if (dw > sw) {
                    if (oc_type_is_signed_int(src_ty)) {
                        if (sw == 1u) oc_strbuf_push_fmt(cg->out, "    movsx %s, %s\n", oc_x64_reg_name(dst, 8u), oc_x64_reg_name(dst, 1u));
                        else if (sw == 2u) oc_strbuf_push_fmt(cg->out, "    movsx %s, %s\n", oc_x64_reg_name(dst, 8u), oc_x64_reg_name(dst, 2u));
                        else if (sw == 4u) oc_strbuf_push_fmt(cg->out, "    movsxd %s, %s\n", oc_x64_reg_name(dst, 8u), oc_x64_reg_name(dst, 4u));
                    } else {
                        if (sw == 1u) oc_strbuf_push_fmt(cg->out, "    movzx %s, %s\n", oc_x64_reg_name(dst, 4u), oc_x64_reg_name(dst, 1u));
                        else if (sw == 2u) oc_strbuf_push_fmt(cg->out, "    movzx %s, %s\n", oc_x64_reg_name(dst, 4u), oc_x64_reg_name(dst, 2u));
                        else if (sw == 4u) oc_strbuf_push_fmt(cg->out, "    mov %s, %s\n", oc_x64_reg_name(dst, 4u), oc_x64_reg_name(dst, 4u));
                    }
                } else if (dw < sw) {
                    if (dw == 1u && !oc_type_is_signed_int(dst_ty)) oc_strbuf_push_fmt(cg->out, "    movzx %s, %s\n", oc_x64_reg_name(dst, 4u), oc_x64_reg_name(dst, 1u));
                    else if (dw == 1u) oc_strbuf_push_fmt(cg->out, "    movsx %s, %s\n", oc_x64_reg_name(dst, 4u), oc_x64_reg_name(dst, 1u));
                    else if (dw == 2u && !oc_type_is_signed_int(dst_ty)) oc_strbuf_push_fmt(cg->out, "    movzx %s, %s\n", oc_x64_reg_name(dst, 4u), oc_x64_reg_name(dst, 2u));
                    else if (dw == 2u) oc_strbuf_push_fmt(cg->out, "    movsx %s, %s\n", oc_x64_reg_name(dst, 4u), oc_x64_reg_name(dst, 2u));
                }
                if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            } else if (svc == OC_VCLASS_INT && dvc == OC_VCLASS_FLOAT) {
                emit_load_val_to_reg(cg, inst->op0, OC_REG_RAX);
                if (oc_type_scalar_bytes(src_ty) == 4u && oc_type_is_signed_int(src_ty)) {
                    oc_strbuf_push_cstr(cg->out, "    movsxd rax, eax\n");
                }
                if (dst_ty->kind == OC_TY_F32) {
                    oc_strbuf_push_cstr(cg->out, "    cvtsi2ss xmm0, rax\n");
                    oc_strbuf_push_fmt(cg->out, "    movss dword ptr [rbp - %" PRIu32 "], xmm0\n", cg->ra.val_locs[inst->result].stack_off);
                } else {
                    oc_strbuf_push_cstr(cg->out, "    cvtsi2sd xmm0, rax\n");
                    oc_strbuf_push_fmt(cg->out, "    movsd qword ptr [rbp - %" PRIu32 "], xmm0\n", cg->ra.val_locs[inst->result].stack_off);
                }
            } else if (svc == OC_VCLASS_FLOAT && dvc == OC_VCLASS_INT) {
                if (src_ty->kind == OC_TY_F32) {
                    oc_strbuf_push_fmt(cg->out, "    cvttss2si rax, dword ptr [rbp - %" PRIu32 "]\n", cg->ra.val_locs[inst->op0].stack_off);
                } else {
                    oc_strbuf_push_fmt(cg->out, "    cvttsd2si rax, qword ptr [rbp - %" PRIu32 "]\n", cg->ra.val_locs[inst->op0].stack_off);
                }
                emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
            } else if (svc == OC_VCLASS_FLOAT && dvc == OC_VCLASS_FLOAT) {
                if (src_ty->kind == OC_TY_F32 && dst_ty->kind == OC_TY_F64) {
                    oc_strbuf_push_fmt(cg->out, "    cvtss2sd xmm0, dword ptr [rbp - %" PRIu32 "]\n", cg->ra.val_locs[inst->op0].stack_off);
                    oc_strbuf_push_fmt(cg->out, "    movsd qword ptr [rbp - %" PRIu32 "], xmm0\n", cg->ra.val_locs[inst->result].stack_off);
                } else if (src_ty->kind == OC_TY_F64 && dst_ty->kind == OC_TY_F32) {
                    oc_strbuf_push_fmt(cg->out, "    cvtsd2ss xmm0, qword ptr [rbp - %" PRIu32 "]\n", cg->ra.val_locs[inst->op0].stack_off);
                    oc_strbuf_push_fmt(cg->out, "    movss dword ptr [rbp - %" PRIu32 "], xmm0\n", cg->ra.val_locs[inst->result].stack_off);
                } else {
                    emit_single_loc_copy(cg, cg->ra.val_locs[inst->result], cg->ra.val_locs[inst->op0]);
                }
            } else if (svc == OC_VCLASS_INT && dvc == OC_VCLASS_PAIR && dst_ty->kind == OC_TY_ERROR_UNION) {
                /* Error set tag -> error union { tag, is_err=1 } */
                const OcValLoc *dloc = &cg->ra.val_locs[inst->result];
                emit_load_val_to_reg(cg, inst->op0, OC_REG_RAX);
                oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], rax\n", dloc->stack_off);
                oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], 1\n", dloc->stack_off - 8u);
            } else {
                emit_single_loc_copy(cg, cg->ra.val_locs[inst->result], cg->ra.val_locs[inst->op0]);
            }
            break;
        }

        case OC_IR_SLOT_ADDR: {
            uint32_t soff = cg->ra.slot_offs[inst->slot];
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            oc_strbuf_push_fmt(cg->out, "    lea %s, [rbp - %" PRIu32 "]\n",
                               oc_x64_reg_name(dst, 8u), soff);
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_SLOT_LOAD: {
            uint32_t soff = cg->ra.slot_offs[inst->slot];
            OcValLoc src = { .kind = OC_LOC_STACK, .stack_off = soff,
                             .size = (uint32_t)oc_type_storage_size(inst->type) };
            emit_single_loc_copy(cg, cg->ra.val_locs[inst->result], src);
            break;
        }

        case OC_IR_SLOT_STORE: {
            uint32_t soff = cg->ra.slot_offs[inst->slot];
            OcValLoc dst = { .kind = OC_LOC_STACK, .stack_off = soff,
                             .size = (uint32_t)oc_type_storage_size(cg->fn->slots[inst->slot].type) };
            emit_single_loc_copy(cg, dst, cg->ra.val_locs[inst->op0]);
            break;
        }

        case OC_IR_FIELD_ADDR: {
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            OcX64Reg base = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
            if (inst->imm_u64 == 0u) {
                emit_mov_rr(cg, dst, base);
            } else {
                oc_strbuf_push_fmt(cg->out, "    lea %s, [%s + %" PRIu64 "]\n",
                                   oc_x64_reg_name(dst, 8u), oc_x64_reg_name(base, 8u), inst->imm_u64);
                if (cg->stats != NULL) cg->stats->lea_folded++;
            }
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_INDEX_ADDR:
        case OC_IR_PTR_ADD: {
            const OcType *elem_ty = (inst->type != NULL && oc_type_is_pointer_like(inst->type))
                ? inst->type->as.ptr.elem
                : cg->mod->types->ty_u8;
            uint64_t es = 1u, ea = 1u;
            oc_type_layout((OcType *)elem_ty, &es, &ea);
            if (es == 0u) es = 1u;

            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            OcX64Reg base = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
            OcX64Reg idx = get_val_in_reg(cg, inst->op1, OC_REG_R10);

            /* Sign/zero extend 32-bit index to 64-bit if needed */
            const OcType *idx_ty = cg->fn->values[inst->op1].type;
            if (oc_type_scalar_bytes(idx_ty) == 4u) {
                if (oc_type_is_signed_int(idx_ty)) {
                    oc_strbuf_push_fmt(cg->out, "    movsxd r10, %s\n", oc_x64_reg_name(idx, 4u));
                } else {
                    oc_strbuf_push_fmt(cg->out, "    mov r10d, %s\n", oc_x64_reg_name(idx, 4u));
                }
                idx = OC_REG_R10;
            }

            if (es == 1u || es == 2u || es == 4u || es == 8u) {
                if (es == 1u) {
                    oc_strbuf_push_fmt(cg->out, "    lea %s, [%s + %s]\n",
                                       oc_x64_reg_name(dst, 8u), oc_x64_reg_name(base, 8u),
                                       oc_x64_reg_name(idx, 8u));
                } else {
                    oc_strbuf_push_fmt(cg->out, "    lea %s, [%s + %s*%" PRIu64 "]\n",
                                       oc_x64_reg_name(dst, 8u), oc_x64_reg_name(base, 8u),
                                       oc_x64_reg_name(idx, 8u), es);
                }
                if (cg->stats != NULL) cg->stats->lea_folded++;
            } else {
                oc_strbuf_push_fmt(cg->out, "    imul r10, %s, %" PRIu64 "\n",
                                   oc_x64_reg_name(idx, 8u), es);
                oc_strbuf_push_fmt(cg->out, "    lea %s, [%s + r10]\n",
                                   oc_x64_reg_name(dst, 8u), oc_x64_reg_name(base, 8u));
            }
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_LOAD: {
            OcX64Reg ptr = get_val_in_reg(cg, inst->op0, OC_REG_R10);
            OcValClass vc = oc_type_val_class(inst->type);
            OcValLoc dloc = cg->ra.val_locs[inst->result];

            if (vc == OC_VCLASS_INT) {
                OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
                uint32_t w = oc_type_scalar_bytes(inst->type);
                bool is_s = oc_type_is_signed_int(inst->type);
                if (w == 1u) {
                    oc_strbuf_push_fmt(cg->out, "    %s %s, byte ptr [%s]\n",
                                       is_s ? "movsx" : "movzx",
                                       oc_x64_reg_name(dst, 4u), oc_x64_reg_name(ptr, 8u));
                } else if (w == 2u) {
                    oc_strbuf_push_fmt(cg->out, "    %s %s, word ptr [%s]\n",
                                       is_s ? "movsx" : "movzx",
                                       oc_x64_reg_name(dst, 4u), oc_x64_reg_name(ptr, 8u));
                } else if (w == 4u) {
                    oc_strbuf_push_fmt(cg->out, "    mov %s, dword ptr [%s]\n",
                                       oc_x64_reg_name(dst, 4u), oc_x64_reg_name(ptr, 8u));
                } else {
                    oc_strbuf_push_fmt(cg->out, "    mov %s, qword ptr [%s]\n",
                                       oc_x64_reg_name(dst, 8u), oc_x64_reg_name(ptr, 8u));
                }
                if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            } else if (vc == OC_VCLASS_FLOAT) {
                if (inst->type->kind == OC_TY_F32) {
                    oc_strbuf_push_fmt(cg->out, "    movss xmm0, dword ptr [%s]\n", oc_x64_reg_name(ptr, 8u));
                    oc_strbuf_push_fmt(cg->out, "    movss dword ptr [rbp - %" PRIu32 "], xmm0\n", dloc.stack_off);
                } else {
                    oc_strbuf_push_fmt(cg->out, "    movsd xmm0, qword ptr [%s]\n", oc_x64_reg_name(ptr, 8u));
                    oc_strbuf_push_fmt(cg->out, "    movsd qword ptr [rbp - %" PRIu32 "], xmm0\n", dloc.stack_off);
                }
            } else {
                emit_mem_copy_words(cg, OC_REG_RBP, dloc.stack_off, ptr, 0u, dloc.size, true, false);
            }
            break;
        }

        case OC_IR_STORE: {
            OcX64Reg ptr = get_val_in_reg(cg, inst->op0, OC_REG_R10);
            const OcType *vt = cg->fn->values[inst->op1].type;
            OcValClass vc = oc_type_val_class(vt);

            if (vc == OC_VCLASS_INT) {
                OcX64Reg val = get_val_in_reg(cg, inst->op1, OC_REG_RAX);
                uint32_t w = oc_type_scalar_bytes(vt);
                const char *sz = (w == 1u) ? "byte" : (w == 2u) ? "word" : (w == 4u) ? "dword" : "qword";
                oc_strbuf_push_fmt(cg->out, "    mov %s ptr [%s], %s\n",
                                   sz, oc_x64_reg_name(ptr, 8u), oc_x64_reg_name(val, w));
            } else if (vc == OC_VCLASS_FLOAT) {
                const OcValLoc *vloc = &cg->ra.val_locs[inst->op1];
                if (vt->kind == OC_TY_F32) {
                    oc_strbuf_push_fmt(cg->out, "    movss xmm0, dword ptr [rbp - %" PRIu32 "]\n", vloc->stack_off);
                    oc_strbuf_push_fmt(cg->out, "    movss dword ptr [%s], xmm0\n", oc_x64_reg_name(ptr, 8u));
                } else {
                    oc_strbuf_push_fmt(cg->out, "    movsd xmm0, qword ptr [rbp - %" PRIu32 "]\n", vloc->stack_off);
                    oc_strbuf_push_fmt(cg->out, "    movsd qword ptr [%s], xmm0\n", oc_x64_reg_name(ptr, 8u));
                }
            } else {
                const OcValLoc *vloc = &cg->ra.val_locs[inst->op1];
                emit_mem_copy_words(cg, ptr, 0u, OC_REG_RBP, vloc->stack_off, vloc->size, false, true);
            }
            break;
        }

        case OC_IR_SLICE_PTR: {
            const OcValLoc *sloc = &cg->ra.val_locs[inst->op0];
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            oc_strbuf_push_fmt(cg->out, "    mov %s, qword ptr [rbp - %" PRIu32 "]\n",
                               oc_x64_reg_name(dst, 8u), sloc->stack_off);
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_SLICE_LEN: {
            const OcValLoc *sloc = &cg->ra.val_locs[inst->op0];
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            oc_strbuf_push_fmt(cg->out, "    mov %s, qword ptr [rbp - %" PRIu32 "]\n",
                               oc_x64_reg_name(dst, 8u), sloc->stack_off - 8u);
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_SLICE_MAKE: {
            const OcValLoc *dloc = &cg->ra.val_locs[inst->result];
            OcX64Reg rptr = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
            OcX64Reg rlen = get_val_in_reg(cg, inst->op1, OC_REG_R10);
            oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], %s\n",
                               dloc->stack_off, oc_x64_reg_name(rptr, 8u));
            oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], %s\n",
                               dloc->stack_off - 8u, oc_x64_reg_name(rlen, 8u));
            break;
        }

        case OC_IR_OPT_SOME: {
            OcValClass vc = oc_type_val_class(inst->type);
            if (vc == OC_VCLASS_INT) {
                emit_single_loc_copy(cg, cg->ra.val_locs[inst->result], cg->ra.val_locs[inst->op0]);
            } else {
                const OcValLoc *dloc = &cg->ra.val_locs[inst->result];
                uint32_t payload_sz = dloc->size >= 16u ? (dloc->size - 8u) : 8u;
                OcValLoc pdst = { .kind = OC_LOC_STACK, .stack_off = dloc->stack_off, .size = payload_sz };
                emit_single_loc_copy(cg, pdst, cg->ra.val_locs[inst->op0]);
                oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], 1\n",
                                   dloc->stack_off - payload_sz);
            }
            break;
        }

        case OC_IR_OPT_IS_SOME: {
            const OcType *ot = cg->fn->values[inst->op0].type;
            if (oc_type_val_class(ot) == OC_VCLASS_INT) {
                OcX64Reg r = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
                oc_strbuf_push_fmt(cg->out, "    test %s, %s\n    setne al\n    movzx eax, al\n",
                                   oc_x64_reg_name(r, 8u), oc_x64_reg_name(r, 8u));
            } else {
                const OcValLoc *oloc = &cg->ra.val_locs[inst->op0];
                uint32_t payload_sz = oloc->size >= 16u ? (oloc->size - 8u) : 8u;
                oc_strbuf_push_fmt(cg->out, "    cmp qword ptr [rbp - %" PRIu32 "], 0\n    setne al\n    movzx eax, al\n",
                                   oloc->stack_off - payload_sz);
            }
            emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
            break;
        }

        case OC_IR_OPT_UNWRAP: {
            const OcType *ot = cg->fn->values[inst->op0].type;
            if (oc_type_val_class(ot) == OC_VCLASS_INT) {
                emit_single_loc_copy(cg, cg->ra.val_locs[inst->result], cg->ra.val_locs[inst->op0]);
            } else {
                const OcValLoc *oloc = &cg->ra.val_locs[inst->op0];
                uint32_t payload_sz = oloc->size >= 16u ? (oloc->size - 8u) : 8u;
                OcValLoc src = { .kind = OC_LOC_STACK, .stack_off = oloc->stack_off, .size = payload_sz };
                emit_single_loc_copy(cg, cg->ra.val_locs[inst->result], src);
            }
            break;
        }

        case OC_IR_ERR_OK: {
            const OcValLoc *dloc = &cg->ra.val_locs[inst->result];
            uint32_t payload_sz = dloc->size >= 16u ? (dloc->size - 8u) : 8u;
            OcValLoc pdst = { .kind = OC_LOC_STACK, .stack_off = dloc->stack_off, .size = payload_sz };
            emit_single_loc_copy(cg, pdst, cg->ra.val_locs[inst->op0]);
            oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], 0\n",
                               dloc->stack_off - payload_sz);
            break;
        }

        case OC_IR_ERR_FAIL: {
            OcValClass vc = oc_type_val_class(inst->type);
            if (vc == OC_VCLASS_INT) {
                OcValLoc dloc = cg->ra.val_locs[inst->result];
                OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
                emit_load_imm64(cg, dst, (uint64_t)inst->field_idx);
                if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            } else {
                const OcValLoc *dloc = &cg->ra.val_locs[inst->result];
                uint32_t payload_sz = dloc->size >= 16u ? (dloc->size - 8u) : 8u;
                oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], %" PRIu32 "\n",
                                   dloc->stack_off, inst->field_idx);
                oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], 1\n",
                                   dloc->stack_off - payload_sz);
            }
            break;
        }

        case OC_IR_ERR_IS_ERR: {
            const OcValLoc *eloc = &cg->ra.val_locs[inst->op0];
            uint32_t payload_sz = eloc->size >= 16u ? (eloc->size - 8u) : 8u;
            oc_strbuf_push_fmt(cg->out, "    cmp qword ptr [rbp - %" PRIu32 "], 0\n    setne al\n    movzx eax, al\n",
                               eloc->stack_off - payload_sz);
            emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
            break;
        }

        case OC_IR_ERR_UNWRAP_OK:
        case OC_IR_ERR_UNWRAP_ERR: {
            const OcValLoc *eloc = &cg->ra.val_locs[inst->op0];
            uint32_t payload_sz = (inst->op == OC_IR_ERR_UNWRAP_OK && eloc->size >= 16u)
                ? (eloc->size - 8u) : 8u;
            OcValLoc src = { .kind = OC_LOC_STACK, .stack_off = eloc->stack_off, .size = payload_sz };
            emit_single_loc_copy(cg, cg->ra.val_locs[inst->result], src);
            break;
        }

        case OC_IR_ENUM_MAKE: {
            OcValClass vc = oc_type_val_class(inst->type);
            if (vc == OC_VCLASS_INT) {
                OcValLoc dloc = cg->ra.val_locs[inst->result];
                OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
                emit_load_imm64(cg, dst, (uint64_t)inst->field_idx);
                if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            } else {
                const OcValLoc *dloc = &cg->ra.val_locs[inst->result];
                oc_strbuf_push_fmt(cg->out, "    mov dword ptr [rbp - %" PRIu32 "], %" PRIu32 "\n",
                                   dloc->stack_off, inst->field_idx);
                for (size_t a = 0; a < inst->arg_count; a++) {
                    emit_load_val_to_reg(cg, inst->args[a], OC_REG_RAX);
                    oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], rax\n",
                                       dloc->stack_off - (uint32_t)((a + 1u) * 8u));
                }
            }
            break;
        }

        case OC_IR_ENUM_TAG: {
            const OcType *et = cg->fn->values[inst->op0].type;
            if (oc_type_val_class(et) == OC_VCLASS_INT) {
                emit_single_loc_copy(cg, cg->ra.val_locs[inst->result], cg->ra.val_locs[inst->op0]);
            } else {
                const OcValLoc *eloc = &cg->ra.val_locs[inst->op0];
                oc_strbuf_push_fmt(cg->out, "    mov eax, dword ptr [rbp - %" PRIu32 "]\n", eloc->stack_off);
                emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
            }
            break;
        }

        case OC_IR_ENUM_PAYLOAD: {
            const OcValLoc *eloc = &cg->ra.val_locs[inst->op0];
            uint32_t poff = eloc->stack_off - (inst->field_idx + 1u) * 8u;
            OcValLoc src = { .kind = OC_LOC_STACK, .stack_off = poff, .size = 8u };
            emit_single_loc_copy(cg, cg->ra.val_locs[inst->result], src);
            break;
        }

        case OC_IR_BOUNDS_CHECK: {
            cg->need_trap_label = true;
            OcX64Reg ridx = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
            OcX64Reg rlen = get_val_in_reg(cg, inst->op1, OC_REG_R10);
            const OcType *it = cg->fn->values[inst->op0].type;
            if (oc_type_scalar_bytes(it) == 4u) {
                if (oc_type_is_signed_int(it)) {
                    oc_strbuf_push_fmt(cg->out, "    movsxd rax, %s\n", oc_x64_reg_name(ridx, 4u));
                } else {
                    oc_strbuf_push_fmt(cg->out, "    mov eax, %s\n", oc_x64_reg_name(ridx, 4u));
                }
                ridx = OC_REG_RAX;
            }
            oc_strbuf_push_fmt(cg->out, "    cmp %s, %s\n    jae .Lf%" PRIu32 "_trap\n",
                               oc_x64_reg_name(ridx, 8u), oc_x64_reg_name(rlen, 8u), cg->fn_idx);
            break;
        }

        case OC_IR_NULL_CHECK: {
            cg->need_trap_label = true;
            const OcType *ot = cg->fn->values[inst->op0].type;
            if (oc_type_val_class(ot) == OC_VCLASS_INT) {
                OcX64Reg r = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
                oc_strbuf_push_fmt(cg->out, "    test %s, %s\n    jz .Lf%" PRIu32 "_trap\n",
                                   oc_x64_reg_name(r, 8u), oc_x64_reg_name(r, 8u), cg->fn_idx);
            } else {
                const OcValLoc *oloc = &cg->ra.val_locs[inst->op0];
                oc_strbuf_push_fmt(cg->out, "    cmp qword ptr [rbp - %" PRIu32 "], 0\n    je .Lf%" PRIu32 "_trap\n",
                                   oloc->stack_off - 8u, cg->fn_idx);
            }
            break;
        }

        case OC_IR_DIV_ZERO_CHECK: {
            cg->need_trap_label = true;
            uint32_t w = oc_type_scalar_bytes(cg->fn->values[inst->op0].type);
            if (w < 4u) w = 4u;
            OcX64Reg r = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
            oc_strbuf_push_fmt(cg->out, "    test %s, %s\n    jz .Lf%" PRIu32 "_trap\n",
                               oc_x64_reg_name(r, w), oc_x64_reg_name(r, w), cg->fn_idx);
            break;
        }

        case OC_IR_SIMD_BINOP: {
            /* args[0]=dst, args[1]=a, args[2]=b, args[3]=len; imm_u64=elem OcIrOp */
            uint32_t lid = cg->edge_label_counter++;
            OcIrOp eop = (OcIrOp)inst->imm_u64;
            bool is_f32 = (inst->type != NULL && inst->type->kind == OC_TY_F32);
            const char *vec_op = is_f32
                ? ((eop == OC_IR_SUB) ? "subps" : (eop == OC_IR_MUL) ? "mulps" : "addps")
                : ((eop == OC_IR_SUB || eop == OC_IR_WRAP_SUB) ? "psubd" : "paddd");
            const char *scl_op = is_f32
                ? ((eop == OC_IR_SUB) ? "subss" : (eop == OC_IR_MUL) ? "mulss" : "addss")
                : ((eop == OC_IR_SUB || eop == OC_IR_WRAP_SUB) ? "sub" : "add");

            /* Stage 4 arguments on stack, save 4 scratch regs (rcx, rdx, rsi, rdi) */
            for (size_t a = 0; a < 4u; a++) {
                emit_load_val_to_reg(cg, inst->args[a], OC_REG_RAX);
                oc_strbuf_push_cstr(cg->out, "    push rax\n");
            }
            oc_strbuf_push_cstr(cg->out, "    push rcx\n    push rdx\n    push rsi\n    push rdi\n");
            oc_strbuf_push_cstr(cg->out,
                                "    mov rdx, qword ptr [rsp + 56]\n"
                                "    mov rsi, qword ptr [rsp + 48]\n"
                                "    mov rdi, qword ptr [rsp + 40]\n"
                                "    mov rcx, qword ptr [rsp + 32]\n");
            if (oc_type_scalar_bytes(cg->fn->values[inst->args[3]].type) == 4u) {
                oc_strbuf_push_cstr(cg->out, "    movsxd rcx, ecx\n");
            }
            /* Vector loop: process 4 elements (16 bytes) per iteration */
            oc_strbuf_push_fmt(cg->out,
                               "    xor eax, eax\n"
                               "    mov r10, rcx\n"
                               "    and r10, -4\n"
                               ".Lf%" PRIu32 "_vloop%" PRIu32 ":\n"
                               "    cmp rax, r10\n"
                               "    jge .Lf%" PRIu32 "_vtail%" PRIu32 "\n"
                               "    movdqu xmm0, xmmword ptr [rsi + rax*4]\n"
                               "    movdqu xmm1, xmmword ptr [rdi + rax*4]\n"
                               "    %s xmm0, xmm1\n"
                               "    movdqu xmmword ptr [rdx + rax*4], xmm0\n"
                               "    add rax, 4\n"
                               "    jmp .Lf%" PRIu32 "_vloop%" PRIu32 "\n"
                               ".Lf%" PRIu32 "_vtail%" PRIu32 ":\n"
                               "    cmp rax, rcx\n"
                               "    jge .Lf%" PRIu32 "_vdone%" PRIu32 "\n",
                               cg->fn_idx, lid, cg->fn_idx, lid, vec_op,
                               cg->fn_idx, lid, cg->fn_idx, lid, cg->fn_idx, lid);
            if (is_f32) {
                oc_strbuf_push_fmt(cg->out,
                                   "    movss xmm0, dword ptr [rsi + rax*4]\n"
                                   "    %s xmm0, dword ptr [rdi + rax*4]\n"
                                   "    movss dword ptr [rdx + rax*4], xmm0\n",
                                   scl_op);
            } else {
                oc_strbuf_push_fmt(cg->out,
                                   "    mov r11d, dword ptr [rsi + rax*4]\n"
                                   "    %s r11d, dword ptr [rdi + rax*4]\n"
                                   "    mov dword ptr [rdx + rax*4], r11d\n",
                                   scl_op);
            }
            oc_strbuf_push_fmt(cg->out,
                               "    add rax, 1\n"
                               "    jmp .Lf%" PRIu32 "_vtail%" PRIu32 "\n"
                               ".Lf%" PRIu32 "_vdone%" PRIu32 ":\n"
                               "    pop rdi\n    pop rsi\n    pop rdx\n    pop rcx\n"
                               "    add rsp, 32\n",
                               cg->fn_idx, lid, cg->fn_idx, lid);
            if (cg->stats != NULL) cg->stats->simd_loops_emitted++;
            break;
        }

        case OC_IR_CALL:
        case OC_IR_CALL_INDIRECT:
            emit_call(cg, inst);
            break;

        case OC_IR_BR: {
            emit_edge_copies(cg, &inst->br_true);
            if (inst->br_true.target != next_emit_bb) {
                oc_strbuf_push_cstr(cg->out, "    jmp ");
                emit_block_label(cg, inst->br_true.target);
                oc_strbuf_push_char(cg->out, '\n');
            }
            break;
        }

        case OC_IR_BR_COND: {
            bool has_t_copies = (inst->br_true.arg_count > 0);
            bool has_f_copies = (inst->br_false.arg_count > 0);

            /* Emit fused compare flags or test bool */
            const char *jcc_true = "jne";
            const char *jcc_false = "je";
            const OcIrInst *cdef = find_local_def(cg->fn, bid, inst->op0);
            if (cdef != NULL && cg->fused_cmp_val[inst->op0]) {
                if (cdef->op >= OC_IR_CMP_EQ && cdef->op <= OC_IR_CMP_GE) {
                    const OcType *op_ty = cg->fn->values[cdef->op0].type;
                    if (oc_type_is_float(op_ty)) {
                        emit_float_cmp_flags(cg, cdef->op0, cdef->op1, op_ty);
                        jcc_true = cmp_jcc(cdef->op, cg->mod->types->ty_u64, false);
                        jcc_false = cmp_jcc(cdef->op, cg->mod->types->ty_u64, true);
                    } else {
                        emit_int_cmp_flags(cg, cdef->op0, cdef->op1, op_ty);
                        jcc_true = cmp_jcc(cdef->op, op_ty, false);
                        jcc_false = cmp_jcc(cdef->op, op_ty, true);
                    }
                } else if (cdef->op == OC_IR_OPT_IS_SOME) {
                    const OcType *ot = cg->fn->values[cdef->op0].type;
                    if (oc_type_val_class(ot) == OC_VCLASS_INT) {
                        OcX64Reg r = get_val_in_reg(cg, cdef->op0, OC_REG_RAX);
                        oc_strbuf_push_fmt(cg->out, "    test %s, %s\n",
                                           oc_x64_reg_name(r, 8u), oc_x64_reg_name(r, 8u));
                    } else {
                        oc_strbuf_push_fmt(cg->out, "    cmp qword ptr [rbp - %" PRIu32 "], 0\n",
                                           cg->ra.val_locs[cdef->op0].stack_off - 8u);
                    }
                    jcc_true = "jne";
                    jcc_false = "je";
                }
                if (cg->stats != NULL) cg->stats->cmp_branch_fused++;
            } else {
                OcX64Reg rc = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
                oc_strbuf_push_fmt(cg->out, "    test %s, %s\n",
                                   oc_x64_reg_name(rc, 4u), oc_x64_reg_name(rc, 4u));
            }

            if (!has_t_copies && !has_f_copies) {
                if (inst->br_true.target == next_emit_bb) {
                    oc_strbuf_push_fmt(cg->out, "    %s ", jcc_false);
                    emit_block_label(cg, inst->br_false.target);
                    oc_strbuf_push_char(cg->out, '\n');
                } else {
                    oc_strbuf_push_fmt(cg->out, "    %s ", jcc_true);
                    emit_block_label(cg, inst->br_true.target);
                    oc_strbuf_push_char(cg->out, '\n');
                    if (inst->br_false.target != next_emit_bb) {
                        oc_strbuf_push_cstr(cg->out, "    jmp ");
                        emit_block_label(cg, inst->br_false.target);
                        oc_strbuf_push_char(cg->out, '\n');
                    }
                }
            } else {
                uint32_t eid = cg->edge_label_counter++;
                oc_strbuf_push_fmt(cg->out, "    %s .Lf%" PRIu32 "_e%" PRIu32 "_f\n",
                                   jcc_false, cg->fn_idx, eid);
                emit_edge_copies(cg, &inst->br_true);
                oc_strbuf_push_cstr(cg->out, "    jmp ");
                emit_block_label(cg, inst->br_true.target);
                oc_strbuf_push_fmt(cg->out, "\n.Lf%" PRIu32 "_e%" PRIu32 "_f:\n", cg->fn_idx, eid);
                emit_edge_copies(cg, &inst->br_false);
                if (inst->br_false.target != next_emit_bb) {
                    oc_strbuf_push_cstr(cg->out, "    jmp ");
                    emit_block_label(cg, inst->br_false.target);
                    oc_strbuf_push_char(cg->out, '\n');
                }
            }
            break;
        }

        case OC_IR_RET: {
            if (inst->op0 != OC_VAL_INVALID) {
                OcValClass vc = oc_type_val_class(cg->fn->ret_type);
                const OcValLoc *loc = &cg->ra.val_locs[inst->op0];
                if (vc == OC_VCLASS_INT) {
                    emit_load_val_to_reg(cg, inst->op0, OC_REG_RAX);
                } else if (vc == OC_VCLASS_FLOAT) {
                    if (cg->fn->ret_type->kind == OC_TY_F32) {
                        oc_strbuf_push_fmt(cg->out, "    movss xmm0, dword ptr [rbp - %" PRIu32 "]\n", loc->stack_off);
                    } else {
                        oc_strbuf_push_fmt(cg->out, "    movsd xmm0, qword ptr [rbp - %" PRIu32 "]\n", loc->stack_off);
                    }
                } else if (vc == OC_VCLASS_PAIR) {
                    oc_strbuf_push_fmt(cg->out, "    mov rax, qword ptr [rbp - %" PRIu32 "]\n", loc->stack_off);
                    oc_strbuf_push_fmt(cg->out, "    mov rdx, qword ptr [rbp - %" PRIu32 "]\n", loc->stack_off - 8u);
                } else if (vc == OC_VCLASS_AGGREGATE) {
                    if (loc->size <= 8u) {
                        oc_strbuf_push_fmt(cg->out, "    mov rax, qword ptr [rbp - %" PRIu32 "]\n", loc->stack_off);
                    } else if (loc->size <= 16u) {
                        oc_strbuf_push_fmt(cg->out, "    mov rax, qword ptr [rbp - %" PRIu32 "]\n", loc->stack_off);
                        oc_strbuf_push_fmt(cg->out, "    mov rdx, qword ptr [rbp - %" PRIu32 "]\n", loc->stack_off - 8u);
                    } else if (cg->ra.sret_save_off > 0u) {
                        oc_strbuf_push_fmt(cg->out, "    mov r10, qword ptr [rbp - %" PRIu32 "]\n",
                                           cg->ra.sret_save_off);
                        emit_mem_copy_words(cg, OC_REG_R10, 0u, OC_REG_RBP, loc->stack_off,
                                            loc->size, false, true);
                        oc_strbuf_push_cstr(cg->out, "    mov rax, r10\n");
                    }
                }
            }
            emit_epilogue(cg);
            break;
        }

        case OC_IR_UNREACHABLE:
            cg->need_trap_label = true;
            oc_strbuf_push_fmt(cg->out, "    jmp .Lf%" PRIu32 "_trap\n", cg->fn_idx);
            break;
    }
}

/* --- Function Emission --- */

static void detect_fusable_cmps(OcX64Ctx *cg) {
    const OcIrFn *fn = cg->fn;
    size_t nv = fn->val_count;
    cg->fused_cmp_val = (bool *)calloc(nv > 0 ? nv : 1u, sizeof(bool));
    uint32_t *uses = (uint32_t *)calloc(nv > 0 ? nv : 1u, sizeof(uint32_t));
    OC_ASSERT(cg->fused_cmp_val && uses);

    for (size_t r = 0; r < cg->ra.block_order_count; r++) {
        const OcIrBlock *blk = &fn->blocks[cg->ra.block_order[r]];
        for (size_t i = 0; i < blk->inst_count; i++) {
            const OcIrInst *inst = &blk->insts[i];
            if (inst->is_dead) continue;
            if (inst->op0 != OC_VAL_INVALID && inst->op0 < nv) uses[inst->op0]++;
            if (inst->op1 != OC_VAL_INVALID && inst->op1 < nv) uses[inst->op1]++;
            for (size_t a = 0; a < inst->arg_count; a++) {
                if (inst->args[a] < nv) uses[inst->args[a]]++;
            }
            for (size_t a = 0; a < inst->br_true.arg_count; a++) {
                if (inst->br_true.args[a] < nv) uses[inst->br_true.args[a]]++;
            }
            for (size_t a = 0; a < inst->br_false.arg_count; a++) {
                if (inst->br_false.args[a] < nv) uses[inst->br_false.args[a]]++;
            }
        }
    }

    /* Fuse cmp/opt.is_some directly preceding br_cond in the same block when single-use */
    for (size_t r = 0; r < cg->ra.block_order_count; r++) {
        OcBlockId bid = cg->ra.block_order[r];
        const OcIrBlock *blk = &fn->blocks[bid];
        if (blk->inst_count < 2u) continue;
        const OcIrInst *term = &blk->insts[blk->inst_count - 1u];
        const OcIrInst *prev = &blk->insts[blk->inst_count - 2u];
        if (term->op == OC_IR_BR_COND && prev->result == term->op0 &&
            term->op0 < nv && uses[term->op0] == 1u) {
            if ((prev->op >= OC_IR_CMP_EQ && prev->op <= OC_IR_CMP_GE) ||
                prev->op == OC_IR_OPT_IS_SOME) {
                cg->fused_cmp_val[term->op0] = true;
            }
        }
    }

    free(uses);
}

static void emit_function(OcX64Ctx *cg, const OcIrFn *fn, uint32_t fn_idx) {
    if (fn->is_extern) return;

    cg->fn = fn;
    cg->fn_idx = fn_idx;
    cg->need_trap_label = false;
    cg->edge_label_counter = 0u;
    oc_regalloc_run(fn, cg->target, &cg->ra);
    detect_fusable_cmps(cg);

    if (cg->stats != NULL) {
        cg->stats->functions_emitted++;
        cg->stats->regs_assigned += cg->ra.regs_assigned;
        cg->stats->spills += cg->ra.spills;
        cg->stats->copies_coalesced += cg->ra.copies_coalesced;
    }

    oc_strbuf_push_cstr(cg->out, ".globl ");
    emit_mangled_name(cg->out, fn->name);
    oc_strbuf_push_char(cg->out, '\n');
    if (cg->target->kind == OC_TARGET_SYSV) {
        oc_strbuf_push_cstr(cg->out, ".type ");
        emit_mangled_name(cg->out, fn->name);
        oc_strbuf_push_cstr(cg->out, ", @function\n");
    }
    emit_mangled_name(cg->out, fn->name);
    oc_strbuf_push_cstr(cg->out, ":\n");

    /* Prologue */
    oc_strbuf_push_cstr(cg->out, "    push rbp\n    mov rbp, rsp\n");
    if (cg->ra.frame_size > 0u) {
        oc_strbuf_push_fmt(cg->out, "    sub rsp, %" PRIu32 "\n", cg->ra.frame_size);
    }
    for (size_t k = 0; k < cg->ra.used_callee_count; k++) {
        uint32_t off = cg->ra.local_bytes + (uint32_t)((k + 1u) * 8u);
        oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], %s\n",
                           off, oc_x64_reg_name(cg->ra.used_callee_regs[k], 8u));
    }

    /* Unpack incoming ABI parameters into entry block parameter locations */
    const OcTargetInfo *t = cg->target;
    const OcIrBlock *entry = &fn->blocks[0];
    OcCopyOp entry_copies[16];
    size_t entry_copy_count = 0;

    uint32_t gpr_idx = 0;
    uint32_t xmm_idx = 0;
    uint32_t stack_slot = 0;

    if (cg->ra.sret_save_off > 0u) {
        oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], %s\n",
                           cg->ra.sret_save_off, oc_x64_reg_name(t->arg_gprs[gpr_idx], 8u));
        gpr_idx++;
    }

    for (size_t p = 0; p < entry->param_count; p++) {
        OcValId pv = entry->params[p];
        const OcType *pt = fn->values[pv].type;
        OcValClass vc = oc_type_val_class(pt);
        OcValLoc ploc = cg->ra.val_locs[pv];

        if (vc == OC_VCLASS_FLOAT) {
            uint32_t slot_idx = (t->kind == OC_TARGET_WIN64) ? gpr_idx : xmm_idx;
            if (slot_idx < t->arg_xmm_count) {
                if (pt->kind == OC_TY_F32) {
                    oc_strbuf_push_fmt(cg->out, "    movss dword ptr [rbp - %" PRIu32 "], xmm%" PRIu32 "\n",
                                       ploc.stack_off, slot_idx);
                } else {
                    oc_strbuf_push_fmt(cg->out, "    movsd qword ptr [rbp - %" PRIu32 "], xmm%" PRIu32 "\n",
                                       ploc.stack_off, slot_idx);
                }
                if (t->kind == OC_TARGET_WIN64) gpr_idx++;
                xmm_idx++;
            } else {
                uint32_t in_off = 16u + t->shadow_space + stack_slot * 8u;
                oc_strbuf_push_fmt(cg->out, "    mov rax, qword ptr [rbp + %" PRIu32 "]\n", in_off);
                oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], rax\n", ploc.stack_off);
                stack_slot++;
            }
        } else if (vc == OC_VCLASS_PAIR) {
            for (uint32_t w = 0; w < 2u; w++) {
                uint32_t dst_off = ploc.stack_off - w * 8u;
                if (gpr_idx < t->arg_gpr_count) {
                    OcValLoc d = { .kind = OC_LOC_STACK, .stack_off = dst_off, .size = 8u };
                    OcValLoc s = { .kind = OC_LOC_REG, .reg = t->arg_gprs[gpr_idx], .size = 8u };
                    entry_copies[entry_copy_count++] = (OcCopyOp){ .dst = d, .src = s, .done = false };
                    gpr_idx++;
                } else {
                    uint32_t in_off = 16u + t->shadow_space + stack_slot * 8u;
                    oc_strbuf_push_fmt(cg->out, "    mov rax, qword ptr [rbp + %" PRIu32 "]\n", in_off);
                    oc_strbuf_push_fmt(cg->out, "    mov qword ptr [rbp - %" PRIu32 "], rax\n", dst_off);
                    stack_slot++;
                }
            }
        } else if (vc == OC_VCLASS_AGGREGATE && ploc.size > 8u) {
            /* Received pointer to caller-allocated aggregate */
            OcX64Reg ptr_r = OC_REG_RAX;
            if (gpr_idx < t->arg_gpr_count) {
                ptr_r = t->arg_gprs[gpr_idx++];
            } else {
                uint32_t in_off = 16u + t->shadow_space + stack_slot * 8u;
                oc_strbuf_push_fmt(cg->out, "    mov rax, qword ptr [rbp + %" PRIu32 "]\n", in_off);
                stack_slot++;
            }
            emit_mem_copy_words(cg, OC_REG_RBP, ploc.stack_off, ptr_r, 0u, ploc.size, true, false);
        } else {
            if (gpr_idx < t->arg_gpr_count) {
                OcValLoc s = { .kind = OC_LOC_REG, .reg = t->arg_gprs[gpr_idx], .size = 8u };
                entry_copies[entry_copy_count++] = (OcCopyOp){ .dst = ploc, .src = s, .done = false };
                gpr_idx++;
            } else {
                uint32_t in_off = 16u + t->shadow_space + stack_slot * 8u;
                oc_strbuf_push_fmt(cg->out, "    mov rax, qword ptr [rbp + %" PRIu32 "]\n", in_off);
                emit_store_reg_to_val(cg, OC_REG_RAX, pv);
                stack_slot++;
            }
        }
    }

    emit_parallel_copies(cg, entry_copies, entry_copy_count);

    /* Emit basic blocks in RPO order */
    for (size_t r = 0; r < cg->ra.block_order_count; r++) {
        OcBlockId bid = cg->ra.block_order[r];
        OcBlockId next_bid = (r + 1u < cg->ra.block_order_count)
            ? cg->ra.block_order[r + 1u]
            : OC_BLOCK_INVALID;
        const OcIrBlock *blk = &fn->blocks[bid];

        if (r > 0) {
            emit_block_label(cg, bid);
            oc_strbuf_push_cstr(cg->out, ":\n");
        }
        for (size_t i = 0; i < blk->inst_count; i++) {
            if (cg->emit_debug_info && blk->insts[i].debug_line > 0 &&
                blk->insts[i].debug_line != cg->last_debug_line) {
                cg->last_debug_line = blk->insts[i].debug_line;
                oc_strbuf_push_fmt(cg->out, "    .loc 1 %" PRIu32 " 0\n", cg->last_debug_line);
            }
            emit_inst(cg, bid, &blk->insts[i], next_bid);
        }
    }

    if (cg->need_trap_label) {
        oc_strbuf_push_fmt(cg->out, ".Lf%" PRIu32 "_trap:\n    ud2\n", cg->fn_idx);
    }

    oc_strbuf_push_char(cg->out, '\n');

    free(cg->fused_cmp_val);
    cg->fused_cmp_val = NULL;
    oc_regalloc_free(&cg->ra);
}

bool oc_x64_emit_module_ex(const OcIrModule *mod, OcTargetKind target_kind,
                           const OcCodegenOptions *opts, OcStrBuf *out_asm,
                           OcCodegenStats *stats, OcDiagEngine *diag) {
    OC_ASSERT(mod != NULL && out_asm != NULL);

    OcX64Ctx cg;
    memset(&cg, 0, sizeof(cg));
    cg.mod = mod;
    cg.target = oc_target_info(target_kind);
    cg.out = out_asm;
    cg.stats = stats;
    cg.diag = diag;
    cg.emit_debug_info = (opts != NULL && opts->emit_debug_info);

    oc_strbuf_push_cstr(out_asm, ".intel_syntax noprefix\n");
    if (cg.emit_debug_info && mod->source != NULL && mod->source->path != NULL) {
        oc_strbuf_push_cstr(out_asm, ".file 1 \"");
        for (const char *p = mod->source->path; *p != '\0'; p++) {
            if (*p == '\\') oc_strbuf_push_cstr(out_asm, "/");
            else if (*p == '"') oc_strbuf_push_cstr(out_asm, "\\\"");
            else oc_strbuf_push_char(out_asm, *p);
        }
        oc_strbuf_push_cstr(out_asm, "\"\n");
    }
    oc_strbuf_push_cstr(out_asm, ".text\n\n");

    /* Emit extern symbol declarations */
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (mod->fns[i]->is_extern) {
            oc_strbuf_push_cstr(out_asm, ".extern ");
            emit_mangled_name(out_asm, mod->fns[i]->name);
            oc_strbuf_push_char(out_asm, '\n');
        }
    }
    if (mod->fn_count > 0) {
        oc_strbuf_push_char(out_asm, '\n');
    }

    for (size_t i = 0; i < mod->fn_count; i++) {
        cg.last_debug_line = 0;
        emit_function(&cg, mod->fns[i], (uint32_t)i);
    }

    /* Emit read-only constant pool (strings & floats) */
    if (cg.string_count > 0 || cg.float_count > 0) {
        oc_strbuf_push_fmt(out_asm, "%s\n", cg.target->rodata_section);

        for (size_t i = 0; i < cg.string_count; i++) {
            const OcStrPoolEntry *e = &cg.strings[i];
            oc_strbuf_push_fmt(out_asm, ".Lstr_%" PRIu32 ":\n    .byte ", e->id);
            for (size_t b = 0; b < e->len; b++) {
                oc_strbuf_push_fmt(out_asm, "%u, ", (unsigned)e->bytes[b]);
            }
            oc_strbuf_push_cstr(out_asm, "0\n");
        }

        for (size_t i = 0; i < cg.float_count; i++) {
            const OcFloatPoolEntry *e = &cg.floats[i];
            oc_strbuf_push_fmt(out_asm, ".balign %u\n.Lflt_%" PRIu32 ":\n",
                               e->is_f32 ? 4u : 8u, e->id);
            if (e->is_f32) {
                oc_strbuf_push_fmt(out_asm, "    .long 0x%" PRIx64 "\n", e->bits);
            } else {
                oc_strbuf_push_fmt(out_asm, "    .quad 0x%" PRIx64 "\n", e->bits);
            }
        }
    }

    if (cg.target->emit_gnu_stack_note) {
        oc_strbuf_push_cstr(out_asm, "\n.section .note.GNU-stack,\"\",@progbits\n");
    }

    if (opts == NULL || !opts->disable_peephole) {
        size_t pedits = oc_x64_peephole_optimize(out_asm);
        if (stats != NULL) stats->peephole_edits += pedits;
    }

    for (size_t i = 0; i < cg.string_count; i++) {
        free(cg.strings[i].bytes);
    }
    free(cg.strings);
    free(cg.floats);
    return true;
}

bool oc_x64_emit_module(const OcIrModule *mod, OcTargetKind target_kind,
                        OcStrBuf *out_asm, OcCodegenStats *stats, OcDiagEngine *diag) {
    return oc_x64_emit_module_ex(mod, target_kind, NULL, out_asm, stats, diag);
}
