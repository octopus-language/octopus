#include "backend/peephole.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *ptr;
    size_t len;
    bool removed;
    const char *replacement; /* Optional static/owned replacement line */
    char repl_buf[96];
} AsmLine;

static OcStr trim_ws(OcStr s) {
    while (s.len > 0 && (s.data[0] == ' ' || s.data[0] == '\t' || s.data[0] == '\r')) {
        s.data++;
        s.len--;
    }
    while (s.len > 0 && (s.data[s.len - 1u] == ' ' || s.data[s.len - 1u] == '\t' || s.data[s.len - 1u] == '\r')) {
        s.len--;
    }
    return s;
}

static bool parse_mov(OcStr line, OcStr *out_dst, OcStr *out_src) {
    OcStr t = trim_ws(line);
    if (!oc_str_starts_with(t, OC_STR_LIT("mov "))) return false;
    OcStr rest = trim_ws(oc_str_slice(t, 4u, t.len));
    size_t comma = SIZE_MAX;
    for (size_t i = 0; i < rest.len; i++) {
        if (rest.data[i] == ',') {
            comma = i;
            break;
        }
    }
    if (comma == SIZE_MAX) return false;
    *out_dst = trim_ws(oc_str_slice(rest, 0u, comma));
    *out_src = trim_ws(oc_str_slice(rest, comma + 1u, rest.len));
    return out_dst->len > 0 && out_src->len > 0;
}

static bool is_reg64_name(OcStr s, const char **out_reg32) {
    static const struct { const char *r64; const char *r32; } map[] = {
        { "rax", "eax" }, { "rcx", "ecx" }, { "rdx", "edx" }, { "rbx", "ebx" },
        { "rsi", "esi" }, { "rdi", "edi" }, { "r8", "r8d" },  { "r9", "r9d" },
        { "r10", "r10d" }, { "r11", "r11d" }, { "r12", "r12d" }, { "r13", "r13d" },
        { "r14", "r14d" }, { "r15", "r15d" }
    };
    for (size_t i = 0; i < OC_ARRAY_LEN(map); i++) {
        if (oc_str_eq_cstr(s, map[i].r64)) {
            if (out_reg32 != NULL) *out_reg32 = map[i].r32;
            return true;
        }
    }
    return false;
}

static bool line_reads_flags(OcStr line) {
    OcStr t = trim_ws(line);
    if (t.len < 2u) return false;
    if (t.data[0] == 'j' && !oc_str_starts_with(t, OC_STR_LIT("jmp "))) return true;
    if (oc_str_starts_with(t, OC_STR_LIT("set"))) return true;
    if (oc_str_starts_with(t, OC_STR_LIT("cmov"))) return true;
    if (oc_str_starts_with(t, OC_STR_LIT("adc ")) || oc_str_starts_with(t, OC_STR_LIT("sbb "))) return true;
    return false;
}

/* True when an operand is a full 64-bit location (64-bit GPR or `qword ptr` memory).
 * Moves between narrower locations are never no-ops on x86-64: a 32-bit register
 * write zero-extends into the upper half, so `mov ecx, ecx` must be kept. */
static bool is_full_width_operand(OcStr s) {
    if (is_reg64_name(s, NULL)) return true;
    return oc_str_starts_with(s, OC_STR_LIT("qword ptr "));
}

static bool line_writes_flags_only(OcStr line) {
    static const char *const writers[] = {
        "cmp ", "test ", "add ", "sub ", "and ", "or ", "xor ", "neg ", "inc ", "dec ",
        "imul ", "shl ", "shr ", "sar ", "ucomisd ", "ucomiss ", "comisd ", "comiss "
    };
    OcStr t = trim_ws(line);
    for (size_t i = 0; i < OC_ARRAY_LEN(writers); i++) {
        if (oc_str_starts_with(t, oc_str_from_cstr(writers[i]))) return true;
    }
    return false;
}

static bool line_preserves_flags(OcStr line) {
    OcStr t = trim_ws(line);
    return oc_str_starts_with(t, OC_STR_LIT("mov")) || oc_str_starts_with(t, OC_STR_LIT("lea ")) ||
           oc_str_starts_with(t, OC_STR_LIT("push ")) || oc_str_starts_with(t, OC_STR_LIT("pop "));
}

static size_t next_live_line(const AsmLine *lines, size_t count, size_t start) {
    for (size_t i = start; i < count; i++) {
        if (lines[i].removed) continue;
        OcStr t = trim_ws(oc_str_from_parts(lines[i].ptr, lines[i].len));
        if (t.len == 0) continue;
        return i;
    }
    return SIZE_MAX;
}

size_t oc_x64_peephole_optimize(OcStrBuf *asm_buf) {
    if (asm_buf == NULL || asm_buf->len == 0) return 0u;

    /* Split asm_buf into lines */
    size_t line_cap = 256u;
    size_t line_count = 0;
    AsmLine *lines = (AsmLine *)malloc(line_cap * sizeof(AsmLine));
    OC_ASSERT(lines != NULL);

    const char *p = asm_buf->data;
    const char *end = asm_buf->data + asm_buf->len;
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t len = nl != NULL ? (size_t)(nl - p) : (size_t)(end - p);
        if (line_count >= line_cap) {
            line_cap *= 2u;
            lines = (AsmLine *)realloc(lines, line_cap * sizeof(AsmLine));
            OC_ASSERT(lines != NULL);
        }
        lines[line_count++] = (AsmLine){
            .ptr = p,
            .len = len,
            .removed = false,
            .replacement = NULL
        };
        p = nl != NULL ? (nl + 1) : end;
    }

    size_t edits = 0;

    for (size_t i = 0; i < line_count; i++) {
        if (lines[i].removed) continue;
        OcStr cur = oc_str_from_parts(lines[i].ptr, lines[i].len);
        OcStr tcur = trim_ws(cur);
        if (tcur.len == 0) continue;

        /* Rule 1: Redundant self-move `mov X, X` */
        OcStr dst = { 0 }, src = { 0 };
        if (parse_mov(tcur, &dst, &src)) {
            if (oc_str_eq(dst, src) && is_full_width_operand(dst)) {
                lines[i].removed = true;
                edits++;
                continue;
            }

            /* Rule 2: `mov reg64, 0` -> `xor reg32, reg32` when next live instruction does not read flags */
            const char *r32 = NULL;
            if (oc_str_eq_cstr(src, "0") && is_reg64_name(dst, &r32)) {
                /* `xor` clobbers flags: only rewrite when the flags are provably dead, i.e. a
                 * flag-writing instruction (or call/ret) is reached through flag-preserving
                 * instructions before any flag reader, label, or jump. */
                bool flag_sensitive = true;
                for (size_t k = next_live_line(lines, line_count, i + 1u); k != SIZE_MAX;
                     k = next_live_line(lines, line_count, k + 1u)) {
                    OcStr nl = trim_ws(oc_str_from_parts(lines[k].ptr, lines[k].len));
                    if (line_reads_flags(nl)) break;
                    if (line_writes_flags_only(nl) || oc_str_starts_with(nl, OC_STR_LIT("call ")) ||
                        oc_str_eq_cstr(nl, "ret")) {
                        flag_sensitive = false;
                        break;
                    }
                    if (!line_preserves_flags(nl)) break;
                }
                if (!flag_sensitive) {
                    snprintf(lines[i].repl_buf, sizeof(lines[i].repl_buf), "    xor %s, %s", r32, r32);
                    lines[i].replacement = lines[i].repl_buf;
                    edits++;
                }
            }

            /* Rule 3: `mov A, B` followed immediately by `mov B, A` (including `[rbp - N]` store+reload) */
            size_t nxt = next_live_line(lines, line_count, i + 1u);
            if (nxt != SIZE_MAX) {
                OcStr nline = oc_str_from_parts(lines[nxt].ptr, lines[nxt].len);
                OcStr ndst = { 0 }, nsrc = { 0 };
                if (parse_mov(nline, &ndst, &nsrc)) {
                    if (oc_str_eq(ndst, src) && oc_str_eq(nsrc, dst) &&
                        is_full_width_operand(dst) && is_full_width_operand(src)) {
                        lines[nxt].removed = true;
                        edits++;
                    }
                }
            }
            continue;
        }

        /* Rule 4: Fallthrough jump `jmp .Lfoo` directly followed by `.Lfoo:` */
        if (oc_str_starts_with(tcur, OC_STR_LIT("jmp "))) {
            OcStr target = trim_ws(oc_str_slice(tcur, 4u, tcur.len));
            size_t nxt = next_live_line(lines, line_count, i + 1u);
            if (nxt != SIZE_MAX && target.len > 0) {
                OcStr nt = trim_ws(oc_str_from_parts(lines[nxt].ptr, lines[nxt].len));
                if (nt.len == target.len + 1u && nt.data[nt.len - 1u] == ':' &&
                    oc_str_eq(oc_str_slice(nt, 0u, target.len), target)) {
                    lines[i].removed = true;
                    edits++;
                }
            }
        }
    }

    if (edits > 0) {
        OcStrBuf rebuilt;
        oc_strbuf_init(&rebuilt);
        for (size_t i = 0; i < line_count; i++) {
            if (lines[i].removed) continue;
            if (lines[i].replacement != NULL) {
                oc_strbuf_push_cstr(&rebuilt, lines[i].replacement);
            } else {
                oc_strbuf_push_str(&rebuilt, oc_str_from_parts(lines[i].ptr, lines[i].len));
            }
            oc_strbuf_push_char(&rebuilt, '\n');
        }
        oc_strbuf_free(asm_buf);
        *asm_buf = rebuilt;
    }

    free(lines);
    return edits;
}
