#include "backend/driver.h"
#include "backend/target.h"
#include "backend/x64_codegen.h"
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

static bool build_and_run_e2e(const char *name, const char *code, OcOptLevel opt,
                              int *out_exit_code, OcStrBuf *out_stdout) {
    OcDiagEngine diag;
    oc_diag_init(&diag);

    OcStrBuf asm_buf;
    oc_strbuf_init(&asm_buf);
    OcTargetKind host = oc_target_host_default();
    const OcTargetInfo *tinfo = oc_target_info(host);

    if (!compile_code_to_asm(code, opt, host, &asm_buf, NULL, &diag)) {
        oc_diag_print_all(&diag, stderr);
        oc_strbuf_free(&asm_buf);
        oc_diag_destroy(&diag);
        return false;
    }

    OcStrBuf exe_path, out_file, cmd;
    oc_strbuf_init(&exe_path);
    oc_strbuf_init(&out_file);
    oc_strbuf_init(&cmd);

    oc_strbuf_push_fmt(&exe_path, "oc_e2e_%s_O%d%s", name, (int)opt, tinfo->exe_ext);
    oc_strbuf_push_fmt(&out_file, "oc_e2e_%s_O%d.stdout.txt", name, (int)opt);

    bool ok = oc_backend_assemble_and_link(oc_strbuf_as_str(&asm_buf), host,
                                           oc_strbuf_cstr(&exe_path), false, &diag);
    if (!ok) {
        oc_diag_print_all(&diag, stderr);
        goto cleanup;
    }

#if defined(_WIN32)
    oc_strbuf_push_fmt(&cmd, ".\\%s > \"%s\"", oc_strbuf_cstr(&exe_path), oc_strbuf_cstr(&out_file));
#else
    oc_strbuf_push_fmt(&cmd, "./%s > \"%s\"", oc_strbuf_cstr(&exe_path), oc_strbuf_cstr(&out_file));
#endif

    int raw = system(oc_strbuf_cstr(&cmd));
    if (out_exit_code != NULL) {
        *out_exit_code = decode_exit_code(raw);
    }

    if (out_stdout != NULL) {
        FILE *fp = fopen(oc_strbuf_cstr(&out_file), "rb");
        if (fp != NULL) {
            char buf[256];
            size_t nread = 0;
            while ((nread = fread(buf, 1u, sizeof(buf), fp)) > 0) {
                oc_strbuf_push_str(out_stdout, oc_str_from_parts(buf, nread));
            }
            fclose(fp);
        }
    }

cleanup:
    remove(oc_strbuf_cstr(&exe_path));
    remove(oc_strbuf_cstr(&out_file));
    oc_strbuf_free(&exe_path);
    oc_strbuf_free(&out_file);
    oc_strbuf_free(&cmd);
    oc_strbuf_free(&asm_buf);
    oc_diag_destroy(&diag);
    return ok;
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
    OC_EXPECT(ctx, compile_code_to_asm(code, OC_OPT_O2, OC_TARGET_WIN64, &win_asm, &win_stats, &diag));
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
    OC_EXPECT(ctx, compile_code_to_asm(code, OC_OPT_O2, OC_TARGET_SYSV, &sysv_asm, &sysv_stats, &diag));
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

    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1, OC_OPT_O2 };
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
    OC_EXPECT(ctx, build_and_run_e2e("stdout", code, OC_OPT_O2, &exit_code, &stdout_buf));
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

    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1, OC_OPT_O2 };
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
    OC_EXPECT(ctx, build_and_run_e2e("rec_args", code, OC_OPT_O2, &exit_code, NULL));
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
        "fn main() -> i32 {\n"
        "    let a = safe_div(84, 2) catch 0\n"
        "    let b = safe_div(10, 0) catch 5\n"
        "    let c = maybe_num(false) orelse 3\n"
        "    let d = eval(Expr.Lit(7))\n"
        "    let f: f64 = 2.5 + 1.5\n"
        "    let fi: i32 = f as i32\n"
        "    if a == 42 and b == 5 and c == 3 and d == 7 and fi == 4 {\n"
        "        return 0\n"
        "    }\n"
        "    return 1\n"
        "}\n";

    int exit_code = -1;
    OC_EXPECT(ctx, build_and_run_e2e("features", code, OC_OPT_O2, &exit_code, NULL));
    OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);
}

void oc_register_backend_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "backend/win64_vs_sysv_abi", test_backend_win64_vs_sysv_abi);
    oc_run_test(ctx, "backend/e2e_arithmetic_and_exit", test_backend_e2e_arithmetic_and_exit);
    oc_run_test(ctx, "backend/e2e_stdout_ffi", test_backend_e2e_stdout_ffi);
    oc_run_test(ctx, "backend/e2e_spec_complete_program", test_backend_e2e_spec_complete_program);
    oc_run_test(ctx, "backend/e2e_recursion_many_args_and_swap", test_backend_e2e_recursion_many_args_and_swap);
    oc_run_test(ctx, "backend/e2e_enums_errors_optionals_floats", test_backend_e2e_enums_errors_optionals_floats);
}
