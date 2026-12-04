#include "backend/driver.h"
#include "backend/peephole.h"
#include "backend/target.h"
#include "backend/x64_codegen.h"
#include "backend/x64_mach.h"
#include "backend/x64_obj.h"
#include "common/diag.h"
#include "common/fs.h"
#include "common/str.h"
#include "frontend/ast.h"
#include "frontend/lexer.h"
#include "frontend/parser.h"
#include "ir/ir.h"
#include "ir/ir_lower.h"
#include "ir/ir_opt.h"
#include "sema/sema.h"
#include "test_harness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool compile_code_to_asm(const char *code, OcOptLevel opt, OcTargetKind target,
                                OcStrBuf *out_asm, OcCodegenStats *stats, OcDiagEngine *diag) {
    OcSourceFile src;
    if (oc_source_from_memory("e2e.oct", oc_str_from_cstr(code), &src) != OC_FILE_OK) {
        return false;
    }
    OcTokenList tokens;
    oc_token_list_init(&tokens);
    OcLexer lex;
    oc_lexer_init(&lex, &src, diag);
    bool ok = oc_lexer_tokenize_all(&lex, &tokens);

    OcModule mod;
    memset(&mod, 0, sizeof(mod));
    if (ok) ok = oc_parse_module(&src, &tokens, diag, &mod);

    OcSemaResult sema;
    memset(&sema, 0, sizeof(sema));
    bool ran_sema = false;
    if (ok) {
        ok = oc_sema_analyze(&mod, diag, &sema);
        ran_sema = true;
    }

    OcIrModule ir;
    memset(&ir, 0, sizeof(ir));
    bool ran_ir = false;
    if (ok) {
        ok = oc_ir_lower_module(&mod, &sema, diag, &ir);
        ran_ir = true;
    }
    if (ok) ok = oc_ir_optimize_module(&ir, opt, NULL, diag);
    if (ok) ok = oc_x64_emit_module(&ir, target, out_asm, stats, diag);

    if (!ok) {
        oc_diag_print_all(diag, stderr);
    }

    if (ran_ir) oc_ir_module_destroy(&ir);
    if (ran_sema) oc_sema_result_destroy(&sema);
    oc_module_destroy(&mod);
    oc_token_list_free(&tokens);
    oc_source_free(&src);
    return ok;
}

static int decode_exit_code(int raw_status) {
#if defined(_WIN32)
    return raw_status;
#else
    return (raw_status >> 8) & 0xFF;
#endif
}

static void slurp_file(const char *path, OcStrBuf *out) {
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) return;
    char buf[256];
    size_t nread = 0;
    while ((nread = fread(buf, 1u, sizeof(buf), fp)) > 0) {
        oc_strbuf_push_str(out, oc_str_from_parts(buf, nread));
    }
    fclose(fp);
}

static bool build_and_run_e2e_io(const char *name, const char *code, OcOptLevel opt,
                                 int *out_exit_code, OcStrBuf *out_stdout, OcStrBuf *out_stderr) {
    OcDiagEngine diag;
    oc_diag_init(&diag);

    OcStrBuf asm_buf;
    oc_strbuf_init(&asm_buf);
    OcTargetKind host = oc_target_host_default();
    const OcTargetInfo *tinfo = oc_target_info(host);

    if (!compile_code_to_asm(code, opt, host, &asm_buf, NULL, &diag)) {
        oc_strbuf_free(&asm_buf);
        oc_diag_destroy(&diag);
        return false;
    }

    OcStrBuf exe_path, out_file, err_file, cmd;
    oc_strbuf_init(&exe_path);
    oc_strbuf_init(&out_file);
    oc_strbuf_init(&err_file);
    oc_strbuf_init(&cmd);

    oc_strbuf_push_fmt(&exe_path, "oc_e2e_%s_O%d%s", name, (int)opt, tinfo->exe_ext);
    oc_strbuf_push_fmt(&out_file, "oc_e2e_%s_O%d.stdout.txt", name, (int)opt);
    oc_strbuf_push_fmt(&err_file, "oc_e2e_%s_O%d.stderr.txt", name, (int)opt);

    bool ok = oc_backend_assemble_and_link(oc_strbuf_as_str(&asm_buf), host,
                                           oc_strbuf_cstr(&exe_path), false, &diag);
    if (!ok) {
        oc_diag_print_all(&diag, stderr);
        goto cleanup;
    }

#if defined(_WIN32)
    oc_strbuf_push_fmt(&cmd, ".\\%s > \"%s\" 2> \"%s\"", oc_strbuf_cstr(&exe_path),
                       oc_strbuf_cstr(&out_file), oc_strbuf_cstr(&err_file));
#else
    oc_strbuf_push_fmt(&cmd, "./%s > \"%s\" 2> \"%s\"", oc_strbuf_cstr(&exe_path),
                       oc_strbuf_cstr(&out_file), oc_strbuf_cstr(&err_file));
#endif

    int raw = system(oc_strbuf_cstr(&cmd));
    if (out_exit_code != NULL) {
        *out_exit_code = decode_exit_code(raw);
    }

    if (out_stdout != NULL) slurp_file(oc_strbuf_cstr(&out_file), out_stdout);
    if (out_stderr != NULL) slurp_file(oc_strbuf_cstr(&err_file), out_stderr);

cleanup:
    remove(oc_strbuf_cstr(&exe_path));
    remove(oc_strbuf_cstr(&out_file));
    remove(oc_strbuf_cstr(&err_file));
    oc_strbuf_free(&exe_path);
    oc_strbuf_free(&out_file);
    oc_strbuf_free(&err_file);
    oc_strbuf_free(&cmd);
    oc_strbuf_free(&asm_buf);
    oc_diag_destroy(&diag);
    return ok;
}

static bool build_and_run_e2e(const char *name, const char *code, OcOptLevel opt,
                              int *out_exit_code, OcStrBuf *out_stdout) {
    return build_and_run_e2e_io(name, code, opt, out_exit_code, out_stdout, NULL);
}

static void test_backend_win64_vs_sysv_abi(OcTestCtx *ctx) {
    const char *code =
        "extern \"C\" fn puts(s: [*]u8) -> i32\n"
        "fn sum_loop(nums: []i32, factor: i32) -> i32 {\n"
        "    var total: i32 = 0\n"
        "    for i in 0..nums.len {\n"
        "        total += nums[i] * 3 + factor\n"
        "    }\n"
        "    return total\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let s = \"hello\"\n"
        "    unsafe {\n"
        "        return puts(s.ptr)\n"
        "    }\n"
        "}\n";

    OcDiagEngine diag;
    oc_diag_init(&diag);

    /* Win64 assembly checks */
    OcStrBuf win_asm;
    oc_strbuf_init(&win_asm);
    OcCodegenStats win_stats = { 0 };
    OC_EXPECT(ctx, compile_code_to_asm(code, OC_OPT_O1, OC_TARGET_WIN64, &win_asm, &win_stats, &diag));
    const char *ws = oc_strbuf_cstr(&win_asm);
    OC_EXPECT(ctx, strstr(ws, ".intel_syntax noprefix") != NULL);
    OC_EXPECT(ctx, strstr(ws, ".section .rdata,\"dr\"") != NULL);
    OC_EXPECT(ctx, strstr(ws, "rcx") != NULL);
    OC_EXPECT(ctx, strstr(ws, "lea ") != NULL);
    OC_EXPECT(ctx, win_stats.lea_folded > 0u);
    OC_EXPECT(ctx, win_stats.cmp_branch_fused > 0u);
    OC_EXPECT(ctx, strstr(ws, ".note.GNU-stack") == NULL);
    oc_strbuf_free(&win_asm);

    /* System V AMD64 assembly checks */
    OcStrBuf sysv_asm;
    oc_strbuf_init(&sysv_asm);
    OcCodegenStats sysv_stats = { 0 };
    OC_EXPECT(ctx, compile_code_to_asm(code, OC_OPT_O1, OC_TARGET_SYSV, &sysv_asm, &sysv_stats, &diag));
    const char *ss = oc_strbuf_cstr(&sysv_asm);
    OC_EXPECT(ctx, strstr(ss, ".section .rodata") != NULL);
    OC_EXPECT(ctx, strstr(ss, ".type sum_loop, @function") != NULL);
    OC_EXPECT(ctx, strstr(ss, "rdi") != NULL);
    OC_EXPECT(ctx, strstr(ss, ".note.GNU-stack") != NULL);
    OC_EXPECT(ctx, sysv_stats.lea_folded > 0u);
    OC_EXPECT(ctx, sysv_stats.cmp_branch_fused > 0u);
    oc_strbuf_free(&sysv_asm);

    oc_diag_destroy(&diag);
}

static void test_backend_e2e_arithmetic_and_exit(OcTestCtx *ctx) {
    const char *code =
        "fn add(a: i32, b: i32) -> i32 {\n"
        "    return a + b\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let r = add(20, 22)\n"
        "    return r\n"
        "}\n";

    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int exit_code = -1;
        OC_EXPECT(ctx, build_and_run_e2e("arith", code, levels[i], &exit_code, NULL));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 42u);
    }
}

static void test_backend_e2e_stdout_ffi(OcTestCtx *ctx) {
    const char *code =
        "extern \"C\" fn puts(s: [*]u8) -> i32\n"
        "fn main() -> i32 {\n"
        "    let msg = \"Hello from Octopus!\"\n"
        "    unsafe {\n"
        "        let _ = puts(msg.ptr)\n"
        "    }\n"
        "    return (msg.len as i32) - 19\n"
        "}\n";

    int exit_code = -1;
    OcStrBuf stdout_buf;
    oc_strbuf_init(&stdout_buf);
    OC_EXPECT(ctx, build_and_run_e2e("stdout", code, OC_OPT_O1, &exit_code, &stdout_buf));
    OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);
    OC_EXPECT(ctx, strstr(oc_strbuf_cstr(&stdout_buf), "Hello from Octopus!") != NULL);
    oc_strbuf_free(&stdout_buf);
}

static void test_backend_e2e_spec_complete_program(OcTestCtx *ctx) {
    const char *code =
        "struct Counter {\n"
        "    value: i32\n"
        "    step: i32\n"
        "    fn tick(mut self) {\n"
        "        self.value += self.step\n"
        "    }\n"
        "}\n"
        "fn sum_positive(nums: []i32) -> i32 {\n"
        "    var total: i32 = 0\n"
        "    for n in nums {\n"
        "        if n > 0 and n < 1000 {\n"
        "            total += n\n"
        "        }\n"
        "    }\n"
        "    return total\n"
        "}\n"
        "fn find_first(nums: []i32, target: i32) -> ?usize {\n"
        "    for i in 0..nums.len {\n"
        "        if nums[i] == target {\n"
        "            return i\n"
        "        }\n"
        "    }\n"
        "    return null\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    var c = Counter { value: 10, step: 5 }\n"
        "    c.tick()\n"
        "    c.tick()\n"
        "    let values = [10, -3, 25, 42]\n"
        "    let total = sum_positive(values)\n"
        "    if let idx = find_first(values, 25) {\n"
        "        if total == 77 and idx == 2 {\n"
        "            return c.value - 20\n"
        "        }\n"
        "    }\n"
        "    return 1\n"
        "}\n";

    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int exit_code = -1;
        OC_EXPECT(ctx, build_and_run_e2e("spec", code, levels[i], &exit_code, NULL));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);
    }
}

static void test_backend_e2e_recursion_many_args_and_swap(OcTestCtx *ctx) {
    const char *code =
        "fn fib(n: i32) -> i32 {\n"
        "    if n <= 1 {\n"
        "        return n\n"
        "    }\n"
        "    return fib(n - 1) + fib(n - 2)\n"
        "}\n"
        "fn sum8(a: i32, b: i32, c: i32, d: i32, e: i32, f: i32, g: i32, h: i32) -> i32 {\n"
        "    return a + b + c + d + e + f + g + h\n"
        "}\n"
        "fn iter_fib(n: i32) -> i32 {\n"
        "    var a: i32 = 0\n"
        "    var b: i32 = 1\n"
        "    for i in 0..n {\n"
        "        let next = a + b\n"
        "        a = b\n"
        "        b = next\n"
        "    }\n"
        "    return a\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let f1 = fib(10)\n"
        "    let f2 = iter_fib(10)\n"
        "    let s = sum8(1, 2, 3, 4, 5, 6, 7, 8)\n"
        "    if f1 == 55 and f2 == 55 and s == 36 {\n"
        "        return 0\n"
        "    }\n"
        "    return 1\n"
        "}\n";

    int exit_code = -1;
    OC_EXPECT(ctx, build_and_run_e2e("rec_args", code, OC_OPT_O1, &exit_code, NULL));
    OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);
}

static void test_backend_e2e_enums_errors_optionals_floats(OcTestCtx *ctx) {
    const char *code =
        "error MathErr { DivZero }\n"
        "enum Expr {\n"
        "    Zero\n"
        "    Lit(i32)\n"
        "}\n"
        "fn safe_div(a: i32, b: i32) -> i32 ! MathErr {\n"
        "    if b == 0 {\n"
        "        return MathErr.DivZero\n"
        "    }\n"
        "    return a / b\n"
        "}\n"
        "fn eval(e: Expr) -> i32 {\n"
        "    match e {\n"
        "        Expr.Zero => return 0\n"
        "        Expr.Lit(v) => return v\n"
        "    }\n"
        "}\n"
        "fn maybe_num(flag: bool) -> ?i32 {\n"
        "    if flag { return 15 }\n"
        "    return null\n"
        "}\n"
        "fn neg64(x: f64) -> f64 { return -x }\n"
        "fn neg32(x: f32) -> f32 { return -x }\n"
        "fn f64_bits(x: f64) -> u64 {\n"
        "    let v: f64 = x\n"
        "    unsafe {\n"
        "        let p: *u64 = (&v as *f64) as *u64\n"
        "        return p.*\n"
        "    }\n"
        "}\n"
        "fn f32_bits(x: f32) -> u32 {\n"
        "    let v: f32 = x\n"
        "    unsafe {\n"
        "        let p: *u32 = (&v as *f32) as *u32\n"
        "        return p.*\n"
        "    }\n"
        "}\n"
        "fn make_nan64(z: f64) -> f64 { return z / z }\n"
        "fn make_nan32(z: f32) -> f32 { return z / z }\n"
        "fn u64_to_f64(u: u64) -> f64 { return u as f64 }\n"
        "fn u64_to_f32(u: u64) -> f32 { return u as f32 }\n"
        "fn i8_to_f64(v: i8) -> f64 { return v as f64 }\n"
        "fn main() -> i32 {\n"
        "    let a = safe_div(84, 2) catch 0\n"
        "    let b = safe_div(10, 0) catch 5\n"
        "    let c = maybe_num(false) orelse 3\n"
        "    let d = eval(Expr.Lit(7))\n"
        "    let f: f64 = 2.5 + 1.5\n"
        "    let fi: i32 = f as i32\n"
        "    if a != 42 or b != 5 or c != 3 or d != 7 or fi != 4 { return 1 }\n"
        "    // Float negation must flip the sign bit: -(+0.0) == -0.0, -(-0.0) == +0.0\n"
        "    let nz64: f64 = neg64(0.0)\n"
        "    if f64_bits(nz64) != 0x8000000000000000 { return 2 }\n"
        "    if f64_bits(neg64(nz64)) != 0 { return 3 }\n"
        "    if (1.0 / nz64) > 0.0 { return 4 }\n"
        "    if f64_bits(-0.0) != 0x8000000000000000 { return 5 }\n"
        "    let nz32: f32 = neg32(0.0)\n"
        "    if f32_bits(nz32) != 0x80000000 { return 6 }\n"
        "    if f32_bits(neg32(nz32)) != 0 { return 7 }\n"
        "    if ((1.0 as f32) / nz32) > (0.0 as f32) { return 8 }\n"
        "    // IEEE 754 NaN comparisons (both value form and fused branch form)\n"
        "    let nan64: f64 = make_nan64(0.0)\n"
        "    if nan64 == nan64 { return 9 }\n"
        "    if not (nan64 != nan64) { return 10 }\n"
        "    if nan64 < 0.0 or nan64 <= 0.0 or nan64 > 0.0 or nan64 >= 0.0 { return 11 }\n"
        "    let eq_v: bool = (nan64 == nan64)\n"
        "    let ne_v: bool = (nan64 != nan64)\n"
        "    let lt_v: bool = (nan64 < 0.0)\n"
        "    let le_v: bool = (nan64 <= 0.0)\n"
        "    if eq_v or (not ne_v) or lt_v or le_v { return 12 }\n"
        "    let nan32: f32 = make_nan32(0.0 as f32)\n"
        "    if nan32 == nan32 or not (nan32 != nan32) or nan32 < (0.0 as f32) or nan32 <= (0.0 as f32) { return 13 }\n"
        "    // Unsigned u64 (MSB set) and narrow signed i8 -> float conversions\n"
        "    if u64_to_f64(0xFFFFFFFFFFFFFFFF as u64) < 0.0 { return 14 }\n"
        "    if f64_bits(u64_to_f64(0x8000000000000000 as u64)) != 0x43E0000000000000 { return 15 }\n"
        "    if f32_bits(u64_to_f32(0x8000000000000000 as u64)) != 0x5F000000 { return 16 }\n"
        "    if i8_to_f64(-1 as i8) != -1.0 { return 17 }\n"
        "    return 0\n"
        "}\n";

    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int exit_code = -1;
        OC_EXPECT(ctx, build_and_run_e2e("features", code, levels[i], &exit_code, NULL));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);
    }
}

/* Runtime checks report "<file>:<line>: panic: <reason>" on stderr and exit with 101,
 * identically at every optimization level (operands come through calls, so nothing folds) */
static void test_backend_e2e_runtime_panics(OcTestCtx *ctx) {
    static const struct {
        const char *name;
        const char *code;
        const char *expected;
    } cases[] = {
        { "p_add", "fn add(a: i32, b: i32) -> i32 { return a + b }\n"
                   "fn main() -> i32 { return add(2147483647, 1) }\n",
          "e2e.oct:1: panic: integer overflow" },
        { "p_mul8", "fn mul(a: i8, b: i8) -> i8 { return a * b }\n"
                    "fn main() -> i32 { return mul(16, 8) as i32 }\n",
          "e2e.oct:1: panic: integer overflow" },
        { "p_usub", "fn sub(a: u64, b: u64) -> u64 { return a - b }\n"
                    "fn main() -> i32 { return sub(1, 2) as i32 }\n",
          "e2e.oct:1: panic: integer overflow" },
        { "p_neg", "fn neg(a: i64) -> i64 { return -a }\n"
                   "fn main() -> i32 { return neg(-9223372036854775807 - 1) as i32 }\n",
          "e2e.oct:1: panic: integer overflow" },
        { "p_divz", "fn div(a: i32, b: i32) -> i32 { return a / b }\n"
                    "fn main() -> i32 { return div(1, 0) }\n",
          "e2e.oct:1: panic: division by zero" },
        { "p_divo", "fn div(a: i32, b: i32) -> i32 { return a / b }\n"
                    "fn main() -> i32 { return div(-2147483647 - 1, -1) }\n",
          "e2e.oct:1: panic: integer overflow in division" },
        { "p_shl", "fn shl(a: i64, n: i64) -> i64 { return a << n }\n"
                   "fn main() -> i32 { return shl(1, 64) as i32 }\n",
          "e2e.oct:1: panic: shift amount out of range" },
        { "p_idx", "fn get(a: []i64, i: usize) -> i64 { return a[i] }\n"
                   "fn main() -> i32 {\n"
                   "    var arr: [4]i64 = [1, 2, 3, 4]\n"
                   "    return get(arr[0..4], 7) as i32\n"
                   "}\n",
          "e2e.oct:1: panic: index out of bounds" },
    };
    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t c = 0; c < OC_ARRAY_LEN(cases); c++) {
        for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
            int exit_code = -1;
            OcStrBuf err;
            oc_strbuf_init(&err);
            OC_EXPECT(ctx, build_and_run_e2e_io(cases[c].name, cases[c].code, levels[i], &exit_code, NULL, &err));
            OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 101u);
            if (strstr(oc_strbuf_cstr(&err), cases[c].expected) == NULL) {
                fprintf(stderr, "    case %s -O%d: stderr was '%s'\n", cases[c].name, (int)levels[i],
                        oc_strbuf_cstr(&err));
                OC_EXPECT(ctx, false);
            }
            oc_strbuf_free(&err);
        }
    }
}

/* Regressions found by differential fuzzing: narrow-integer canonical form, narrow
 * negative immediates in comparisons, and stack-passed argument counts above 32 */
static void test_backend_e2e_narrow_ints_and_wide_calls(OcTestCtx *ctx) {
    const char *narrow =
        "fn f(a: i8, b: i8, c: i8) -> i64 {\n"
        "    let s = a +% b\n"
        "    var r: i64 = 0\n"
        "    if s < 0 { r = r + 1000 }\n"
        "    r = r + ((s / c) as i64) * 10\n"
        "    let t: u8 = (a as u8) +% (b as u8) +% (b as u8)\n"
        "    r = r + (t / 7) as i64\n"
        "    let m: i16 = (a as i16) *% 400\n"
        "    return r + (m >> 2) as i64\n"
        "}\n"
        "fn ge_min(p: i8) -> i64 {\n"
        "    if p >= (-128 as i8) { return 1 }\n"
        "    return 0\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let r = f(100, 100, 3) + 5558\n" /* f(100, 100, 3) == -5558 */
        "    return (r + ge_min(0) * 40 + ge_min(-128) * 2) as i32\n"
        "}\n";

    OcStrBuf wide;
    oc_strbuf_init(&wide);
    oc_strbuf_push_cstr(&wide, "fn f(");
    for (int i = 0; i < 48; i++) oc_strbuf_push_fmt(&wide, "%sa%d: i64", i ? ", " : "", i);
    oc_strbuf_push_cstr(&wide, ") -> i64 {\n    return a0");
    for (int i = 1; i < 48; i++) oc_strbuf_push_fmt(&wide, " + a%d * %d", i, i % 2 ? 1 : 2);
    oc_strbuf_push_cstr(&wide, "\n}\nfn main() -> i32 {\n    return (f(");
    for (int i = 0; i < 48; i++) oc_strbuf_push_fmt(&wide, "%s%d", i ? ", " : "", i);
    oc_strbuf_push_cstr(&wide, ") % 251) as i32\n}\n");
    /* sum of odd i (576) + 2 * sum of even i (2 * 552) = 1680; 1680 % 251 = 174 */

    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int exit_code = -1;
        OC_EXPECT(ctx, build_and_run_e2e("narrow", narrow, levels[i], &exit_code, NULL));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 42u);
        exit_code = -1;
        OC_EXPECT(ctx, build_and_run_e2e("wide", oc_strbuf_cstr(&wide), levels[i], &exit_code, NULL));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 174u);
    }
    oc_strbuf_free(&wide);
}

static void peephole_case(OcTestCtx *ctx, const char *input, const char *expected) {
    OcStrBuf buf;
    oc_strbuf_init(&buf);
    oc_strbuf_push_cstr(&buf, input);
    oc_x64_peephole_optimize(&buf);
    OC_EXPECT_STR_EQ(ctx, oc_strbuf_cstr(&buf), expected);
    oc_strbuf_free(&buf);
}

static void test_backend_peephole_rules(OcTestCtx *ctx) {
    /* 64-bit self-move is a no-op and is removed */
    peephole_case(ctx, "    mov rax, rax\n    ret\n", "    ret\n");
    /* 32-bit self-move zero-extends the upper half: it must be kept */
    peephole_case(ctx, "    mov ecx, ecx\n    ret\n", "    mov ecx, ecx\n    ret\n");
    /* 64-bit store + reload of the same slot: reload removed */
    peephole_case(ctx,
                  "    mov qword ptr [rbp - 8], rax\n    mov rax, qword ptr [rbp - 8]\n    ret\n",
                  "    mov qword ptr [rbp - 8], rax\n    ret\n");
    /* 32-bit inverse move rewrites the upper half: it must be kept */
    peephole_case(ctx, "    mov eax, ecx\n    mov ecx, eax\n    ret\n",
                  "    mov eax, ecx\n    mov ecx, eax\n    ret\n");
    /* `mov r, 0` -> `xor` only when flags are dead before anything reads them */
    peephole_case(ctx, "    mov rax, 0\n    cmp rdx, 3\n    jl .L1\n",
                  "    xor eax, eax\n    cmp rdx, 3\n    jl .L1\n");
    /* Flags set by `cmp` are still live two instructions later: no rewrite */
    peephole_case(ctx, "    cmp rdx, 3\n    mov rax, 0\n    mov rcx, 1\n    jl .L1\n",
                  "    cmp rdx, 3\n    mov rax, 0\n    mov rcx, 1\n    jl .L1\n");
}

static void test_backend_mach_ir_direct_pipeline(OcTestCtx *ctx) {
    OcMachModule m;
    oc_mach_module_init(&m, OC_TARGET_WIN64);

    /* O(1) symbol interning dedup across many symbols */
    uint32_t first_id = oc_mach_intern_sym_cstr(&m, "main");
    for (int i = 0; i < 400; i++) {
        uint32_t id = oc_mach_intern_sym_fmt(&m, ".Lsym_%d", i);
        uint32_t dup = oc_mach_intern_sym_fmt(&m, ".Lsym_%d", i);
        OC_EXPECT_EQ_U64(ctx, id, dup);
    }
    OC_EXPECT_EQ_U64(ctx, oc_mach_intern_sym_cstr(&m, "main"), first_id);

    /* Build structured instructions directly (zero assembly text) */
    uint32_t s_main = oc_mach_intern_sym_cstr(&m, "main");
    uint32_t s_fall = oc_mach_intern_sym_cstr(&m, ".Lfall");
    oc_mach_emit_section(&m, false);
    oc_mach_emit_globl(&m, s_main);
    oc_mach_emit_label(&m, s_main);
    oc_mach_emit2(&m, OC_M_MOV, oc_mop_r64(OC_REG_RAX), oc_mop_r64(OC_REG_RAX)); /* removed */
    oc_mach_emit2(&m, OC_M_MOV, oc_mop_mem(8u, OC_REG_RBP, -8), oc_mop_r64(OC_REG_RCX));
    oc_mach_emit2(&m, OC_M_MOV, oc_mop_r64(OC_REG_RCX), oc_mop_mem(8u, OC_REG_RBP, -8)); /* removed */
    oc_mach_emit1(&m, OC_M_JMP, oc_mop_sym(s_fall)); /* removed fallthrough */
    oc_mach_emit_label(&m, s_fall);
    oc_mach_emit2(&m, OC_M_MOV, oc_mop_r64(OC_REG_RAX), oc_mop_imm(0)); /* -> xor eax, eax */
    oc_mach_emit0(&m, OC_M_RET);

    size_t edits = oc_x64_peephole_optimize_mach(&m);
    OC_EXPECT_EQ_U64(ctx, edits, 4u);

    /* Direct COFF & ELF64 object emission from OcMachModule without text round-trip */
    OcDiagEngine diag;
    oc_diag_init(&diag);

    const char *coff_path = "oc_mach_direct.obj";
    OC_EXPECT(ctx, oc_x64_emit_object(&m, OC_TARGET_WIN64, coff_path, &diag));
    {
        FILE *fp = fopen(coff_path, "rb");
        OC_EXPECT(ctx, fp != NULL);
        uint8_t hdr[2] = { 0 };
        size_t nr = fread(hdr, 1u, 2u, fp);
        fclose(fp);
        OC_EXPECT_EQ_U64(ctx, nr, 2u);
        OC_EXPECT_EQ_U64(ctx, hdr[0], 0x64u);
        OC_EXPECT_EQ_U64(ctx, hdr[1], 0x86u);
    }
    remove(coff_path);

    const char *elf_path = "oc_mach_direct.o";
    OC_EXPECT(ctx, oc_x64_emit_object(&m, OC_TARGET_SYSV, elf_path, &diag));
    {
        FILE *fp = fopen(elf_path, "rb");
        OC_EXPECT(ctx, fp != NULL);
        uint8_t hdr[4] = { 0 };
        size_t nr = fread(hdr, 1u, 4u, fp);
        fclose(fp);
        OC_EXPECT_EQ_U64(ctx, nr, 4u);
        OC_EXPECT_EQ_U64(ctx, hdr[0], 0x7Fu);
        OC_EXPECT_EQ_U64(ctx, hdr[1], (uint64_t)'E');
        OC_EXPECT_EQ_U64(ctx, hdr[2], (uint64_t)'L');
        OC_EXPECT_EQ_U64(ctx, hdr[3], (uint64_t)'F');
    }
    remove(elf_path);

    OC_EXPECT(ctx, !oc_diag_has_errors(&diag));
    oc_diag_destroy(&diag);
    oc_mach_module_destroy(&m);
}

void oc_register_backend_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "backend/peephole_rules", test_backend_peephole_rules);
    oc_run_test(ctx, "backend/mach_ir_direct_pipeline", test_backend_mach_ir_direct_pipeline);
    oc_run_test(ctx, "backend/win64_vs_sysv_abi", test_backend_win64_vs_sysv_abi);
    oc_run_test(ctx, "backend/e2e_arithmetic_and_exit", test_backend_e2e_arithmetic_and_exit);
    oc_run_test(ctx, "backend/e2e_stdout_ffi", test_backend_e2e_stdout_ffi);
    oc_run_test(ctx, "backend/e2e_spec_complete_program", test_backend_e2e_spec_complete_program);
    oc_run_test(ctx, "backend/e2e_recursion_many_args_and_swap", test_backend_e2e_recursion_many_args_and_swap);
    oc_run_test(ctx, "backend/e2e_enums_errors_optionals_floats", test_backend_e2e_enums_errors_optionals_floats);
    oc_run_test(ctx, "backend/e2e_runtime_panics", test_backend_e2e_runtime_panics);
    oc_run_test(ctx, "backend/e2e_narrow_ints_and_wide_calls", test_backend_e2e_narrow_ints_and_wide_calls);
}
