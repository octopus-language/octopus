#include "backend/x64_codegen.h"
#include "backend/peephole.h"
#include "backend/regalloc.h"
#include "common/map.h"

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

/* Why a runtime safety check failed; selects the panic message. */
typedef enum {
    OC_TRAP_BOUNDS = 0,
    OC_TRAP_NULL,
    OC_TRAP_DIV_ZERO,
    OC_TRAP_OVERFLOW,
    OC_TRAP_DIV_OVERFLOW,
    OC_TRAP_SHIFT,
    OC_TRAP_UNREACHABLE
} OcTrapKind;

typedef struct {
    OcTrapKind kind;
    uint32_t line;
    OcStr msg; /* Custom reason (`assert`, `@panic`), string-literal escaped; empty if none */
} OcTrapSite;

typedef struct {
    const OcIrModule *mod;
    const OcTargetInfo *target;
    OcMachModule *mach;
    OcCodegenStats *stats;
    OcDiagEngine *diag;
    bool emit_debug_info;
    uint32_t last_debug_line;
    OcPtrMap debug_file_map; /* const OcSourceFile* -> (void*)(uintptr_t)file_id */
    size_t debug_file_count;
    uint32_t cur_debug_file;

    OcStrPoolEntry *strings;
    size_t string_count;
    size_t string_cap;
    OcHashIndex string_index;

    OcFloatPoolEntry *floats;
    size_t float_count;
    size_t float_cap;
    OcHashIndex float_index;

    /* Runtime safety-check failure sites of the current function (deduplicated) */
    OcTrapSite *traps;
    size_t trap_count;
    size_t trap_cap;
    OcHashIndex trap_index;
    bool used_panic; /* Module needs the shared `__oc_panic` routine */
    bool used_eprint; /* ... and `__oc_eprint` (run-time panic messages) */

    /* Per-function state */
    const OcIrFn *fn;
    uint32_t fn_idx;
    OcRegAllocResult ra;
    uint32_t edge_label_counter;
    bool *fused_cmp_val; /* Values fused directly into br_cond */
} OcX64Ctx;

/* --- Shorthand Machine-IR Helpers --- */

static inline OcMachOp rbp_mem(uint8_t width, uint32_t neg_off) {
    return oc_mop_mem(width, OC_REG_RBP, -(int32_t)neg_off);
}

static inline OcMachOp rbp_pos_mem(uint8_t width, uint32_t pos_off) {
    return oc_mop_mem(width, OC_REG_RBP, (int32_t)pos_off);
}

static inline OcMachOp rsp_mem(uint8_t width, uint32_t pos_off) {
    return oc_mop_mem(width, OC_REG_RSP, (int32_t)pos_off);
}

static inline uint32_t block_sym(OcX64Ctx *cg, OcBlockId bid) {
    return oc_mach_intern_sym_fmt(cg->mach, ".Lf%" PRIu32 "_b%" PRIu32, cg->fn_idx, bid);
}

static inline uint32_t trap_sym(OcX64Ctx *cg, uint32_t trap) {
    return oc_mach_intern_sym_fmt(cg->mach, ".Lf%" PRIu32 "_trap%" PRIu32, cg->fn_idx, trap);
}

/* --- Symbol & Constant Pool Helpers (O(1) Hash-Indexed) --- */

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static uint32_t intern_string_lit(OcX64Ctx *cg, OcStr lexeme, size_t *out_decoded_len) {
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

    uint64_t h = oc_hash_bytes(buf, len);
    if (cg->string_index.cap > 0u) {
        size_t mask = cg->string_index.cap - 1u;
        for (size_t pos = (size_t)(h & (uint64_t)mask); ; pos = (pos + 1u) & mask) {
            OcHashIndexSlot sl = cg->string_index.slots[pos];
            if (sl.index_plus_1 == 0u) break;
            if (sl.hash != h) continue;
            const OcStrPoolEntry *e = &cg->strings[sl.index_plus_1 - 1u];
            if (e->len == len && (len == 0u || memcmp(e->bytes, buf, len) == 0)) {
                free(buf);
                if (out_decoded_len != NULL) *out_decoded_len = len;
                return e->id;
            }
        }
    }

    if (cg->string_count >= cg->string_cap) {
        size_t nc = cg->string_cap == 0 ? 16u : cg->string_cap * 2u;
        cg->strings = (OcStrPoolEntry *)realloc(cg->strings, nc * sizeof(OcStrPoolEntry));
        OC_ASSERT(cg->strings != NULL);
        cg->string_cap = nc;
    }
    size_t idx = cg->string_count++;
    uint32_t id = (uint32_t)idx;
    cg->strings[idx] = (OcStrPoolEntry){ .id = id, .bytes = buf, .len = len };
    oc_hash_index_insert(&cg->string_index, h, idx);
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

    uint64_t h = oc_hash_combine(oc_hash_u64(bits), is_f32 ? 1u : 0u);
    if (cg->float_index.cap > 0u) {
        size_t mask = cg->float_index.cap - 1u;
        for (size_t pos = (size_t)(h & (uint64_t)mask); ; pos = (pos + 1u) & mask) {
            OcHashIndexSlot sl = cg->float_index.slots[pos];
            if (sl.index_plus_1 == 0u) break;
            if (sl.hash != h) continue;
            const OcFloatPoolEntry *e = &cg->floats[sl.index_plus_1 - 1u];
            if (e->is_f32 == is_f32 && e->bits == bits) {
                return e->id;
            }
        }
    }

    if (cg->float_count >= cg->float_cap) {
        size_t nc = cg->float_cap == 0 ? 16u : cg->float_cap * 2u;
        cg->floats = (OcFloatPoolEntry *)realloc(cg->floats, nc * sizeof(OcFloatPoolEntry));
        OC_ASSERT(cg->floats != NULL);
        cg->float_cap = nc;
    }
    size_t idx = cg->float_count++;
    uint32_t id = (uint32_t)idx;
    cg->floats[idx] = (OcFloatPoolEntry){ .id = id, .bits = bits, .is_f32 = is_f32 };
    oc_hash_index_insert(&cg->float_index, h, idx);
    return id;
}

/* --- Runtime Safety-Check Failures (panics) --- */

#define OC_PANIC_EXIT_CODE 101

static const char *trap_reason(OcTrapKind kind) {
    switch (kind) {
        case OC_TRAP_BOUNDS:       return "index out of bounds";
        case OC_TRAP_NULL:         return "unwrapped a null optional";
        case OC_TRAP_DIV_ZERO:     return "division by zero";
        case OC_TRAP_OVERFLOW:     return "integer overflow";
        case OC_TRAP_DIV_OVERFLOW: return "integer overflow in division";
        case OC_TRAP_SHIFT:        return "shift amount out of range";
        case OC_TRAP_UNREACHABLE:  return "reached unreachable code";
    }
    return "runtime check failed";
}

static uint32_t trap_site_msg(OcX64Ctx *cg, OcTrapKind kind, uint32_t line, OcStr msg) {
    uint64_t h = oc_hash_combine(oc_hash_combine(oc_hash_u64((uint64_t)kind),
                                                 oc_hash_u64((uint64_t)line)),
                                 oc_str_hash(msg));
    if (cg->trap_index.cap > 0u) {
        size_t mask = cg->trap_index.cap - 1u;
        for (size_t pos = (size_t)(h & (uint64_t)mask); ; pos = (pos + 1u) & mask) {
            OcHashIndexSlot sl = cg->trap_index.slots[pos];
            if (sl.index_plus_1 == 0u) break;
            if (sl.hash != h) continue;
            size_t idx = sl.index_plus_1 - 1u;
            if (cg->traps[idx].kind == kind && cg->traps[idx].line == line &&
                oc_str_eq(cg->traps[idx].msg, msg)) {
                return (uint32_t)idx;
            }
        }
    }
    if (cg->trap_count >= cg->trap_cap) {
        size_t nc = cg->trap_cap == 0 ? 8u : cg->trap_cap * 2u;
        cg->traps = (OcTrapSite *)realloc(cg->traps, nc * sizeof(OcTrapSite));
        OC_ASSERT(cg->traps != NULL);
        cg->trap_cap = nc;
    }
    size_t idx = cg->trap_count++;
    cg->traps[idx] = (OcTrapSite){ .kind = kind, .line = line, .msg = msg };
    oc_hash_index_insert(&cg->trap_index, h, idx);
    return (uint32_t)idx;
}

static uint32_t trap_site(OcX64Ctx *cg, OcTrapKind kind, uint32_t line) {
    return trap_site_msg(cg, kind, line, OC_STR_LIT(""));
}

static void push_panic_location(const OcX64Ctx *cg, uint32_t line, OcStrBuf *out) {
    const char *path = (cg->fn->source != NULL && cg->fn->source->path != NULL) ? cg->fn->source->path
                     : (cg->mod->source != NULL && cg->mod->source->path != NULL) ? cg->mod->source->path
                     : "<unknown>";
    oc_strbuf_push_char(out, '"');
    for (const char *p = path; *p != '\0'; p++) {
        if (*p == '\\') oc_strbuf_push_char(out, '/');
        else if (*p == '"') oc_strbuf_push_cstr(out, "\\\"");
        else oc_strbuf_push_char(out, *p);
    }
    if (line > 0u) {
        oc_strbuf_push_fmt(out, ":%" PRIu32, line);
    }
}

static void build_panic_lexeme(const OcX64Ctx *cg, const OcTrapSite *site, OcStrBuf *out) {
    push_panic_location(cg, site->line, out);
    if (site->msg.len > 0) {
        oc_strbuf_push_cstr(out, ": panic: ");
        oc_strbuf_push_str(out, site->msg);
        oc_strbuf_push_cstr(out, "\\n\"");
    } else {
        oc_strbuf_push_fmt(out, ": panic: %s\\n\"", trap_reason(site->kind));
    }
}

static void emit_trap_stubs(OcX64Ctx *cg) {
    if (cg->trap_count == 0) return;
    bool win64 = (cg->target->kind == OC_TARGET_WIN64);
    uint32_t panic_sym = oc_mach_intern_sym_cstr(cg->mach, "__oc_panic");
    for (size_t i = 0; i < cg->trap_count; i++) {
        OcStrBuf lex;
        oc_strbuf_init(&lex);
        build_panic_lexeme(cg, &cg->traps[i], &lex);
        size_t msg_len = 0;
        uint32_t sid = intern_string_lit(cg, oc_strbuf_as_str(&lex), &msg_len);
        oc_strbuf_free(&lex);

        uint32_t str_sym = oc_mach_intern_sym_fmt(cg->mach, ".Lstr_%" PRIu32, sid);
        oc_mach_emit_label(cg->mach, trap_sym(cg, (uint32_t)i));
        oc_mach_emit2(cg->mach, OC_M_LEA,
                      oc_mop_r64(win64 ? OC_REG_RCX : OC_REG_RDI),
                      oc_mop_mem_rip(0u, str_sym, 0));
        oc_mach_emit2(cg->mach, OC_M_MOV,
                      oc_mop_r32(win64 ? OC_REG_RDX : OC_REG_RSI),
                      oc_mop_imm((int64_t)msg_len));
        oc_mach_emit1(cg->mach, OC_M_CALL, oc_mop_sym(panic_sym));
    }
    cg->used_panic = true;
}

/* `__oc_eprint(ptr, len)`: flushes C stdio, writes the bytes to standard error, returns */
static void emit_eprint_routine(OcX64Ctx *cg) {
    bool win64 = (cg->target->kind == OC_TARGET_WIN64);
    uint32_t s_fflush = oc_mach_intern_sym_cstr(cg->mach, "fflush");
    uint32_t s_write  = oc_mach_intern_sym_cstr(cg->mach, win64 ? "_write" : "write");
    uint32_t s_eprint = oc_mach_intern_sym_cstr(cg->mach, "__oc_eprint");
    OcX64Reg a0 = win64 ? OC_REG_RCX : OC_REG_RDI;
    OcX64Reg a1 = win64 ? OC_REG_RDX : OC_REG_RSI;
    OcX64Reg a2 = win64 ? OC_REG_R8 : OC_REG_RDX;

    oc_mach_emit_label(cg->mach, s_eprint);
    oc_mach_emit1(cg->mach, OC_M_PUSH, oc_mop_r64(OC_REG_RBP));
    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RBP), oc_mop_r64(OC_REG_RSP));
    oc_mach_emit2(cg->mach, OC_M_AND, oc_mop_r64(OC_REG_RSP), oc_mop_imm(-16));
    oc_mach_emit2(cg->mach, OC_M_SUB, oc_mop_r64(OC_REG_RSP), oc_mop_imm(48));
    oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, 8u), oc_mop_r64(a0));
    oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, 16u), oc_mop_r64(a1));
    oc_mach_emit2(cg->mach, OC_M_XOR, oc_mop_r32(a0), oc_mop_r32(a0));
    oc_mach_emit1(cg->mach, OC_M_CALL, oc_mop_sym(s_fflush));
    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(a0), oc_mop_imm(2));
    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(a1), rbp_mem(8u, 8u));
    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(a2), rbp_mem(8u, 16u));
    oc_mach_emit1(cg->mach, OC_M_CALL, oc_mop_sym(s_write));
    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RSP), oc_mop_r64(OC_REG_RBP));
    oc_mach_emit1(cg->mach, OC_M_POP, oc_mop_r64(OC_REG_RBP));
    oc_mach_emit0(cg->mach, OC_M_RET);
}

/* `@panic(msg)` with a run-time message: "file:line: panic: " msg "\n", then exit 101 */
static void emit_runtime_panic(OcX64Ctx *cg, const OcIrInst *inst) {
    bool win64 = (cg->target->kind == OC_TARGET_WIN64);
    OcX64Reg a0 = win64 ? OC_REG_RCX : OC_REG_RDI;
    OcX64Reg a1 = win64 ? OC_REG_RDX : OC_REG_RSI;
    uint32_t s_eprint = oc_mach_intern_sym_cstr(cg->mach, "__oc_eprint");
    uint32_t s_panic = oc_mach_intern_sym_cstr(cg->mach, "__oc_panic");

    OcStrBuf lex;
    oc_strbuf_init(&lex);
    push_panic_location(cg, inst->debug_line, &lex);
    oc_strbuf_push_cstr(&lex, ": panic: \"");
    size_t prefix_len = 0;
    uint32_t prefix_id = intern_string_lit(cg, oc_strbuf_as_str(&lex), &prefix_len);
    oc_strbuf_free(&lex);
    size_t nl_len = 0;
    uint32_t nl_id = intern_string_lit(cg, OC_STR_LIT("\"\\n\""), &nl_len);

    oc_mach_emit2(cg->mach, OC_M_LEA, oc_mop_r64(a0),
                  oc_mop_mem_rip(0u, oc_mach_intern_sym_fmt(cg->mach, ".Lstr_%" PRIu32, prefix_id), 0));
    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(a1), oc_mop_imm((int64_t)prefix_len));
    oc_mach_emit1(cg->mach, OC_M_CALL, oc_mop_sym(s_eprint));

    const OcValLoc *mloc = &cg->ra.val_locs[inst->op0];
    OC_ASSERT(mloc->kind == OC_LOC_STACK);
    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(a0), rbp_mem(8u, mloc->stack_off));
    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(a1), rbp_mem(8u, mloc->stack_off - 8u));
    oc_mach_emit1(cg->mach, OC_M_CALL, oc_mop_sym(s_eprint));

    oc_mach_emit2(cg->mach, OC_M_LEA, oc_mop_r64(a0),
                  oc_mop_mem_rip(0u, oc_mach_intern_sym_fmt(cg->mach, ".Lstr_%" PRIu32, nl_id), 0));
    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(a1), oc_mop_imm((int64_t)nl_len));
    oc_mach_emit1(cg->mach, OC_M_CALL, oc_mop_sym(s_panic));
    cg->used_panic = true;
    cg->used_eprint = true;
}

static void emit_panic_routine(OcX64Ctx *cg) {
    bool win64 = (cg->target->kind == OC_TARGET_WIN64);
    const char *write_fn = win64 ? "_write" : "write";
    uint32_t s_fflush = oc_mach_intern_sym_cstr(cg->mach, "fflush");
    uint32_t s_write  = oc_mach_intern_sym_cstr(cg->mach, write_fn);
    uint32_t s_exit   = oc_mach_intern_sym_cstr(cg->mach, "exit");
    uint32_t s_panic  = oc_mach_intern_sym_cstr(cg->mach, "__oc_panic");

    oc_mach_emit_extern(cg->mach, s_fflush);
    oc_mach_emit_extern(cg->mach, s_write);
    oc_mach_emit_extern(cg->mach, s_exit);

    oc_mach_emit_label(cg->mach, s_panic);
    oc_mach_emit1(cg->mach, OC_M_PUSH, oc_mop_r64(OC_REG_RBP));
    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RBP), oc_mop_r64(OC_REG_RSP));
    oc_mach_emit2(cg->mach, OC_M_AND, oc_mop_r64(OC_REG_RSP), oc_mop_imm(-16));
    oc_mach_emit2(cg->mach, OC_M_SUB, oc_mop_r64(OC_REG_RSP), oc_mop_imm(48));

    if (win64) {
        oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, 8u), oc_mop_r64(OC_REG_RCX));
        oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, 16u), oc_mop_r64(OC_REG_RDX));
        oc_mach_emit2(cg->mach, OC_M_XOR, oc_mop_r32(OC_REG_RCX), oc_mop_r32(OC_REG_RCX));
        oc_mach_emit1(cg->mach, OC_M_CALL, oc_mop_sym(s_fflush));
        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_RCX), oc_mop_imm(2));
        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RDX), rbp_mem(8u, 8u));
        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_R8), rbp_mem(8u, 16u));
        oc_mach_emit1(cg->mach, OC_M_CALL, oc_mop_sym(s_write));
        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_RCX), oc_mop_imm(OC_PANIC_EXIT_CODE));
        oc_mach_emit1(cg->mach, OC_M_CALL, oc_mop_sym(s_exit));
    } else {
        oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, 8u), oc_mop_r64(OC_REG_RDI));
        oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, 16u), oc_mop_r64(OC_REG_RSI));
        oc_mach_emit2(cg->mach, OC_M_XOR, oc_mop_r32(OC_REG_RDI), oc_mop_r32(OC_REG_RDI));
        oc_mach_emit1(cg->mach, OC_M_CALL, oc_mop_sym(s_fflush));
        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_RDI), oc_mop_imm(2));
        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RSI), rbp_mem(8u, 8u));
        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RDX), rbp_mem(8u, 16u));
        oc_mach_emit1(cg->mach, OC_M_CALL, oc_mop_sym(s_write));
        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_RDI), oc_mop_imm(OC_PANIC_EXIT_CODE));
        oc_mach_emit1(cg->mach, OC_M_CALL, oc_mop_sym(s_exit));
    }
    oc_mach_emit0(cg->mach, OC_M_UD2);
}

/* --- Low-Level Register/Stack Move Helpers --- */

static void emit_mov_rr(OcX64Ctx *cg, OcX64Reg dst, OcX64Reg src) {
    if (dst == src) return;
    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(dst), oc_mop_r64(src));
}

static void emit_load_val_to_reg(OcX64Ctx *cg, OcValId v, OcX64Reg dst) {
    const OcValLoc *loc = &cg->ra.val_locs[v];
    if (loc->kind == OC_LOC_REG) {
        emit_mov_rr(cg, dst, loc->reg);
    } else if (loc->kind == OC_LOC_STACK) {
        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(dst), rbp_mem(8u, loc->stack_off));
    }
}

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
        oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, loc->stack_off), oc_mop_r64(src));
    }
}

static void emit_load_imm64(OcX64Ctx *cg, OcX64Reg dst, uint64_t val) {
    if (val == 0u) {
        oc_mach_emit2(cg->mach, OC_M_XOR, oc_mop_r32(dst), oc_mop_r32(dst));
    } else if (val <= UINT64_C(0x7FFFFFFF)) {
        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(dst), oc_mop_imm((int64_t)val));
    } else if ((int64_t)val >= INT32_MIN && (int64_t)val <= INT32_MAX) {
        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(dst), oc_mop_imm((int64_t)val));
    } else {
        oc_mach_emit2(cg->mach, OC_M_MOVABS, oc_mop_r64(dst), oc_mop_imm_hex(val));
    }
}

static void emit_mem_copy_words(OcX64Ctx *cg, OcX64Reg dst_ptr, uint32_t dst_disp,
                                OcX64Reg src_ptr, uint32_t src_disp, uint32_t bytes,
                                bool dst_neg_rbp, bool src_neg_rbp) {
    for (uint32_t off = 0; off < bytes; off += 8u) {
        OcMachOp sm = src_neg_rbp
            ? rbp_mem(8u, src_disp - off)
            : oc_mop_mem(8u, src_ptr, (int32_t)(src_disp + off));
        OcMachOp dm = dst_neg_rbp
            ? rbp_mem(8u, dst_disp - off)
            : oc_mop_mem(8u, dst_ptr, (int32_t)(dst_disp + off));
        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RAX), sm);
        oc_mach_emit2(cg->mach, OC_M_MOV, dm, oc_mop_r64(OC_REG_RAX));
    }
}

/* Copies exactly `bytes` bytes (8-byte words, then a 4/2/1-byte tail), so a store of an
 * aggregate whose size is not a multiple of 8 doesn't write past it (into the next field or
 * array element) and a load doesn't read past it */
static void emit_mem_copy_exact(OcX64Ctx *cg, OcX64Reg dst_ptr, uint32_t dst_disp,
                                OcX64Reg src_ptr, uint32_t src_disp, uint32_t bytes,
                                bool dst_neg_rbp, bool src_neg_rbp) {
    uint32_t words = bytes & ~7u;
    emit_mem_copy_words(cg, dst_ptr, dst_disp, src_ptr, src_disp, words, dst_neg_rbp, src_neg_rbp);
    uint32_t off = words;
    static const uint8_t widths[3] = { 4u, 2u, 1u };
    for (size_t k = 0; k < 3u; k++) {
        uint8_t w = widths[k];
        if (bytes - off < w) continue;
        OcMachOp sm = src_neg_rbp
            ? rbp_mem(w, src_disp - off)
            : oc_mop_mem(w, src_ptr, (int32_t)(src_disp + off));
        OcMachOp dm = dst_neg_rbp
            ? rbp_mem(w, dst_disp - off)
            : oc_mop_mem(w, dst_ptr, (int32_t)(dst_disp + off));
        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_gpr(OC_REG_RAX, w), sm);
        oc_mach_emit2(cg->mach, OC_M_MOV, dm, oc_mop_gpr(OC_REG_RAX, w));
        off += w;
    }
}

/* Bytes a value of type `t` occupies in memory (its layout size), capped at its stack home */
static uint32_t mem_image_bytes(const OcType *t, uint32_t home_size) {
    uint64_t sz = 0, al = 1;
    if (!oc_type_layout((OcType *)t, &sz, &al) || sz > home_size) return home_size;
    return (uint32_t)sz;
}

/* --- Parallel Copy Resolver --- */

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
        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(dst.reg), rbp_mem(8u, src.stack_off));
    } else if (dst.kind == OC_LOC_STACK && src.kind == OC_LOC_REG) {
        oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, dst.stack_off), oc_mop_r64(src.reg));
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
        if (out_u != NULL) {
            *out_u = oc_type_is_int(inst->type) ? oc_int_canonical(inst->type, inst->imm_u64) : inst->imm_u64;
        }
        return true;
    }
    return false;
}

static OcMachCC cmp_cc(OcIrOp op, const OcType *ty, bool invert) {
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
        case OC_IR_CMP_EQ: return OC_CC_E;
        case OC_IR_CMP_NE: return OC_CC_NE;
        case OC_IR_CMP_LT: return is_signed ? OC_CC_L : OC_CC_B;
        case OC_IR_CMP_LE: return is_signed ? OC_CC_LE : OC_CC_BE;
        case OC_IR_CMP_GT: return is_signed ? OC_CC_G : OC_CC_A;
        case OC_IR_CMP_GE: return is_signed ? OC_CC_GE : OC_CC_AE;
        default:           return OC_CC_NE;
    }
}

static void emit_int_cmp_flags(OcX64Ctx *cg, OcValId a, OcValId b, const OcType *ty) {
    uint8_t w = (uint8_t)oc_type_scalar_bytes(ty);
    if (w < 4u) w = 4u;
    OcX64Reg ra = get_val_in_reg(cg, a, OC_REG_RAX);
    uint64_t imm = 0;
    if (get_const_int(cg->fn, b, &imm)) {
        int64_t simm = oc_type_is_signed_int(ty)
            ? (w == 4u ? (int64_t)(int32_t)imm : (int64_t)imm)
            : (int64_t)imm;
        if (simm == 0) {
            oc_mach_emit2(cg->mach, OC_M_TEST, oc_mop_gpr(ra, w), oc_mop_gpr(ra, w));
            return;
        }
        if (simm >= INT32_MIN && simm <= INT32_MAX &&
            (oc_type_is_signed_int(ty) || imm <= (uint64_t)INT32_MAX)) {
            oc_mach_emit2(cg->mach, OC_M_CMP, oc_mop_gpr(ra, w), oc_mop_imm(simm));
            return;
        }
    }
    OcX64Reg rb = get_val_in_reg(cg, b, OC_REG_R10);
    oc_mach_emit2(cg->mach, OC_M_CMP, oc_mop_gpr(ra, w), oc_mop_gpr(rb, w));
}

static void emit_float_cmp_flags(OcX64Ctx *cg, OcValId a, OcValId b, const OcType *ty) {
    bool is_f32 = (ty->kind == OC_TY_F32);
    const OcValLoc *la = &cg->ra.val_locs[a];
    const OcValLoc *lb = &cg->ra.val_locs[b];
    if (is_f32) {
        oc_mach_emit2(cg->mach, OC_M_MOVSS, oc_mop_xmm(0u), rbp_mem(4u, la->stack_off));
        oc_mach_emit2(cg->mach, OC_M_UCOMISS, oc_mop_xmm(0u), rbp_mem(4u, lb->stack_off));
    } else {
        oc_mach_emit2(cg->mach, OC_M_MOVSD, oc_mop_xmm(0u), rbp_mem(8u, la->stack_off));
        oc_mach_emit2(cg->mach, OC_M_UCOMISD, oc_mop_xmm(0u), rbp_mem(8u, lb->stack_off));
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

/* --- Call Emission --- */

static bool type_uses_sret(const OcType *t) {
    return t != NULL && oc_type_val_class(t) == OC_VCLASS_AGGREGATE &&
           oc_type_storage_size(t) > 16u;
}

/* --- Integer Width Discipline & Checked Arithmetic --- */

static void emit_canonicalize_narrow(OcX64Ctx *cg, OcValId v, const OcType *ty) {
    if (v == OC_VAL_INVALID || ty == NULL) return;
    bool is_bool = (ty->kind == OC_TY_BOOL);
    if (!is_bool && !oc_type_is_int(ty)) return;
    uint8_t bytes = (uint8_t)oc_type_scalar_bytes(ty);
    if (bytes >= 4u) return;
    bool sgn = !is_bool && oc_type_is_signed_int(ty);
    const OcValLoc *loc = &cg->ra.val_locs[v];
    if (loc->kind != OC_LOC_REG && loc->kind != OC_LOC_STACK) return;
    OcX64Reg r = (loc->kind == OC_LOC_REG) ? loc->reg : OC_REG_RAX;
    if (loc->kind == OC_LOC_STACK) emit_load_val_to_reg(cg, v, OC_REG_RAX);
    oc_mach_emit2(cg->mach, sgn ? OC_M_MOVSX : OC_M_MOVZX, oc_mop_r32(r), oc_mop_gpr(r, bytes));
    if (loc->kind == OC_LOC_STACK) emit_store_reg_to_val(cg, OC_REG_RAX, v);
}

static void emit_narrow_range_check(OcX64Ctx *cg, uint8_t bytes, bool sgn, uint32_t trap) {
    oc_mach_emit2(cg->mach, sgn ? OC_M_MOVSX : OC_M_MOVZX,
                  oc_mop_r32(OC_REG_R11), oc_mop_gpr(OC_REG_RAX, bytes));
    oc_mach_emit2(cg->mach, OC_M_CMP, oc_mop_r32(OC_REG_R11), oc_mop_r32(OC_REG_RAX));
    oc_mach_emit_jcc(cg->mach, OC_CC_NE, trap_sym(cg, trap));
}

static void emit_checked_int_arith(OcX64Ctx *cg, const OcIrInst *inst) {
    const OcType *ty = inst->type;
    uint8_t bytes = (uint8_t)oc_type_scalar_bytes(ty);
    bool sgn = oc_type_is_signed_int(ty);
    uint32_t trap = trap_site(cg, OC_TRAP_OVERFLOW, inst->debug_line);
    OcMachOpcode op = (inst->op == OC_IR_ADD) ? OC_M_ADD
                    : (inst->op == OC_IR_SUB) ? OC_M_SUB : OC_M_IMUL;

    emit_load_val_to_reg(cg, inst->op0, OC_REG_RAX);
    emit_load_val_to_reg(cg, inst->op1, OC_REG_R11);

    if (bytes < 4u) {
        OcMachOpcode ext = sgn ? OC_M_MOVSX : OC_M_MOVZX;
        oc_mach_emit2(cg->mach, ext, oc_mop_r32(OC_REG_RAX), oc_mop_gpr(OC_REG_RAX, bytes));
        oc_mach_emit2(cg->mach, ext, oc_mop_r32(OC_REG_R11), oc_mop_gpr(OC_REG_R11, bytes));
        oc_mach_emit2(cg->mach, op, oc_mop_r32(OC_REG_RAX), oc_mop_r32(OC_REG_R11));
        emit_narrow_range_check(cg, bytes, sgn, trap);
    } else if (inst->op == OC_IR_MUL && !sgn) {
        if (bytes == 4u) {
            oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_RAX), oc_mop_r32(OC_REG_RAX));
            oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_R11), oc_mop_r32(OC_REG_R11));
            oc_mach_emit2(cg->mach, OC_M_IMUL, oc_mop_r64(OC_REG_RAX), oc_mop_r64(OC_REG_R11));
            oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_R11), oc_mop_r64(OC_REG_RAX));
            oc_mach_emit2(cg->mach, OC_M_SHR, oc_mop_r64(OC_REG_R11), oc_mop_imm(32));
            oc_mach_emit_jcc(cg->mach, OC_CC_NE, trap_sym(cg, trap));
        } else {
            oc_mach_emit1(cg->mach, OC_M_MUL, oc_mop_r64(OC_REG_R11));
            oc_mach_emit_jcc(cg->mach, OC_CC_O, trap_sym(cg, trap));
        }
    } else {
        oc_mach_emit2(cg->mach, op, oc_mop_gpr(OC_REG_RAX, bytes), oc_mop_gpr(OC_REG_R11, bytes));
        oc_mach_emit_jcc(cg->mach, sgn ? OC_CC_O : OC_CC_B, trap_sym(cg, trap));
    }
    emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
}

static void emit_call(OcX64Ctx *cg, const OcIrInst *inst) {
    const OcTargetInfo *t = cg->target;

    OcCopyOp reg_copies[32];
    size_t reg_copy_count = 0;
    struct { OcX64Reg reg; uint32_t rbp_off; } post_leas[16];
    size_t post_lea_count = 0;

    uint32_t gpr_idx = 0;
    uint32_t xmm_idx = 0;
    uint32_t stack_slot = 0;
    /* A C variadic callee: Win64 reads float arguments from the integer registers too, and
     * SysV expects the number of vector registers used in AL */
    bool variadic = (inst->op == OC_IR_CALL || inst->op == OC_IR_CALL_INDIRECT) && inst->imm_bool;

    bool uses_sret = (inst->result != OC_VAL_INVALID && type_uses_sret(inst->type));
    if (uses_sret) {
        OC_ASSERT(post_lea_count < OC_ARRAY_LEN(post_leas));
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
                    oc_mach_emit2(cg->mach, OC_M_MOVSS, oc_mop_xmm((uint8_t)slot_idx), rbp_mem(4u, aloc->stack_off));
                } else {
                    oc_mach_emit2(cg->mach, OC_M_MOVSD, oc_mop_xmm((uint8_t)slot_idx), rbp_mem(8u, aloc->stack_off));
                }
                if (variadic && t->kind == OC_TARGET_WIN64) {
                    OcValLoc d = { .kind = OC_LOC_REG, .reg = t->arg_gprs[gpr_idx], .size = 8u };
                    OcValLoc s = { .kind = OC_LOC_STACK, .stack_off = aloc->stack_off, .size = 8u };
                    OC_ASSERT(reg_copy_count < OC_ARRAY_LEN(reg_copies));
                    reg_copies[reg_copy_count++] = (OcCopyOp){ .dst = d, .src = s, .done = false };
                }
                if (t->kind == OC_TARGET_WIN64) gpr_idx++;
                xmm_idx++;
            } else {
                oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RAX), rbp_mem(8u, aloc->stack_off));
                oc_mach_emit2(cg->mach, OC_M_MOV, rsp_mem(8u, t->shadow_space + stack_slot * 8u), oc_mop_r64(OC_REG_RAX));
                stack_slot++;
            }
        } else if (vc == OC_VCLASS_PAIR) {
            for (uint32_t w = 0; w < 2u; w++) {
                uint32_t word_off = aloc->stack_off - w * 8u;
                if (gpr_idx < t->arg_gpr_count) {
                    OcValLoc d = { .kind = OC_LOC_REG, .reg = t->arg_gprs[gpr_idx], .size = 8u };
                    OcValLoc s = { .kind = OC_LOC_STACK, .stack_off = word_off, .size = 8u };
                    OC_ASSERT(reg_copy_count < OC_ARRAY_LEN(reg_copies));
                    reg_copies[reg_copy_count++] = (OcCopyOp){ .dst = d, .src = s, .done = false };
                    gpr_idx++;
                } else {
                    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RAX), rbp_mem(8u, word_off));
                    oc_mach_emit2(cg->mach, OC_M_MOV, rsp_mem(8u, t->shadow_space + stack_slot * 8u), oc_mop_r64(OC_REG_RAX));
                    stack_slot++;
                }
            }
        } else if (vc == OC_VCLASS_AGGREGATE) {
            uint32_t sz = aloc->size;
            if (sz <= 8u) {
                if (gpr_idx < t->arg_gpr_count) {
                    OcValLoc d = { .kind = OC_LOC_REG, .reg = t->arg_gprs[gpr_idx], .size = 8u };
                    OcValLoc s = { .kind = OC_LOC_STACK, .stack_off = aloc->stack_off, .size = 8u };
                    OC_ASSERT(reg_copy_count < OC_ARRAY_LEN(reg_copies));
                    reg_copies[reg_copy_count++] = (OcCopyOp){ .dst = d, .src = s, .done = false };
                    gpr_idx++;
                } else {
                    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RAX), rbp_mem(8u, aloc->stack_off));
                    oc_mach_emit2(cg->mach, OC_M_MOV, rsp_mem(8u, t->shadow_space + stack_slot * 8u), oc_mop_r64(OC_REG_RAX));
                    stack_slot++;
                }
            } else {
                if (gpr_idx < t->arg_gpr_count) {
                    OC_ASSERT(post_lea_count < OC_ARRAY_LEN(post_leas));
                    post_leas[post_lea_count].reg = t->arg_gprs[gpr_idx++];
                    post_leas[post_lea_count].rbp_off = aloc->stack_off;
                    post_lea_count++;
                } else {
                    oc_mach_emit2(cg->mach, OC_M_LEA, oc_mop_r64(OC_REG_RAX), rbp_mem(0u, aloc->stack_off));
                    oc_mach_emit2(cg->mach, OC_M_MOV, rsp_mem(8u, t->shadow_space + stack_slot * 8u), oc_mop_r64(OC_REG_RAX));
                    stack_slot++;
                }
            }
        } else {
            if (gpr_idx < t->arg_gpr_count) {
                OcValLoc d = { .kind = OC_LOC_REG, .reg = t->arg_gprs[gpr_idx], .size = 8u };
                OC_ASSERT(reg_copy_count < OC_ARRAY_LEN(reg_copies));
                reg_copies[reg_copy_count++] = (OcCopyOp){ .dst = d, .src = *aloc, .done = false };
                gpr_idx++;
            } else {
                emit_load_val_to_reg(cg, av, OC_REG_RAX);
                oc_mach_emit2(cg->mach, OC_M_MOV, rsp_mem(8u, t->shadow_space + stack_slot * 8u), oc_mop_r64(OC_REG_RAX));
                stack_slot++;
            }
        }
    }

    if (inst->op == OC_IR_CALL_INDIRECT) {
        emit_load_val_to_reg(cg, inst->op0, OC_REG_R10);
    }

    emit_parallel_copies(cg, reg_copies, reg_copy_count);
    for (size_t i = 0; i < post_lea_count; i++) {
        oc_mach_emit2(cg->mach, OC_M_LEA, oc_mop_r64(post_leas[i].reg), rbp_mem(0u, post_leas[i].rbp_off));
    }

    if (variadic && t->kind != OC_TARGET_WIN64) {
        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_RAX), oc_mop_imm((int64_t)(xmm_idx < 8u ? xmm_idx : 8u)));
    }

    if (inst->op == OC_IR_CALL) {
        uint32_t callee_sym = oc_mach_intern_mangled_sym(cg->mach, inst->str_val);
        oc_mach_emit1(cg->mach, OC_M_CALL, oc_mop_sym(callee_sym));
    } else {
        oc_mach_emit1(cg->mach, OC_M_CALL, oc_mop_r64(OC_REG_R10));
    }

    if (inst->result != OC_VAL_INVALID) {
        OcValClass rvc = oc_type_val_class(inst->type);
        const OcValLoc *rloc = &cg->ra.val_locs[inst->result];
        if (rvc == OC_VCLASS_INT) {
            emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
        } else if (rvc == OC_VCLASS_FLOAT) {
            if (inst->type->kind == OC_TY_F32) {
                oc_mach_emit2(cg->mach, OC_M_MOVSS, rbp_mem(4u, rloc->stack_off), oc_mop_xmm(0u));
            } else {
                oc_mach_emit2(cg->mach, OC_M_MOVSD, rbp_mem(8u, rloc->stack_off), oc_mop_xmm(0u));
            }
        } else if (rvc == OC_VCLASS_PAIR) {
            oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, rloc->stack_off), oc_mop_r64(OC_REG_RAX));
            oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, rloc->stack_off - 8u), oc_mop_r64(OC_REG_RDX));
        } else if (rvc == OC_VCLASS_AGGREGATE) {
            if (rloc->size <= 8u) {
                oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, rloc->stack_off), oc_mop_r64(OC_REG_RAX));
            } else if (rloc->size <= 16u) {
                oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, rloc->stack_off), oc_mop_r64(OC_REG_RAX));
                oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, rloc->stack_off - 8u), oc_mop_r64(OC_REG_RDX));
            }
        }
    }
}

/* --- Instruction Emission --- */

static void emit_epilogue(OcX64Ctx *cg) {
    for (size_t k = 0; k < cg->ra.used_callee_count; k++) {
        uint32_t off = cg->ra.local_bytes + (uint32_t)((k + 1u) * 8u);
        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(cg->ra.used_callee_regs[k]), rbp_mem(8u, off));
    }
    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RSP), oc_mop_r64(OC_REG_RBP));
    oc_mach_emit1(cg->mach, OC_M_POP, oc_mop_r64(OC_REG_RBP));
    oc_mach_emit0(cg->mach, OC_M_RET);
}

static void emit_inst(OcX64Ctx *cg, OcBlockId bid, const OcIrInst *inst, OcBlockId next_emit_bb) {
    if (inst->is_dead) return;
    if (inst->result != OC_VAL_INVALID && cg->fused_cmp_val[inst->result]) {
        return;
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
            uint32_t flt_sym = oc_mach_intern_sym_fmt(cg->mach, ".Lflt_%" PRIu32, fid);
            const OcValLoc *loc = &cg->ra.val_locs[inst->result];
            if (is_f32) {
                oc_mach_emit2(cg->mach, OC_M_MOVSS, oc_mop_xmm(0u), oc_mop_mem_rip(4u, flt_sym, 0));
                oc_mach_emit2(cg->mach, OC_M_MOVSS, rbp_mem(4u, loc->stack_off), oc_mop_xmm(0u));
            } else {
                oc_mach_emit2(cg->mach, OC_M_MOVSD, oc_mop_xmm(0u), oc_mop_mem_rip(8u, flt_sym, 0));
                oc_mach_emit2(cg->mach, OC_M_MOVSD, rbp_mem(8u, loc->stack_off), oc_mop_xmm(0u));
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
                    oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, loc->stack_off - off), oc_mop_imm(0));
                }
            }
            break;
        }

        case OC_IR_CONST_STR: {
            size_t dlen = 0;
            uint32_t sid = intern_string_lit(cg, inst->str_val, &dlen);
            uint32_t str_sym = oc_mach_intern_sym_fmt(cg->mach, ".Lstr_%" PRIu32, sid);
            const OcValLoc *loc = &cg->ra.val_locs[inst->result];
            oc_mach_emit2(cg->mach, OC_M_LEA, oc_mop_r64(OC_REG_RAX), oc_mop_mem_rip(0u, str_sym, 0));
            oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, loc->stack_off), oc_mop_r64(OC_REG_RAX));
            emit_load_imm64(cg, OC_REG_R10, (uint64_t)dlen);
            oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, loc->stack_off - 8u), oc_mop_r64(OC_REG_R10));
            break;
        }

        case OC_IR_CONST_FN:
        case OC_IR_GLOBAL_ADDR: {
            OcValLoc loc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = loc.kind == OC_LOC_REG ? loc.reg : OC_REG_RAX;
            uint32_t fn_sym = oc_mach_intern_mangled_sym(cg->mach, inst->str_val);
            oc_mach_emit2(cg->mach, OC_M_LEA, oc_mop_r64(dst), oc_mop_mem_rip(0u, fn_sym, 0));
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
                uint8_t fw = f32 ? 4u : 8u;
                OcMachOpcode mov_op = f32 ? OC_M_MOVSS : OC_M_MOVSD;
                OcMachOpcode fop = (inst->op == OC_IR_ADD) ? (f32 ? OC_M_ADDSS : OC_M_ADDSD)
                                 : (inst->op == OC_IR_SUB) ? (f32 ? OC_M_SUBSS : OC_M_SUBSD)
                                                           : (f32 ? OC_M_MULSS : OC_M_MULSD);
                oc_mach_emit2(cg->mach, mov_op, oc_mop_xmm(0u), rbp_mem(fw, cg->ra.val_locs[inst->op0].stack_off));
                oc_mach_emit2(cg->mach, fop, oc_mop_xmm(0u), rbp_mem(fw, cg->ra.val_locs[inst->op1].stack_off));
                oc_mach_emit2(cg->mach, mov_op, rbp_mem(fw, cg->ra.val_locs[inst->result].stack_off), oc_mop_xmm(0u));
                break;
            }

            if (inst->op == OC_IR_ADD || inst->op == OC_IR_SUB || inst->op == OC_IR_MUL) {
                emit_checked_int_arith(cg, inst);
                break;
            }

            uint8_t w = (uint8_t)oc_type_scalar_bytes(inst->type);
            if (w < 4u) w = 4u;
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;

            if (inst->op == OC_IR_WRAP_ADD) {
                uint64_t imm = 0;
                if (get_const_int(cg->fn, inst->op1, &imm) &&
                    (int64_t)imm >= INT32_MIN && (int64_t)imm <= INT32_MAX) {
                    OcX64Reg ra = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
                    oc_mach_emit2(cg->mach, OC_M_LEA, oc_mop_gpr(dst, w), oc_mop_mem(0u, ra, (int32_t)imm));
                    if (cg->stats != NULL) cg->stats->lea_folded++;
                    if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
                    break;
                }
                OcX64Reg ra = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
                OcX64Reg rb = get_val_in_reg(cg, inst->op1, OC_REG_R10);
                if (dst != ra && dst != rb) {
                    oc_mach_emit2(cg->mach, OC_M_LEA, oc_mop_gpr(dst, w), oc_mop_mem_sib(0u, ra, rb, 1u, 0));
                    if (cg->stats != NULL) cg->stats->lea_folded++;
                    if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
                    break;
                }
            } else if (inst->op == OC_IR_WRAP_MUL) {
                uint64_t imm = 0;
                if (get_const_int(cg->fn, inst->op1, &imm) && (imm == 3u || imm == 5u || imm == 9u)) {
                    OcX64Reg ra = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
                    oc_mach_emit2(cg->mach, OC_M_LEA, oc_mop_gpr(dst, w),
                                  oc_mop_mem_sib(0u, ra, ra, (uint8_t)(imm - 1u), 0));
                    if (cg->stats != NULL) cg->stats->lea_folded++;
                    if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
                    break;
                }
            }

            OcX64Reg ra = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
            OcX64Reg rb = get_val_in_reg(cg, inst->op1, OC_REG_R10);
            OcX64Reg work = (dst == rb && dst != ra) ? OC_REG_RAX : dst;
            emit_mov_rr(cg, work, ra);
            OcMachOpcode op = (inst->op == OC_IR_WRAP_ADD) ? OC_M_ADD
                            : (inst->op == OC_IR_WRAP_SUB) ? OC_M_SUB : OC_M_IMUL;
            oc_mach_emit2(cg->mach, op, oc_mop_gpr(work, w), oc_mop_gpr(rb, w));
            if (work != dst) emit_mov_rr(cg, dst, work);
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_DIV:
        case OC_IR_MOD: {
            if (oc_type_is_float(inst->type)) {
                bool f32 = (inst->type->kind == OC_TY_F32);
                uint8_t fw = f32 ? 4u : 8u;
                OcMachOpcode mov_op = f32 ? OC_M_MOVSS : OC_M_MOVSD;
                OcMachOpcode div_op = f32 ? OC_M_DIVSS : OC_M_DIVSD;
                oc_mach_emit2(cg->mach, mov_op, oc_mop_xmm(0u), rbp_mem(fw, cg->ra.val_locs[inst->op0].stack_off));
                oc_mach_emit2(cg->mach, div_op, oc_mop_xmm(0u), rbp_mem(fw, cg->ra.val_locs[inst->op1].stack_off));
                oc_mach_emit2(cg->mach, mov_op, rbp_mem(fw, cg->ra.val_locs[inst->result].stack_off), oc_mop_xmm(0u));
                break;
            }
            uint8_t w = (uint8_t)oc_type_scalar_bytes(inst->type);
            if (w < 4u) w = 4u;
            bool is_signed = oc_type_is_signed_int(inst->type);
            uint64_t div_imm = 0;

            if (get_const_int(cg->fn, inst->op1, &div_imm)) {
                int64_t simm = (w == 4u) ? (int64_t)(int32_t)(div_imm & UINT64_C(0xFFFFFFFF))
                                         : (int64_t)div_imm;
                uint64_t uimm = (w == 4u) ? (div_imm & UINT64_C(0xFFFFFFFF)) : div_imm;

                /* 1. Unsigned power of two */
                if (!is_signed && uimm >= 2u && (uimm & (uimm - 1u)) == 0u) {
                    uint32_t sh = 0;
                    while ((uimm >> sh) > 1u) sh++;
                    emit_load_val_to_reg(cg, inst->op0, OC_REG_RAX);
                    if (inst->op == OC_IR_DIV) {
                        oc_mach_emit2(cg->mach, OC_M_SHR, oc_mop_gpr(OC_REG_RAX, w), oc_mop_imm((int64_t)sh));
                    } else if (uimm - 1u <= (uint64_t)INT32_MAX) {
                        oc_mach_emit2(cg->mach, OC_M_AND, oc_mop_gpr(OC_REG_RAX, w), oc_mop_imm((int64_t)(uimm - 1u)));
                    } else {
                        emit_load_imm64(cg, OC_REG_R10, uimm - 1u);
                        oc_mach_emit2(cg->mach, OC_M_AND, oc_mop_r64(OC_REG_RAX), oc_mop_r64(OC_REG_R10));
                    }
                    emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
                    if (cg->stats != NULL) cg->stats->div_strength_reduced++;
                    break;
                }

                /* 2. Signed positive power of two */
                if (is_signed && simm >= 2 && ((uint64_t)simm & ((uint64_t)simm - 1u)) == 0u) {
                    uint32_t sh = 0;
                    uint64_t d = (uint64_t)simm;
                    while ((d >> sh) > 1u) sh++;
                    uint32_t bits = (uint32_t)w * 8u;
                    emit_load_val_to_reg(cg, inst->op0, OC_REG_RAX);
                    if (inst->op == OC_IR_MOD) {
                        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_gpr(OC_REG_R11, w), oc_mop_gpr(OC_REG_RAX, w));
                    }
                    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_gpr(OC_REG_R10, w), oc_mop_gpr(OC_REG_RAX, w));
                    oc_mach_emit2(cg->mach, OC_M_SAR, oc_mop_gpr(OC_REG_R10, w), oc_mop_imm((int64_t)(bits - 1u)));
                    oc_mach_emit2(cg->mach, OC_M_SHR, oc_mop_gpr(OC_REG_R10, w), oc_mop_imm((int64_t)(bits - sh)));
                    oc_mach_emit2(cg->mach, OC_M_ADD, oc_mop_gpr(OC_REG_RAX, w), oc_mop_gpr(OC_REG_R10, w));
                    oc_mach_emit2(cg->mach, OC_M_SAR, oc_mop_gpr(OC_REG_RAX, w), oc_mop_imm((int64_t)sh));
                    if (inst->op == OC_IR_MOD) {
                        oc_mach_emit2(cg->mach, OC_M_SHL, oc_mop_gpr(OC_REG_RAX, w), oc_mop_imm((int64_t)sh));
                        oc_mach_emit2(cg->mach, OC_M_SUB, oc_mop_gpr(OC_REG_R11, w), oc_mop_gpr(OC_REG_RAX, w));
                        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_gpr(OC_REG_RAX, w), oc_mop_gpr(OC_REG_R11, w));
                    }
                    emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
                    if (cg->stats != NULL) cg->stats->div_strength_reduced++;
                    break;
                }

                /* 3. Unsigned 32-bit magic-multiply */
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
                        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_RAX), oc_mop_r32(OC_REG_RAX));
                        if (inst->op == OC_IR_MOD) {
                            oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_R11), oc_mop_r32(OC_REG_RAX));
                        }
                        emit_load_imm64(cg, OC_REG_R10, magic);
                        oc_mach_emit2(cg->mach, OC_M_IMUL, oc_mop_r64(OC_REG_RAX), oc_mop_r64(OC_REG_R10));
                        oc_mach_emit2(cg->mach, OC_M_SHR, oc_mop_r64(OC_REG_RAX), oc_mop_imm((int64_t)shift));
                        if (inst->op == OC_IR_MOD) {
                            oc_mach_emit3(cg->mach, OC_M_IMUL, oc_mop_r32(OC_REG_R10),
                                          oc_mop_r32(OC_REG_RAX), oc_mop_imm((int64_t)uimm));
                            oc_mach_emit2(cg->mach, OC_M_SUB, oc_mop_r32(OC_REG_R11), oc_mop_r32(OC_REG_R10));
                            oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_RAX), oc_mop_r32(OC_REG_R11));
                        }
                        emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
                        if (cg->stats != NULL) cg->stats->div_strength_reduced++;
                        break;
                    }
                }

                /* 4. Signed 32-bit magic-multiply */
                if (is_signed && w == 4u && simm >= 3 && simm <= INT32_MAX) {
                    uint64_t d = (uint64_t)simm;
                    uint64_t magic = 0;
                    uint32_t shift = 0;
                    bool found_magic = false;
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
                            oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_R11), oc_mop_r32(OC_REG_RAX));
                        }
                        oc_mach_emit2(cg->mach, OC_M_MOVSXD, oc_mop_r64(OC_REG_RAX), oc_mop_r32(OC_REG_RAX));
                        emit_load_imm64(cg, OC_REG_R10, magic);
                        oc_mach_emit2(cg->mach, OC_M_IMUL, oc_mop_r64(OC_REG_RAX), oc_mop_r64(OC_REG_R10));
                        oc_mach_emit2(cg->mach, OC_M_SAR, oc_mop_r64(OC_REG_RAX), oc_mop_imm((int64_t)shift));
                        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_R10), oc_mop_r32(OC_REG_RAX));
                        oc_mach_emit2(cg->mach, OC_M_SHR, oc_mop_r32(OC_REG_R10), oc_mop_imm(31));
                        oc_mach_emit2(cg->mach, OC_M_ADD, oc_mop_r32(OC_REG_RAX), oc_mop_r32(OC_REG_R10));
                        if (inst->op == OC_IR_MOD) {
                            oc_mach_emit3(cg->mach, OC_M_IMUL, oc_mop_r32(OC_REG_R10),
                                          oc_mop_r32(OC_REG_RAX), oc_mop_imm(simm));
                            oc_mach_emit2(cg->mach, OC_M_SUB, oc_mop_r32(OC_REG_R11), oc_mop_r32(OC_REG_R10));
                            oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_RAX), oc_mop_r32(OC_REG_R11));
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
                uint8_t bytes = (uint8_t)oc_type_scalar_bytes(inst->type);
                uint32_t lbl = cg->edge_label_counter++;
                uint32_t sym_dv = oc_mach_intern_sym_fmt(cg->mach, ".Lf%" PRIu32 "_dv%" PRIu32, cg->fn_idx, lbl);
                uint32_t sym_dd = oc_mach_intern_sym_fmt(cg->mach, ".Lf%" PRIu32 "_dd%" PRIu32, cg->fn_idx, lbl);

                oc_mach_emit2(cg->mach, OC_M_CMP, oc_mop_gpr(OC_REG_R10, w), oc_mop_imm(-1));
                oc_mach_emit_jcc(cg->mach, OC_CC_NE, sym_dv);
                if (inst->op == OC_IR_DIV) {
                    uint32_t trap = trap_site(cg, OC_TRAP_DIV_OVERFLOW, inst->debug_line);
                    if (bytes < 4u) {
                        oc_mach_emit1(cg->mach, OC_M_NEG, oc_mop_r32(OC_REG_RAX));
                        emit_narrow_range_check(cg, bytes, true, trap);
                    } else {
                        oc_mach_emit1(cg->mach, OC_M_NEG, oc_mop_gpr(OC_REG_RAX, w));
                        oc_mach_emit_jcc(cg->mach, OC_CC_O, trap_sym(cg, trap));
                    }
                } else {
                    oc_mach_emit2(cg->mach, OC_M_XOR, oc_mop_r32(OC_REG_RAX), oc_mop_r32(OC_REG_RAX));
                }
                emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
                oc_mach_emit1(cg->mach, OC_M_JMP, oc_mop_sym(sym_dd));
                oc_mach_emit_label(cg->mach, sym_dv);
                oc_mach_emit0(cg->mach, w == 4u ? OC_M_CDQ : OC_M_CQO);
                oc_mach_emit1(cg->mach, OC_M_IDIV, oc_mop_gpr(OC_REG_R10, w));
                emit_store_reg_to_val(cg, inst->op == OC_IR_DIV ? OC_REG_RAX : OC_REG_RDX, inst->result);
                oc_mach_emit_label(cg->mach, sym_dd);
                break;
            } else {
                oc_mach_emit2(cg->mach, OC_M_XOR, oc_mop_r32(OC_REG_RDX), oc_mop_r32(OC_REG_RDX));
                oc_mach_emit1(cg->mach, OC_M_DIV, oc_mop_gpr(OC_REG_R10, w));
            }
            emit_store_reg_to_val(cg, inst->op == OC_IR_DIV ? OC_REG_RAX : OC_REG_RDX, inst->result);
            break;
        }

        case OC_IR_NEG: {
            if (oc_type_is_float(inst->type)) {
                if (inst->type->kind == OC_TY_F32) {
                    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_RAX),
                                  rbp_mem(4u, cg->ra.val_locs[inst->op0].stack_off));
                    emit_load_imm64(cg, OC_REG_R10, UINT64_C(0x80000000));
                    oc_mach_emit2(cg->mach, OC_M_XOR, oc_mop_r32(OC_REG_RAX), oc_mop_r32(OC_REG_R10));
                    oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(4u, cg->ra.val_locs[inst->result].stack_off),
                                  oc_mop_r32(OC_REG_RAX));
                } else {
                    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RAX),
                                  rbp_mem(8u, cg->ra.val_locs[inst->op0].stack_off));
                    emit_load_imm64(cg, OC_REG_R10, UINT64_C(0x8000000000000000));
                    oc_mach_emit2(cg->mach, OC_M_XOR, oc_mop_r64(OC_REG_RAX), oc_mop_r64(OC_REG_R10));
                    oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, cg->ra.val_locs[inst->result].stack_off),
                                  oc_mop_r64(OC_REG_RAX));
                }
                break;
            }
            uint8_t bytes = (uint8_t)oc_type_scalar_bytes(inst->type);
            bool sgn = oc_type_is_signed_int(inst->type);
            uint32_t trap = trap_site(cg, OC_TRAP_OVERFLOW, inst->debug_line);
            emit_load_val_to_reg(cg, inst->op0, OC_REG_RAX);
            if (!sgn) {
                uint8_t tw = bytes < 4u ? 4u : bytes;
                oc_mach_emit2(cg->mach, OC_M_TEST, oc_mop_gpr(OC_REG_RAX, tw), oc_mop_gpr(OC_REG_RAX, tw));
                oc_mach_emit_jcc(cg->mach, OC_CC_NE, trap_sym(cg, trap));
            } else if (bytes < 4u) {
                oc_mach_emit2(cg->mach, OC_M_MOVSX, oc_mop_r32(OC_REG_RAX), oc_mop_gpr(OC_REG_RAX, bytes));
                oc_mach_emit1(cg->mach, OC_M_NEG, oc_mop_r32(OC_REG_RAX));
                emit_narrow_range_check(cg, bytes, true, trap);
            } else {
                oc_mach_emit1(cg->mach, OC_M_NEG, oc_mop_gpr(OC_REG_RAX, bytes));
                oc_mach_emit_jcc(cg->mach, OC_CC_O, trap_sym(cg, trap));
            }
            emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
            break;
        }

        case OC_IR_BIT_NOT: {
            uint8_t w = (uint8_t)oc_type_scalar_bytes(inst->type);
            if (w < 4u) w = 4u;
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            emit_load_val_to_reg(cg, inst->op0, dst);
            oc_mach_emit1(cg->mach, OC_M_NOT, oc_mop_gpr(dst, w));
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_LOG_NOT: {
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            emit_load_val_to_reg(cg, inst->op0, dst);
            oc_mach_emit2(cg->mach, OC_M_XOR, oc_mop_r32(dst), oc_mop_imm(1));
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_BIT_AND:
        case OC_IR_BIT_OR:
        case OC_IR_BIT_XOR: {
            uint8_t w = (uint8_t)oc_type_scalar_bytes(inst->type);
            if (w < 4u) w = 4u;
            OcMachOpcode op = (inst->op == OC_IR_BIT_AND) ? OC_M_AND
                            : (inst->op == OC_IR_BIT_OR)  ? OC_M_OR : OC_M_XOR;
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            OcX64Reg ra = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
            uint64_t imm = 0;
            if (get_const_int(cg->fn, inst->op1, &imm) && imm <= (uint64_t)INT32_MAX) {
                emit_mov_rr(cg, dst, ra);
                oc_mach_emit2(cg->mach, op, oc_mop_gpr(dst, w), oc_mop_imm((int64_t)imm));
                if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
                break;
            }
            OcX64Reg rb = get_val_in_reg(cg, inst->op1, OC_REG_R10);
            OcX64Reg work = (dst == rb && dst != ra) ? OC_REG_RAX : dst;
            emit_mov_rr(cg, work, ra);
            oc_mach_emit2(cg->mach, op, oc_mop_gpr(work, w), oc_mop_gpr(rb, w));
            if (work != dst) emit_mov_rr(cg, dst, work);
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_SHL:
        case OC_IR_SHR: {
            uint8_t w = (uint8_t)oc_type_scalar_bytes(inst->type);
            if (w < 4u) w = 4u;
            OcMachOpcode op = (inst->op == OC_IR_SHL) ? OC_M_SHL
                            : (oc_type_is_signed_int(inst->type) ? OC_M_SAR : OC_M_SHR);
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            uint32_t bits = oc_type_scalar_bytes(inst->type) * 8u;
            uint64_t imm = 0;
            bool const_amount = get_const_int(cg->fn, inst->op1, &imm);
            if (const_amount && imm < bits) {
                emit_load_val_to_reg(cg, inst->op0, dst);
                oc_mach_emit2(cg->mach, op, oc_mop_gpr(dst, w), oc_mop_imm((int64_t)imm));
            } else if (const_amount) {
                uint32_t trap = trap_site(cg, OC_TRAP_SHIFT, inst->debug_line);
                oc_mach_emit1(cg->mach, OC_M_JMP, oc_mop_sym(trap_sym(cg, trap)));
                break;
            } else {
                uint32_t trap = trap_site(cg, OC_TRAP_SHIFT, inst->debug_line);
                emit_load_val_to_reg(cg, inst->op0, OC_REG_RAX);
                emit_load_val_to_reg(cg, inst->op1, OC_REG_RCX);
                oc_mach_emit2(cg->mach, OC_M_CMP, oc_mop_r64(OC_REG_RCX), oc_mop_imm((int64_t)bits));
                oc_mach_emit_jcc(cg->mach, OC_CC_AE, trap_sym(cg, trap));
                oc_mach_emit2(cg->mach, op, oc_mop_gpr(OC_REG_RAX, w), oc_mop_r8(OC_REG_RCX));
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
                if (inst->op == OC_IR_CMP_EQ) {
                    emit_float_cmp_flags(cg, inst->op0, inst->op1, op_ty);
                    oc_mach_emit_setcc(cg->mach, OC_CC_E, oc_mop_r8(OC_REG_RAX));
                    oc_mach_emit2(cg->mach, OC_M_MOVZX, oc_mop_r32(OC_REG_RAX), oc_mop_r8(OC_REG_RAX));
                    oc_mach_emit_setcc(cg->mach, OC_CC_NP, oc_mop_r8(OC_REG_R10));
                    oc_mach_emit2(cg->mach, OC_M_MOVZX, oc_mop_r32(OC_REG_R10), oc_mop_r8(OC_REG_R10));
                    oc_mach_emit2(cg->mach, OC_M_AND, oc_mop_r32(OC_REG_RAX), oc_mop_r32(OC_REG_R10));
                } else if (inst->op == OC_IR_CMP_NE) {
                    emit_float_cmp_flags(cg, inst->op0, inst->op1, op_ty);
                    oc_mach_emit_setcc(cg->mach, OC_CC_NE, oc_mop_r8(OC_REG_RAX));
                    oc_mach_emit2(cg->mach, OC_M_MOVZX, oc_mop_r32(OC_REG_RAX), oc_mop_r8(OC_REG_RAX));
                    oc_mach_emit_setcc(cg->mach, OC_CC_P, oc_mop_r8(OC_REG_R10));
                    oc_mach_emit2(cg->mach, OC_M_MOVZX, oc_mop_r32(OC_REG_R10), oc_mop_r8(OC_REG_R10));
                    oc_mach_emit2(cg->mach, OC_M_OR, oc_mop_r32(OC_REG_RAX), oc_mop_r32(OC_REG_R10));
                } else if (inst->op == OC_IR_CMP_LT || inst->op == OC_IR_CMP_LE) {
                    emit_float_cmp_flags(cg, inst->op1, inst->op0, op_ty);
                    oc_mach_emit_setcc(cg->mach, inst->op == OC_IR_CMP_LT ? OC_CC_A : OC_CC_AE, oc_mop_r8(OC_REG_RAX));
                    oc_mach_emit2(cg->mach, OC_M_MOVZX, oc_mop_r32(OC_REG_RAX), oc_mop_r8(OC_REG_RAX));
                } else {
                    emit_float_cmp_flags(cg, inst->op0, inst->op1, op_ty);
                    oc_mach_emit_setcc(cg->mach, inst->op == OC_IR_CMP_GT ? OC_CC_A : OC_CC_AE, oc_mop_r8(OC_REG_RAX));
                    oc_mach_emit2(cg->mach, OC_M_MOVZX, oc_mop_r32(OC_REG_RAX), oc_mop_r8(OC_REG_RAX));
                }
            } else {
                emit_int_cmp_flags(cg, inst->op0, inst->op1, op_ty);
                oc_mach_emit_setcc(cg->mach, cmp_cc(inst->op, op_ty, false), oc_mop_r8(OC_REG_RAX));
                oc_mach_emit2(cg->mach, OC_M_MOVZX, oc_mop_r32(OC_REG_RAX), oc_mop_r8(OC_REG_RAX));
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
                uint8_t sw = (uint8_t)oc_type_scalar_bytes(src_ty);
                uint8_t dw = (uint8_t)oc_type_scalar_bytes(dst_ty);
                emit_load_val_to_reg(cg, inst->op0, dst);
                if (dw > sw) {
                    if (oc_type_is_signed_int(src_ty)) {
                        if (sw == 1u || sw == 2u) {
                            oc_mach_emit2(cg->mach, OC_M_MOVSX, oc_mop_r64(dst), oc_mop_gpr(dst, sw));
                        } else if (sw == 4u) {
                            oc_mach_emit2(cg->mach, OC_M_MOVSXD, oc_mop_r64(dst), oc_mop_r32(dst));
                        }
                    } else {
                        if (sw == 1u || sw == 2u) {
                            oc_mach_emit2(cg->mach, OC_M_MOVZX, oc_mop_r32(dst), oc_mop_gpr(dst, sw));
                        } else if (sw == 4u) {
                            oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(dst), oc_mop_r32(dst));
                        }
                    }
                } else if (dw < sw) {
                    if (dw == 1u || dw == 2u) {
                        oc_mach_emit2(cg->mach,
                                      oc_type_is_signed_int(dst_ty) ? OC_M_MOVSX : OC_M_MOVZX,
                                      oc_mop_r32(dst), oc_mop_gpr(dst, dw));
                    }
                }
                if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            } else if (svc == OC_VCLASS_INT && dvc == OC_VCLASS_FLOAT) {
                uint8_t sw = (uint8_t)oc_type_scalar_bytes(src_ty);
                bool is_signed = oc_type_is_signed_int(src_ty);
                bool to_f32 = (dst_ty->kind == OC_TY_F32);
                OcMachOpcode cvt_op = to_f32 ? OC_M_CVTSI2SS : OC_M_CVTSI2SD;
                OcMachOpcode add_op = to_f32 ? OC_M_ADDSS : OC_M_ADDSD;
                OcMachOpcode mov_op = to_f32 ? OC_M_MOVSS : OC_M_MOVSD;
                uint8_t fw = to_f32 ? 4u : 8u;

                emit_load_val_to_reg(cg, inst->op0, OC_REG_RAX);
                if (is_signed) {
                    if (sw == 1u || sw == 2u) {
                        oc_mach_emit2(cg->mach, OC_M_MOVSX, oc_mop_r64(OC_REG_RAX), oc_mop_gpr(OC_REG_RAX, sw));
                    } else if (sw == 4u) {
                        oc_mach_emit2(cg->mach, OC_M_MOVSXD, oc_mop_r64(OC_REG_RAX), oc_mop_r32(OC_REG_RAX));
                    }
                    oc_mach_emit2(cg->mach, cvt_op, oc_mop_xmm(0u), oc_mop_r64(OC_REG_RAX));
                } else if (sw < 8u) {
                    if (sw == 1u || sw == 2u) {
                        oc_mach_emit2(cg->mach, OC_M_MOVZX, oc_mop_r32(OC_REG_RAX), oc_mop_gpr(OC_REG_RAX, sw));
                    } else {
                        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_RAX), oc_mop_r32(OC_REG_RAX));
                    }
                    oc_mach_emit2(cg->mach, cvt_op, oc_mop_xmm(0u), oc_mop_r64(OC_REG_RAX));
                } else {
                    uint32_t lid = cg->edge_label_counter++;
                    uint32_t sym_hi = oc_mach_intern_sym_fmt(cg->mach, ".Lf%" PRIu32 "_u2f_hi_%" PRIu32, cg->fn_idx, lid);
                    uint32_t sym_dn = oc_mach_intern_sym_fmt(cg->mach, ".Lf%" PRIu32 "_u2f_dn_%" PRIu32, cg->fn_idx, lid);
                    oc_mach_emit2(cg->mach, OC_M_TEST, oc_mop_r64(OC_REG_RAX), oc_mop_r64(OC_REG_RAX));
                    oc_mach_emit_jcc(cg->mach, OC_CC_S, sym_hi);
                    oc_mach_emit2(cg->mach, cvt_op, oc_mop_xmm(0u), oc_mop_r64(OC_REG_RAX));
                    oc_mach_emit1(cg->mach, OC_M_JMP, oc_mop_sym(sym_dn));
                    oc_mach_emit_label(cg->mach, sym_hi);
                    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_R10), oc_mop_r64(OC_REG_RAX));
                    oc_mach_emit2(cg->mach, OC_M_AND, oc_mop_r32(OC_REG_RAX), oc_mop_imm(1));
                    oc_mach_emit2(cg->mach, OC_M_SHR, oc_mop_r64(OC_REG_R10), oc_mop_imm(1));
                    oc_mach_emit2(cg->mach, OC_M_OR, oc_mop_r64(OC_REG_R10), oc_mop_r64(OC_REG_RAX));
                    oc_mach_emit2(cg->mach, cvt_op, oc_mop_xmm(0u), oc_mop_r64(OC_REG_R10));
                    oc_mach_emit2(cg->mach, add_op, oc_mop_xmm(0u), oc_mop_xmm(0u));
                    oc_mach_emit_label(cg->mach, sym_dn);
                }
                oc_mach_emit2(cg->mach, mov_op, rbp_mem(fw, cg->ra.val_locs[inst->result].stack_off), oc_mop_xmm(0u));
            } else if (svc == OC_VCLASS_FLOAT && dvc == OC_VCLASS_INT) {
                if (src_ty->kind == OC_TY_F32) {
                    oc_mach_emit2(cg->mach, OC_M_CVTTSS2SI, oc_mop_r64(OC_REG_RAX),
                                  rbp_mem(4u, cg->ra.val_locs[inst->op0].stack_off));
                } else {
                    oc_mach_emit2(cg->mach, OC_M_CVTTSD2SI, oc_mop_r64(OC_REG_RAX),
                                  rbp_mem(8u, cg->ra.val_locs[inst->op0].stack_off));
                }
                emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
            } else if (svc == OC_VCLASS_FLOAT && dvc == OC_VCLASS_FLOAT) {
                if (src_ty->kind == OC_TY_F32 && dst_ty->kind == OC_TY_F64) {
                    oc_mach_emit2(cg->mach, OC_M_CVTSS2SD, oc_mop_xmm(0u),
                                  rbp_mem(4u, cg->ra.val_locs[inst->op0].stack_off));
                    oc_mach_emit2(cg->mach, OC_M_MOVSD, rbp_mem(8u, cg->ra.val_locs[inst->result].stack_off),
                                  oc_mop_xmm(0u));
                } else if (src_ty->kind == OC_TY_F64 && dst_ty->kind == OC_TY_F32) {
                    oc_mach_emit2(cg->mach, OC_M_CVTSD2SS, oc_mop_xmm(0u),
                                  rbp_mem(8u, cg->ra.val_locs[inst->op0].stack_off));
                    oc_mach_emit2(cg->mach, OC_M_MOVSS, rbp_mem(4u, cg->ra.val_locs[inst->result].stack_off),
                                  oc_mop_xmm(0u));
                } else {
                    emit_single_loc_copy(cg, cg->ra.val_locs[inst->result], cg->ra.val_locs[inst->op0]);
                }
            } else if (svc == OC_VCLASS_INT &&
                       (dvc == OC_VCLASS_PAIR || dvc == OC_VCLASS_AGGREGATE) &&
                       dst_ty->kind == OC_TY_ERROR_UNION) {
                const OcValLoc *dloc = &cg->ra.val_locs[inst->result];
                uint32_t payload_sz = dloc->size >= 16u ? (dloc->size - 8u) : 8u;
                emit_load_val_to_reg(cg, inst->op0, OC_REG_RAX);
                oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, dloc->stack_off), oc_mop_r64(OC_REG_RAX));
                oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, dloc->stack_off - payload_sz), oc_mop_imm(1));
            } else {
                emit_single_loc_copy(cg, cg->ra.val_locs[inst->result], cg->ra.val_locs[inst->op0]);
            }
            break;
        }

        case OC_IR_SLOT_ADDR: {
            uint32_t soff = cg->ra.slot_offs[inst->slot];
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            oc_mach_emit2(cg->mach, OC_M_LEA, oc_mop_r64(dst), rbp_mem(0u, soff));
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
                oc_mach_emit2(cg->mach, OC_M_LEA, oc_mop_r64(dst), oc_mop_mem(0u, base, (int32_t)inst->imm_u64));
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

            const OcType *idx_ty = cg->fn->values[inst->op1].type;
            if (oc_type_scalar_bytes(idx_ty) == 4u) {
                if (oc_type_is_signed_int(idx_ty)) {
                    oc_mach_emit2(cg->mach, OC_M_MOVSXD, oc_mop_r64(OC_REG_R10), oc_mop_r32(idx));
                } else {
                    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_R10), oc_mop_r32(idx));
                }
                idx = OC_REG_R10;
            }

            if (es == 1u || es == 2u || es == 4u || es == 8u) {
                oc_mach_emit2(cg->mach, OC_M_LEA, oc_mop_r64(dst),
                              oc_mop_mem_sib(0u, base, idx, (uint8_t)es, 0));
                if (cg->stats != NULL) cg->stats->lea_folded++;
            } else {
                oc_mach_emit3(cg->mach, OC_M_IMUL, oc_mop_r64(OC_REG_R10),
                              oc_mop_r64(idx), oc_mop_imm((int64_t)es));
                oc_mach_emit2(cg->mach, OC_M_LEA, oc_mop_r64(dst),
                              oc_mop_mem_sib(0u, base, OC_REG_R10, 1u, 0));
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
                uint8_t w = (uint8_t)oc_type_scalar_bytes(inst->type);
                bool is_s = oc_type_is_signed_int(inst->type);
                if (w == 1u || w == 2u) {
                    oc_mach_emit2(cg->mach, is_s ? OC_M_MOVSX : OC_M_MOVZX,
                                  oc_mop_r32(dst), oc_mop_mem(w, ptr, 0));
                } else if (w == 4u) {
                    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(dst), oc_mop_mem(4u, ptr, 0));
                } else {
                    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(dst), oc_mop_mem(8u, ptr, 0));
                }
                if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            } else if (vc == OC_VCLASS_FLOAT) {
                if (inst->type->kind == OC_TY_F32) {
                    oc_mach_emit2(cg->mach, OC_M_MOVSS, oc_mop_xmm(0u), oc_mop_mem(4u, ptr, 0));
                    oc_mach_emit2(cg->mach, OC_M_MOVSS, rbp_mem(4u, dloc.stack_off), oc_mop_xmm(0u));
                } else {
                    oc_mach_emit2(cg->mach, OC_M_MOVSD, oc_mop_xmm(0u), oc_mop_mem(8u, ptr, 0));
                    oc_mach_emit2(cg->mach, OC_M_MOVSD, rbp_mem(8u, dloc.stack_off), oc_mop_xmm(0u));
                }
            } else {
                emit_mem_copy_exact(cg, OC_REG_RBP, dloc.stack_off, ptr, 0u,
                                    mem_image_bytes(inst->type, dloc.size), true, false);
            }
            break;
        }

        case OC_IR_STORE: {
            OcX64Reg ptr = get_val_in_reg(cg, inst->op0, OC_REG_R10);
            const OcType *vt = cg->fn->values[inst->op1].type;
            OcValClass vc = oc_type_val_class(vt);

            if (vc == OC_VCLASS_INT) {
                OcX64Reg val = get_val_in_reg(cg, inst->op1, OC_REG_RAX);
                uint8_t w = (uint8_t)oc_type_scalar_bytes(vt);
                oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_mem(w, ptr, 0), oc_mop_gpr(val, w));
            } else if (vc == OC_VCLASS_FLOAT) {
                const OcValLoc *vloc = &cg->ra.val_locs[inst->op1];
                if (vt->kind == OC_TY_F32) {
                    oc_mach_emit2(cg->mach, OC_M_MOVSS, oc_mop_xmm(0u), rbp_mem(4u, vloc->stack_off));
                    oc_mach_emit2(cg->mach, OC_M_MOVSS, oc_mop_mem(4u, ptr, 0), oc_mop_xmm(0u));
                } else {
                    oc_mach_emit2(cg->mach, OC_M_MOVSD, oc_mop_xmm(0u), rbp_mem(8u, vloc->stack_off));
                    oc_mach_emit2(cg->mach, OC_M_MOVSD, oc_mop_mem(8u, ptr, 0), oc_mop_xmm(0u));
                }
            } else {
                const OcValLoc *vloc = &cg->ra.val_locs[inst->op1];
                emit_mem_copy_exact(cg, ptr, 0u, OC_REG_RBP, vloc->stack_off,
                                    mem_image_bytes(vt, vloc->size), false, true);
            }
            break;
        }

        case OC_IR_SLICE_PTR: {
            const OcValLoc *sloc = &cg->ra.val_locs[inst->op0];
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(dst), rbp_mem(8u, sloc->stack_off));
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_SLICE_LEN: {
            const OcValLoc *sloc = &cg->ra.val_locs[inst->op0];
            OcValLoc dloc = cg->ra.val_locs[inst->result];
            OcX64Reg dst = dloc.kind == OC_LOC_REG ? dloc.reg : OC_REG_RAX;
            oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(dst), rbp_mem(8u, sloc->stack_off - 8u));
            if (dloc.kind == OC_LOC_STACK) emit_store_reg_to_val(cg, dst, inst->result);
            break;
        }

        case OC_IR_SLICE_MAKE: {
            const OcValLoc *dloc = &cg->ra.val_locs[inst->result];
            OcX64Reg rptr = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
            OcX64Reg rlen = get_val_in_reg(cg, inst->op1, OC_REG_R10);
            oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, dloc->stack_off), oc_mop_r64(rptr));
            oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, dloc->stack_off - 8u), oc_mop_r64(rlen));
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
                oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, dloc->stack_off - payload_sz), oc_mop_imm(1));
            }
            break;
        }

        case OC_IR_OPT_IS_SOME: {
            const OcType *ot = cg->fn->values[inst->op0].type;
            if (oc_type_val_class(ot) == OC_VCLASS_INT) {
                OcX64Reg r = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
                oc_mach_emit2(cg->mach, OC_M_TEST, oc_mop_r64(r), oc_mop_r64(r));
            } else {
                const OcValLoc *oloc = &cg->ra.val_locs[inst->op0];
                uint32_t payload_sz = oloc->size >= 16u ? (oloc->size - 8u) : 8u;
                oc_mach_emit2(cg->mach, OC_M_CMP, rbp_mem(8u, oloc->stack_off - payload_sz), oc_mop_imm(0));
            }
            oc_mach_emit_setcc(cg->mach, OC_CC_NE, oc_mop_r8(OC_REG_RAX));
            oc_mach_emit2(cg->mach, OC_M_MOVZX, oc_mop_r32(OC_REG_RAX), oc_mop_r8(OC_REG_RAX));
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
            oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, dloc->stack_off - payload_sz), oc_mop_imm(0));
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
                oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, dloc->stack_off), oc_mop_imm((int64_t)inst->field_idx));
                oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, dloc->stack_off - payload_sz), oc_mop_imm(1));
            }
            break;
        }

        case OC_IR_ERR_IS_ERR: {
            const OcValLoc *eloc = &cg->ra.val_locs[inst->op0];
            uint32_t payload_sz = eloc->size >= 16u ? (eloc->size - 8u) : 8u;
            oc_mach_emit2(cg->mach, OC_M_CMP, rbp_mem(8u, eloc->stack_off - payload_sz), oc_mop_imm(0));
            oc_mach_emit_setcc(cg->mach, OC_CC_NE, oc_mop_r8(OC_REG_RAX));
            oc_mach_emit2(cg->mach, OC_M_MOVZX, oc_mop_r32(OC_REG_RAX), oc_mop_r8(OC_REG_RAX));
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
                oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(4u, dloc->stack_off), oc_mop_imm((int64_t)inst->field_idx));
                uint32_t byte_off = 8u;
                for (size_t a = 0; a < inst->arg_count; a++) {
                    const OcType *at = cg->fn->values[inst->args[a]].type;
                    uint64_t asz64 = oc_type_storage_size(at);
                    uint32_t asz = (uint32_t)(asz64 < 8u ? 8u : asz64);
                    OcValLoc dst = { .kind = OC_LOC_STACK, .stack_off = dloc->stack_off - byte_off, .size = asz };
                    emit_single_loc_copy(cg, dst, cg->ra.val_locs[inst->args[a]]);
                    byte_off += asz;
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
                oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_RAX), rbp_mem(4u, eloc->stack_off));
                emit_store_reg_to_val(cg, OC_REG_RAX, inst->result);
            }
            break;
        }

        case OC_IR_ENUM_PAYLOAD: {
            const OcValLoc *eloc = &cg->ra.val_locs[inst->op0];
            const OcType *et = cg->fn->values[inst->op0].type;
            uint32_t byte_off = 8u;
            if (et != NULL && et->kind == OC_TY_ENUM &&
                inst->imm_u64 < et->as.enum_info->variant_count) {
                const OcEnumVariantInfo *vi = &et->as.enum_info->variants[inst->imm_u64];
                for (uint32_t k = 0; k < inst->field_idx && k < vi->payload_count; k++) {
                    uint64_t ps = oc_type_storage_size(vi->payload_types[k]);
                    byte_off += (uint32_t)(ps < 8u ? 8u : ps);
                }
            } else {
                byte_off = (inst->field_idx + 1u) * 8u;
            }
            uint64_t rsz64 = oc_type_storage_size(inst->type);
            uint32_t rsz = (uint32_t)(rsz64 < 8u ? 8u : rsz64);
            OcValLoc src = { .kind = OC_LOC_STACK, .stack_off = eloc->stack_off - byte_off, .size = rsz };
            emit_single_loc_copy(cg, cg->ra.val_locs[inst->result], src);
            break;
        }

        case OC_IR_BOUNDS_CHECK: {
            uint32_t trap = trap_site(cg, OC_TRAP_BOUNDS, inst->debug_line);
            OcX64Reg ridx = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
            OcX64Reg rlen = get_val_in_reg(cg, inst->op1, OC_REG_R10);
            const OcType *it = cg->fn->values[inst->op0].type;
            if (oc_type_scalar_bytes(it) == 4u) {
                if (oc_type_is_signed_int(it)) {
                    oc_mach_emit2(cg->mach, OC_M_MOVSXD, oc_mop_r64(OC_REG_RAX), oc_mop_r32(ridx));
                } else {
                    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_RAX), oc_mop_r32(ridx));
                }
                ridx = OC_REG_RAX;
            }
            oc_mach_emit2(cg->mach, OC_M_CMP, oc_mop_r64(ridx), oc_mop_r64(rlen));
            oc_mach_emit_jcc(cg->mach, OC_CC_AE, trap_sym(cg, trap));
            break;
        }

        case OC_IR_NULL_CHECK: {
            uint32_t trap = trap_site(cg, OC_TRAP_NULL, inst->debug_line);
            const OcType *ot = cg->fn->values[inst->op0].type;
            if (oc_type_val_class(ot) == OC_VCLASS_INT) {
                OcX64Reg r = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
                oc_mach_emit2(cg->mach, OC_M_TEST, oc_mop_r64(r), oc_mop_r64(r));
            } else {
                const OcValLoc *oloc = &cg->ra.val_locs[inst->op0];
                uint32_t payload_sz = oloc->size >= 16u ? (oloc->size - 8u) : 8u;
                oc_mach_emit2(cg->mach, OC_M_CMP, rbp_mem(8u, oloc->stack_off - payload_sz), oc_mop_imm(0));
            }
            oc_mach_emit_jcc(cg->mach, OC_CC_E, trap_sym(cg, trap));
            break;
        }

        case OC_IR_DIV_ZERO_CHECK: {
            uint32_t trap = trap_site(cg, OC_TRAP_DIV_ZERO, inst->debug_line);
            uint8_t w = (uint8_t)oc_type_scalar_bytes(cg->fn->values[inst->op0].type);
            if (w < 4u) w = 4u;
            OcX64Reg r = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
            oc_mach_emit2(cg->mach, OC_M_TEST, oc_mop_gpr(r, w), oc_mop_gpr(r, w));
            oc_mach_emit_jcc(cg->mach, OC_CC_E, trap_sym(cg, trap));
            break;
        }

        case OC_IR_CALL:
        case OC_IR_CALL_INDIRECT:
            emit_call(cg, inst);
            break;

        case OC_IR_BR: {
            emit_edge_copies(cg, &inst->br_true);
            if (inst->br_true.target != next_emit_bb) {
                oc_mach_emit1(cg->mach, OC_M_JMP, oc_mop_sym(block_sym(cg, inst->br_true.target)));
            }
            break;
        }

        case OC_IR_BR_COND: {
            bool has_t_copies = (inst->br_true.arg_count > 0);
            bool has_f_copies = (inst->br_false.arg_count > 0);

            OcMachCC cc_true = OC_CC_NE;
            OcMachCC cc_false = OC_CC_E;
            const OcIrInst *cdef = find_local_def(cg->fn, bid, inst->op0);
            if (cdef != NULL && cg->fused_cmp_val[inst->op0]) {
                if (cdef->op >= OC_IR_CMP_EQ && cdef->op <= OC_IR_CMP_GE) {
                    const OcType *op_ty = cg->fn->values[cdef->op0].type;
                    if (oc_type_is_float(op_ty)) {
                        if (cdef->op == OC_IR_CMP_LT || cdef->op == OC_IR_CMP_LE) {
                            emit_float_cmp_flags(cg, cdef->op1, cdef->op0, op_ty);
                        } else {
                            emit_float_cmp_flags(cg, cdef->op0, cdef->op1, op_ty);
                        }
                        if (cdef->op == OC_IR_CMP_LT || cdef->op == OC_IR_CMP_GT) {
                            cc_true = OC_CC_A;
                            cc_false = OC_CC_BE;
                        } else {
                            cc_true = OC_CC_AE;
                            cc_false = OC_CC_B;
                        }
                    } else {
                        emit_int_cmp_flags(cg, cdef->op0, cdef->op1, op_ty);
                        cc_true = cmp_cc(cdef->op, op_ty, false);
                        cc_false = cmp_cc(cdef->op, op_ty, true);
                    }
                } else if (cdef->op == OC_IR_OPT_IS_SOME) {
                    const OcType *ot = cg->fn->values[cdef->op0].type;
                    if (oc_type_val_class(ot) == OC_VCLASS_INT) {
                        OcX64Reg r = get_val_in_reg(cg, cdef->op0, OC_REG_RAX);
                        oc_mach_emit2(cg->mach, OC_M_TEST, oc_mop_r64(r), oc_mop_r64(r));
                    } else {
                        const OcValLoc *oloc = &cg->ra.val_locs[cdef->op0];
                        uint32_t payload_sz = oloc->size >= 16u ? (oloc->size - 8u) : 8u;
                        oc_mach_emit2(cg->mach, OC_M_CMP, rbp_mem(8u, oloc->stack_off - payload_sz), oc_mop_imm(0));
                    }
                    cc_true = OC_CC_NE;
                    cc_false = OC_CC_E;
                }
                if (cg->stats != NULL) cg->stats->cmp_branch_fused++;
            } else {
                OcX64Reg rc = get_val_in_reg(cg, inst->op0, OC_REG_RAX);
                oc_mach_emit2(cg->mach, OC_M_TEST, oc_mop_r32(rc), oc_mop_r32(rc));
            }

            if (!has_t_copies && !has_f_copies) {
                if (inst->br_true.target == next_emit_bb) {
                    oc_mach_emit_jcc(cg->mach, cc_false, block_sym(cg, inst->br_false.target));
                } else {
                    oc_mach_emit_jcc(cg->mach, cc_true, block_sym(cg, inst->br_true.target));
                    if (inst->br_false.target != next_emit_bb) {
                        oc_mach_emit1(cg->mach, OC_M_JMP, oc_mop_sym(block_sym(cg, inst->br_false.target)));
                    }
                }
            } else {
                uint32_t eid = cg->edge_label_counter++;
                uint32_t ef_sym = oc_mach_intern_sym_fmt(cg->mach, ".Lf%" PRIu32 "_e%" PRIu32 "_f", cg->fn_idx, eid);
                oc_mach_emit_jcc(cg->mach, cc_false, ef_sym);
                emit_edge_copies(cg, &inst->br_true);
                oc_mach_emit1(cg->mach, OC_M_JMP, oc_mop_sym(block_sym(cg, inst->br_true.target)));
                oc_mach_emit_label(cg->mach, ef_sym);
                emit_edge_copies(cg, &inst->br_false);
                if (inst->br_false.target != next_emit_bb) {
                    oc_mach_emit1(cg->mach, OC_M_JMP, oc_mop_sym(block_sym(cg, inst->br_false.target)));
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
                        oc_mach_emit2(cg->mach, OC_M_MOVSS, oc_mop_xmm(0u), rbp_mem(4u, loc->stack_off));
                    } else {
                        oc_mach_emit2(cg->mach, OC_M_MOVSD, oc_mop_xmm(0u), rbp_mem(8u, loc->stack_off));
                    }
                } else if (vc == OC_VCLASS_PAIR) {
                    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RAX), rbp_mem(8u, loc->stack_off));
                    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RDX), rbp_mem(8u, loc->stack_off - 8u));
                } else if (vc == OC_VCLASS_AGGREGATE) {
                    if (loc->size <= 8u) {
                        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RAX), rbp_mem(8u, loc->stack_off));
                    } else if (loc->size <= 16u) {
                        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RAX), rbp_mem(8u, loc->stack_off));
                        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RDX), rbp_mem(8u, loc->stack_off - 8u));
                    } else if (cg->ra.sret_save_off > 0u) {
                        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_R10), rbp_mem(8u, cg->ra.sret_save_off));
                        emit_mem_copy_words(cg, OC_REG_R10, 0u, OC_REG_RBP, loc->stack_off,
                                            loc->size, false, true);
                        oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RAX), oc_mop_r64(OC_REG_R10));
                    }
                }
            }
            emit_epilogue(cg);
            break;
        }

        case OC_IR_UNREACHABLE: {
            if (inst->op0 != OC_VAL_INVALID) {
                emit_runtime_panic(cg, inst);
                break;
            }
            uint32_t trap = trap_site_msg(cg, OC_TRAP_UNREACHABLE, inst->debug_line, inst->str_val);
            oc_mach_emit1(cg->mach, OC_M_JMP, oc_mop_sym(trap_sym(cg, trap)));
            break;
        }
    }

    switch (inst->op) {
        case OC_IR_WRAP_ADD:
        case OC_IR_WRAP_SUB:
        case OC_IR_WRAP_MUL:
        case OC_IR_BIT_NOT:
        case OC_IR_SHL:
        case OC_IR_CALL:
        case OC_IR_CALL_INDIRECT:
            emit_canonicalize_narrow(cg, inst->result, inst->type);
            break;
        default:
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
                bool float_eq_ne = (prev->op == OC_IR_CMP_EQ || prev->op == OC_IR_CMP_NE) &&
                                   prev->op0 < fn->val_count &&
                                   oc_type_is_float(fn->values[prev->op0].type);
                if (!float_eq_ne) {
                    cg->fused_cmp_val[term->op0] = true;
                }
            }
        }
    }

    free(uses);
}

static void emit_function(OcX64Ctx *cg, const OcIrFn *fn, uint32_t fn_idx) {
    if (fn->is_extern) return;

    cg->fn = fn;
    cg->fn_idx = fn_idx;
    cg->trap_count = 0u;
    oc_hash_index_clear(&cg->trap_index);
    cg->edge_label_counter = 0u;
    cg->cur_debug_file = 1u;
    cg->last_debug_line = 0u;
    if (cg->emit_debug_info && fn->source != NULL) {
        const void *fid = oc_ptrmap_get(&cg->debug_file_map, fn->source);
        if (fid != NULL) cg->cur_debug_file = (uint32_t)(uintptr_t)fid;
    }

    oc_regalloc_run(fn, cg->target, &cg->ra);
    detect_fusable_cmps(cg);

    if (cg->stats != NULL) {
        cg->stats->functions_emitted++;
        cg->stats->regs_assigned += cg->ra.regs_assigned;
        cg->stats->spills += cg->ra.spills;
        cg->stats->copies_coalesced += cg->ra.copies_coalesced;
    }

    uint32_t fn_sym = oc_mach_intern_mangled_sym(cg->mach, fn->name);
    oc_mach_emit_globl(cg->mach, fn_sym);
    if (cg->target->kind == OC_TARGET_SYSV) {
        oc_mach_emit_type_func(cg->mach, fn_sym);
    }
    oc_mach_emit_label(cg->mach, fn_sym);

    /* Prologue */
    oc_mach_emit1(cg->mach, OC_M_PUSH, oc_mop_r64(OC_REG_RBP));
    oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RBP), oc_mop_r64(OC_REG_RSP));
    if (cg->ra.frame_size > 0u) {
        if (cg->target->kind == OC_TARGET_WIN64 && cg->ra.frame_size >= 4096u) {
            uint32_t sym_probe = oc_mach_intern_sym_fmt(cg->mach, ".Lf%" PRIu32 "_stkprobe", cg->fn_idx);
            uint32_t sym_done  = oc_mach_intern_sym_fmt(cg->mach, ".Lf%" PRIu32 "_stkprobe_done", cg->fn_idx);
            oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r32(OC_REG_RAX), oc_mop_imm((int64_t)cg->ra.frame_size));
            oc_mach_emit_label(cg->mach, sym_probe);
            oc_mach_emit2(cg->mach, OC_M_CMP, oc_mop_r64(OC_REG_RAX), oc_mop_imm(4096));
            oc_mach_emit_jcc(cg->mach, OC_CC_LE, sym_done);
            oc_mach_emit2(cg->mach, OC_M_SUB, oc_mop_r64(OC_REG_RSP), oc_mop_imm(4096));
            oc_mach_emit2(cg->mach, OC_M_SUB, oc_mop_r64(OC_REG_RAX), oc_mop_imm(4096));
            oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_R10), rsp_mem(8u, 0u));
            oc_mach_emit1(cg->mach, OC_M_JMP, oc_mop_sym(sym_probe));
            oc_mach_emit_label(cg->mach, sym_done);
            oc_mach_emit2(cg->mach, OC_M_SUB, oc_mop_r64(OC_REG_RSP), oc_mop_r64(OC_REG_RAX));
            oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_R10), rsp_mem(8u, 0u));
        } else {
            oc_mach_emit2(cg->mach, OC_M_SUB, oc_mop_r64(OC_REG_RSP), oc_mop_imm((int64_t)cg->ra.frame_size));
        }
    }
    for (size_t k = 0; k < cg->ra.used_callee_count; k++) {
        uint32_t off = cg->ra.local_bytes + (uint32_t)((k + 1u) * 8u);
        oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, off), oc_mop_r64(cg->ra.used_callee_regs[k]));
    }

    /* Unpack incoming ABI parameters */
    const OcTargetInfo *t = cg->target;
    const OcIrBlock *entry = &fn->blocks[0];
    OcCopyOp entry_copies[32];
    size_t entry_copy_count = 0;
    typedef struct {
        OcValId pv;
        uint32_t in_off;
        uint32_t dst_off;
        uint32_t agg_size;
        uint8_t kind;
    } StackUnpack;
    size_t stack_unpack_cap = entry->param_count * 2u + 1u;
    StackUnpack *stack_unpacks = (StackUnpack *)malloc(stack_unpack_cap * sizeof(StackUnpack));
    OC_ASSERT(stack_unpacks != NULL);
    size_t stack_unpack_count = 0;

    uint32_t gpr_idx = 0;
    uint32_t xmm_idx = 0;
    uint32_t stack_slot = 0;

    if (cg->ra.sret_save_off > 0u) {
        oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, cg->ra.sret_save_off), oc_mop_r64(t->arg_gprs[gpr_idx]));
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
                    oc_mach_emit2(cg->mach, OC_M_MOVSS, rbp_mem(4u, ploc.stack_off), oc_mop_xmm((uint8_t)slot_idx));
                } else {
                    oc_mach_emit2(cg->mach, OC_M_MOVSD, rbp_mem(8u, ploc.stack_off), oc_mop_xmm((uint8_t)slot_idx));
                }
                if (t->kind == OC_TARGET_WIN64) gpr_idx++;
                xmm_idx++;
            } else {
                uint32_t in_off = 16u + t->shadow_space + stack_slot * 8u;
                OC_ASSERT(stack_unpack_count < stack_unpack_cap);
                stack_unpacks[stack_unpack_count++] = (StackUnpack){
                    .pv = pv, .in_off = in_off, .dst_off = ploc.stack_off, .agg_size = 0u, .kind = 1u
                };
                stack_slot++;
            }
        } else if (vc == OC_VCLASS_PAIR) {
            for (uint32_t w = 0; w < 2u; w++) {
                uint32_t dst_off = ploc.stack_off - w * 8u;
                if (gpr_idx < t->arg_gpr_count) {
                    OcValLoc d = { .kind = OC_LOC_STACK, .stack_off = dst_off, .size = 8u };
                    OcValLoc s = { .kind = OC_LOC_REG, .reg = t->arg_gprs[gpr_idx], .size = 8u };
                    OC_ASSERT(entry_copy_count < OC_ARRAY_LEN(entry_copies));
                    entry_copies[entry_copy_count++] = (OcCopyOp){ .dst = d, .src = s, .done = false };
                    gpr_idx++;
                } else {
                    uint32_t in_off = 16u + t->shadow_space + stack_slot * 8u;
                    OC_ASSERT(stack_unpack_count < stack_unpack_cap);
                    stack_unpacks[stack_unpack_count++] = (StackUnpack){
                        .pv = pv, .in_off = in_off, .dst_off = dst_off, .agg_size = 0u, .kind = 1u
                    };
                    stack_slot++;
                }
            }
        } else if (vc == OC_VCLASS_AGGREGATE && ploc.size > 8u) {
            if (gpr_idx < t->arg_gpr_count) {
                emit_mem_copy_words(cg, OC_REG_RBP, ploc.stack_off, t->arg_gprs[gpr_idx++], 0u, ploc.size, true, false);
            } else {
                uint32_t in_off = 16u + t->shadow_space + stack_slot * 8u;
                OC_ASSERT(stack_unpack_count < stack_unpack_cap);
                stack_unpacks[stack_unpack_count++] = (StackUnpack){
                    .pv = pv, .in_off = in_off, .dst_off = ploc.stack_off, .agg_size = ploc.size, .kind = 2u
                };
                stack_slot++;
            }
        } else {
            if (gpr_idx < t->arg_gpr_count) {
                OcValLoc s = { .kind = OC_LOC_REG, .reg = t->arg_gprs[gpr_idx], .size = 8u };
                OC_ASSERT(entry_copy_count < OC_ARRAY_LEN(entry_copies));
                entry_copies[entry_copy_count++] = (OcCopyOp){ .dst = ploc, .src = s, .done = false };
                gpr_idx++;
            } else {
                uint32_t in_off = 16u + t->shadow_space + stack_slot * 8u;
                OC_ASSERT(stack_unpack_count < stack_unpack_cap);
                stack_unpacks[stack_unpack_count++] = (StackUnpack){
                    .pv = pv, .in_off = in_off, .dst_off = ploc.stack_off, .agg_size = 0u, .kind = 0u
                };
                stack_slot++;
            }
        }
    }

    emit_parallel_copies(cg, entry_copies, entry_copy_count);

    for (size_t i = 0; i < stack_unpack_count; i++) {
        if (stack_unpacks[i].kind == 0u) {
            oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RAX), rbp_pos_mem(8u, stack_unpacks[i].in_off));
            emit_store_reg_to_val(cg, OC_REG_RAX, stack_unpacks[i].pv);
        } else if (stack_unpacks[i].kind == 1u) {
            oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_RAX), rbp_pos_mem(8u, stack_unpacks[i].in_off));
            oc_mach_emit2(cg->mach, OC_M_MOV, rbp_mem(8u, stack_unpacks[i].dst_off), oc_mop_r64(OC_REG_RAX));
        } else {
            oc_mach_emit2(cg->mach, OC_M_MOV, oc_mop_r64(OC_REG_R10), rbp_pos_mem(8u, stack_unpacks[i].in_off));
            emit_mem_copy_words(cg, OC_REG_RBP, stack_unpacks[i].dst_off, OC_REG_R10, 0u,
                                stack_unpacks[i].agg_size, true, false);
        }
    }
    free(stack_unpacks);

    /* Emit basic blocks in RPO order */
    for (size_t r = 0; r < cg->ra.block_order_count; r++) {
        OcBlockId bid = cg->ra.block_order[r];
        OcBlockId next_bid = (r + 1u < cg->ra.block_order_count)
            ? cg->ra.block_order[r + 1u]
            : OC_BLOCK_INVALID;
        const OcIrBlock *blk = &fn->blocks[bid];

        if (r > 0) {
            oc_mach_emit_label(cg->mach, block_sym(cg, bid));
        }
        for (size_t i = 0; i < blk->inst_count; i++) {
            if (cg->emit_debug_info && blk->insts[i].debug_line > 0 &&
                blk->insts[i].debug_line != cg->last_debug_line) {
                cg->last_debug_line = blk->insts[i].debug_line;
                oc_mach_emit_debug_loc(cg->mach, cg->cur_debug_file, cg->last_debug_line);
            }
            emit_inst(cg, bid, &blk->insts[i], next_bid);
        }
    }

    emit_trap_stubs(cg);

    free(cg->fused_cmp_val);
    cg->fused_cmp_val = NULL;
    oc_regalloc_free(&cg->ra);
}

/* --- Static Data --- */

/* Emits bytes [from, to) of an initializer image, with long runs of zeros as `.zero` */
static void emit_image_bytes(OcMachModule *m, const uint8_t *bytes, uint64_t from, uint64_t to) {
    uint64_t pos = from;
    while (pos < to) {
        uint64_t z = pos;
        while (z < to && bytes[z] == 0u) z++;
        if (z - pos >= 16u || z == to) {
            if (z > pos) oc_mach_emit_data_zero(m, z - pos);
            pos = z;
            continue;
        }
        uint64_t e = pos;
        while (e < to) {
            if (bytes[e] != 0u) {
                e++;
                continue;
            }
            uint64_t zz = e;
            while (zz < to && bytes[zz] == 0u) zz++;
            if (zz - e >= 16u) break;
            e = zz;
        }
        oc_mach_emit_data_bytes(m, bytes + pos, (size_t)(e - pos), false);
        pos = e;
    }
}

/* Globals: mutable ones in .data (or .bss when all zero), read-only ones in .rodata (or the
 * relocated read-only section when they hold addresses) */
static void emit_globals(const OcIrModule *mod, OcMachModule *m) {
    for (size_t i = 0; i < mod->global_count; i++) {
        const OcIrGlobal *g = &mod->globals[i];
        bool zero = g->reloc_count == 0u;
        for (uint64_t k = 0; zero && k < g->size; k++) zero = g->bytes[k] == 0u;
        OcMachOpcode sec = g->is_mut ? (zero ? OC_M_SECTION_BSS : OC_M_SECTION_DATA)
                                     : (g->reloc_count > 0u ? OC_M_SECTION_RELRO : OC_M_SECTION_RODATA);
        oc_mach_emit_section_op(m, sec);
        oc_mach_emit_balign(m, g->align > 8u ? g->align : 8u);
        oc_mach_emit_label(m, oc_mach_intern_mangled_sym(m, g->name));
        if (g->size == 0u) {
            oc_mach_emit_data_zero(m, 1u);
            continue;
        }
        if (sec == OC_M_SECTION_BSS) {
            oc_mach_emit_data_zero(m, g->size);
            continue;
        }
        uint64_t pos = 0;
        for (size_t r = 0; r < g->reloc_count; r++) {
            const OcIrDataReloc *rel = &g->relocs[r];
            emit_image_bytes(m, g->bytes, pos, rel->offset);
            oc_mach_emit_data_addr64(m, oc_mach_intern_mangled_sym(m, rel->sym), rel->addend);
            pos = rel->offset + 8u;
        }
        emit_image_bytes(m, g->bytes, pos, g->size);
    }
}

/* --- Public Entry Points --- */

bool oc_x64_codegen_module(const OcIrModule *mod, OcTargetKind target_kind,
                           const OcCodegenOptions *opts, OcMachModule *out_mach,
                           OcCodegenStats *stats, OcDiagEngine *diag) {
    OC_ASSERT(mod != NULL && out_mach != NULL);

    oc_mach_module_init(out_mach, target_kind);

    OcX64Ctx cg;
    memset(&cg, 0, sizeof(cg));
    cg.mod = mod;
    cg.target = oc_target_info(target_kind);
    cg.mach = out_mach;
    cg.stats = stats;
    cg.diag = diag;
    cg.emit_debug_info = (opts != NULL && opts->emit_debug_info);
    oc_hash_index_init(&cg.string_index);
    oc_hash_index_init(&cg.float_index);
    oc_hash_index_init(&cg.trap_index);

    if (cg.emit_debug_info) {
        oc_ptrmap_init(&cg.debug_file_map, &out_mach->arena, 32u);
        for (size_t i = 0; i <= mod->fn_count; i++) {
            const OcSourceFile *src = i < mod->fn_count ? mod->fns[i]->source : mod->source;
            if (src == NULL || src->path == NULL) continue;
            if (oc_ptrmap_get(&cg.debug_file_map, src) != NULL) continue;
            uint32_t fid = (uint32_t)(++cg.debug_file_count);
            oc_ptrmap_put(&cg.debug_file_map, &out_mach->arena, src, (const void *)(uintptr_t)fid);
            oc_mach_emit_debug_file(out_mach, fid, src->path);
        }
    }

    oc_mach_emit_section(out_mach, false);

    for (size_t i = 0; i < mod->fn_count; i++) {
        if (mod->fns[i]->is_extern) {
            uint32_t esym = oc_mach_intern_mangled_sym(out_mach, mod->fns[i]->name);
            oc_mach_emit_extern(out_mach, esym);
        }
    }

    for (size_t i = 0; i < mod->fn_count; i++) {
        cg.last_debug_line = 0;
        emit_function(&cg, mod->fns[i], (uint32_t)i);
    }
    if (cg.used_panic) {
        emit_panic_routine(&cg);
    }
    if (cg.used_eprint) {
        emit_eprint_routine(&cg);
    }

    /* Vtables: entry `i` is the 8-byte thunk at `label + 8*i`, which jumps to the method */
    for (size_t i = 0; i < mod->vtable_count; i++) {
        const OcIrVtable *vt = &mod->vtables[i];
        uint32_t vlabel = oc_mach_intern_mangled_sym(out_mach, vt->label);
        oc_mach_emit_balign(out_mach, 8u);
        oc_mach_emit_label(out_mach, vlabel);
        for (size_t k = 0; k < vt->entry_count; k++) {
            uint32_t esym = oc_mach_intern_mangled_sym(out_mach, vt->entries[k]);
            oc_mach_emit1(out_mach, OC_M_JMP, oc_mop_sym(esym));
            oc_mach_emit_balign(out_mach, 8u);
        }
    }

    emit_globals(mod, out_mach);

    /* Read-only constant pool (strings & floats) */
    if (cg.string_count > 0u || cg.float_count > 0u) {
        oc_mach_emit_section(out_mach, true);

        for (size_t i = 0; i < cg.string_count; i++) {
            const OcStrPoolEntry *e = &cg.strings[i];
            uint32_t ssym = oc_mach_intern_sym_fmt(out_mach, ".Lstr_%" PRIu32, e->id);
            oc_mach_emit_label(out_mach, ssym);
            oc_mach_emit_data_bytes(out_mach, e->bytes, e->len, true);
        }

        for (size_t i = 0; i < cg.float_count; i++) {
            const OcFloatPoolEntry *e = &cg.floats[i];
            uint32_t fsym = oc_mach_intern_sym_fmt(out_mach, ".Lflt_%" PRIu32, e->id);
            oc_mach_emit_balign(out_mach, e->is_f32 ? 4u : 8u);
            oc_mach_emit_label(out_mach, fsym);
            if (e->is_f32) {
                oc_mach_emit_data_u32(out_mach, (uint32_t)e->bits);
            } else {
                oc_mach_emit_data_u64(out_mach, e->bits);
            }
        }
    }

    if (opts == NULL || !opts->disable_peephole) {
        size_t pedits = oc_x64_peephole_optimize_mach(out_mach);
        if (stats != NULL) stats->peephole_edits += pedits;
    }

    for (size_t i = 0; i < cg.string_count; i++) {
        free(cg.strings[i].bytes);
    }
    free(cg.strings);
    free(cg.floats);
    free(cg.traps);
    oc_hash_index_free(&cg.string_index);
    oc_hash_index_free(&cg.float_index);
    oc_hash_index_free(&cg.trap_index);
    return true;
}

bool oc_x64_emit_module_ex(const OcIrModule *mod, OcTargetKind target_kind,
                           const OcCodegenOptions *opts, OcStrBuf *out_asm,
                           OcCodegenStats *stats, OcDiagEngine *diag) {
    OC_ASSERT(mod != NULL && out_asm != NULL);
    OcMachModule mach;
    bool ok = oc_x64_codegen_module(mod, target_kind, opts, &mach, stats, diag);
    if (ok) {
        oc_x64_mach_format(&mach, out_asm);
    }
    oc_mach_module_destroy(&mach);
    return ok;
}

bool oc_x64_emit_module(const OcIrModule *mod, OcTargetKind target_kind,
                        OcStrBuf *out_asm, OcCodegenStats *stats, OcDiagEngine *diag) {
    return oc_x64_emit_module_ex(mod, target_kind, NULL, out_asm, stats, diag);
}
