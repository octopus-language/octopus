#include "backend/driver.h"
#include "backend/target.h"
#include "backend/x64_codegen.h"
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
#include "tools/test_runner.h"
#include "test_harness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int decode_exit(int raw) {
#if defined(_WIN32)
    return raw;
#else
    return (raw >> 8) & 0xFF;
#endif
}

static bool compile_opt_e2e(const char *name, const char *code, OcOptLevel opt,
                            OcIrOptStats *out_ir_stats, OcCodegenStats *out_cg_stats,
                            OcStrBuf *out_asm, int *out_exit) {
    OcDiagEngine diag;
    oc_diag_init(&diag);

    OcSourceFile src;
    if (oc_source_from_memory("opt_test.oct", oc_str_from_cstr(code), &src) != OC_FILE_OK) {
        oc_diag_destroy(&diag);
        return false;
    }

    OcTokenList tokens;
    oc_token_list_init(&tokens);
    OcLexer lex;
    oc_lexer_init(&lex, &src, &diag);
    bool ok = oc_lexer_tokenize_all(&lex, &tokens);

    OcModule mod;
    memset(&mod, 0, sizeof(mod));
    if (ok) ok = oc_parse_module(&src, &tokens, &diag, &mod);

    OcSemaResult sema;
    memset(&sema, 0, sizeof(sema));
    bool ran_sema = false;
    if (ok) {
        ok = oc_sema_analyze(&mod, &diag, &sema);
        ran_sema = true;
    }

    OcIrModule ir;
    memset(&ir, 0, sizeof(ir));
    bool ran_ir = false;
    if (ok) {
        ok = oc_ir_lower_module(&mod, &sema, &diag, &ir);
        ran_ir = true;
    }
    if (ok) {
        ok = oc_ir_optimize_module(&ir, opt, out_ir_stats, &diag);
    }

    OcTargetKind host = oc_target_host_default();
    const OcTargetInfo *tinfo = oc_target_info(host);
    OcStrBuf local_asm;
    oc_strbuf_init(&local_asm);
    OcStrBuf *asm_dst = out_asm != NULL ? out_asm : &local_asm;

    if (ok) {
        ok = oc_x64_emit_module(&ir, host, asm_dst, out_cg_stats, &diag);
    }

    if (ok && out_exit != NULL) {
        OcStrBuf exe_path, cmd;
        oc_strbuf_init(&exe_path);
        oc_strbuf_init(&cmd);
        oc_strbuf_push_fmt(&exe_path, "oc_opt_%s_O%d%s", name, (int)opt, tinfo->exe_ext);
        ok = oc_backend_assemble_and_link(oc_strbuf_as_str(asm_dst), host,
                                          oc_strbuf_cstr(&exe_path), false, &diag);
        if (ok) {
#if defined(_WIN32)
            oc_strbuf_push_fmt(&cmd, ".\\%s", oc_strbuf_cstr(&exe_path));
#else
            oc_strbuf_push_fmt(&cmd, "./%s", oc_strbuf_cstr(&exe_path));
#endif
            *out_exit = decode_exit(system(oc_strbuf_cstr(&cmd)));
        }
        remove(oc_strbuf_cstr(&exe_path));
        oc_strbuf_free(&exe_path);
        oc_strbuf_free(&cmd);
    }

    if (!ok) {
        oc_diag_print_all(&diag, stderr);
    }

    oc_strbuf_free(&local_asm);
    if (ran_ir) oc_ir_module_destroy(&ir);
    if (ran_sema) oc_sema_result_destroy(&sema);
    oc_module_destroy(&mod);
    oc_token_list_free(&tokens);
    oc_source_free(&src);
    oc_diag_destroy(&diag);
    return ok;
}

static void test_opt_regalloc_div_peephole_e2e(OcTestCtx *ctx) {
    const char *code =
        "fn check_divs(x: i32, ux: u32) -> i32 {\n"
        "    let a = x / 10\n"
        "    let b = x % 10\n"
        "    let c = x / 4\n"
        "    let d = x % 4\n"
        "    let e = (ux / 3) as i32\n"
        "    let f = (ux % 3) as i32\n"
        "    let g = (ux / 8) as i32\n"
        "    let h = (ux % 8) as i32\n"
        "    return a + b + c + d + e + f + g + h\n"
        "}\n"
        "fn vec_add_i32(dst: []mut i32, a: []i32, b: []i32) {\n"
        "    if a.len < dst.len or b.len < dst.len { return }\n"
        "    let n: usize = dst.len\n"
        "    unsafe {\n"
        "        let dp = dst.ptr\n"
        "        let ap = a.ptr\n"
        "        let bp = b.ptr\n"
        "        for i in 0..n {\n"
        "            dp[i] = ap[i] + bp[i]\n"
        "        }\n"
        "    }\n"
        "}\n"
        "fn vec_add_f32(dst: []mut f32, a: []f32, b: []f32) {\n"
        "    if a.len < dst.len or b.len < dst.len { return }\n"
        "    let n: usize = dst.len\n"
        "    unsafe {\n"
        "        let dp = dst.ptr\n"
        "        let ap = a.ptr\n"
        "        let bp = b.ptr\n"
        "        for i in 0..n {\n"
        "            dp[i] = ap[i] + bp[i]\n"
        "        }\n"
        "    }\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    // x=-123: a=-12, b=-3, c=-30, d=-3\n"
        "    // ux=100: e=33, f=1, g=12, h=4 -> total = -48 + 50 = 2\n"
        "    if check_divs(-123, 100) != 2 { return 1 }\n"
        "    // x=-10: a=-1, b=0, c=-2, d=-2; ux=9: e=3, f=0, g=1, h=1 -> total = 0\n"
        "    if check_divs(-10, 9) != 0 { return 2 }\n"
        "\n"
        "    var ai: [11]i32 = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11]\n"
        "    var bi: [11]i32 = [10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110]\n"
        "    var ci: [11]i32 = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]\n"
        "    vec_add_i32(ci, ai, bi)\n"
        "    if ci[0] != 11 or ci[7] != 88 or ci[10] != 121 { return 3 }\n"
        "\n"
        "    var af: [9]f32 = [1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0]\n"
        "    var bf: [9]f32 = [0.5, 0.5, 0.5, 0.5, 0.5, 0.5, 0.5, 0.5, 0.5]\n"
        "    var cf: [9]f32 = [0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0]\n"
        "    vec_add_f32(cf, af, bf)\n"
        "    if cf[0] < 1.4 or cf[0] > 1.6 { return 4 }\n"
        "    if cf[8] < 9.4 or cf[8] > 9.6 { return 5 }\n"
        "    return 0\n"
        "}\n";

    OcIrOptStats istats = { 0 };
    OcCodegenStats cstats = { 0 };
    OcStrBuf asm_buf;
    oc_strbuf_init(&asm_buf);
    int exit_code = -1;

    OC_EXPECT(ctx, compile_opt_e2e("div_peep", code, OC_OPT_O1, &istats, &cstats, &asm_buf, &exit_code));
    OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);
    OC_EXPECT(ctx, cstats.copies_coalesced > 0u);
    OC_EXPECT(ctx, cstats.div_strength_reduced >= 6u);
    oc_strbuf_free(&asm_buf);
}

static void test_direct_coff_elf_and_debug_info(OcTestCtx *ctx) {
    const char *code =
        "fn add(a: i32, b: i32) -> i32 {\n"
        "    return a + b\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let s = \"debug\"\n"
        "    return add(s.len as i32, -5)\n"
        "}\n";

    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcSourceFile src;
    OC_EXPECT(ctx, oc_source_from_memory("dbg.oct", oc_str_from_cstr(code), &src) == OC_FILE_OK);
    OcTokenList tokens;
    oc_token_list_init(&tokens);
    OcLexer lex;
    oc_lexer_init(&lex, &src, &diag);
    OC_EXPECT(ctx, oc_lexer_tokenize_all(&lex, &tokens));
    OcModule mod;
    OC_EXPECT(ctx, oc_parse_module(&src, &tokens, &diag, &mod));
    OcSemaResult sema;
    OC_EXPECT(ctx, oc_sema_analyze(&mod, &diag, &sema));
    OcIrModule ir;
    OC_EXPECT(ctx, oc_ir_lower_module(&mod, &sema, &diag, &ir));

    OcCodegenOptions dbg_opts = { .emit_debug_info = true, .disable_peephole = false };

    /* Win64 COFF (.obj) + debug directives */
    OcStrBuf win_asm;
    oc_strbuf_init(&win_asm);
    OC_EXPECT(ctx, oc_x64_emit_module_ex(&ir, OC_TARGET_WIN64, &dbg_opts, &win_asm, NULL, &diag));
    OC_EXPECT(ctx, strstr(oc_strbuf_cstr(&win_asm), ".file 1 \"dbg.oct\"") != NULL);
    OC_EXPECT(ctx, strstr(oc_strbuf_cstr(&win_asm), ".loc 1 ") != NULL);

    const char *coff_path = "oc_test_direct.obj";
    OC_EXPECT(ctx, oc_x64_assemble_to_object(oc_strbuf_as_str(&win_asm), OC_TARGET_WIN64, coff_path, &diag));
    {
        FILE *fp = fopen(coff_path, "rb");
        OC_EXPECT(ctx, fp != NULL);
        uint8_t hdr[4] = { 0 };
        size_t nr = fread(hdr, 1u, 4u, fp);
        fclose(fp);
        OC_EXPECT_EQ_U64(ctx, nr, 4u);
        /* COFF IMAGE_FILE_MACHINE_AMD64 = 0x8664 little-endian */
        OC_EXPECT_EQ_U64(ctx, hdr[0], 0x64u);
        OC_EXPECT_EQ_U64(ctx, hdr[1], 0x86u);
    }
    remove(coff_path);
    oc_strbuf_free(&win_asm);

    /* SysV ELF64 (.o) */
    OcStrBuf sysv_asm;
    oc_strbuf_init(&sysv_asm);
    OC_EXPECT(ctx, oc_x64_emit_module_ex(&ir, OC_TARGET_SYSV, &dbg_opts, &sysv_asm, NULL, &diag));
    const char *elf_path = "oc_test_direct.o";
    OC_EXPECT(ctx, oc_x64_assemble_to_object(oc_strbuf_as_str(&sysv_asm), OC_TARGET_SYSV, elf_path, &diag));
    {
        FILE *fp = fopen(elf_path, "rb");
        OC_EXPECT(ctx, fp != NULL);
        uint8_t hdr[20] = { 0 };
        size_t nr = fread(hdr, 1u, 20u, fp);
        fclose(fp);
        OC_EXPECT_EQ_U64(ctx, nr, 20u);
        OC_EXPECT_EQ_U64(ctx, hdr[0], 0x7Fu);
        OC_EXPECT_EQ_U64(ctx, hdr[1], (uint64_t)'E');
        OC_EXPECT_EQ_U64(ctx, hdr[2], (uint64_t)'L');
        OC_EXPECT_EQ_U64(ctx, hdr[3], (uint64_t)'F');
        OC_EXPECT_EQ_U64(ctx, hdr[4], 2u);  /* ELFCLASS64 */
        OC_EXPECT_EQ_U64(ctx, hdr[18], 62u); /* EM_X86_64 */
    }
    remove(elf_path);
    oc_strbuf_free(&sysv_asm);

    oc_ir_module_destroy(&ir);
    oc_sema_result_destroy(&sema);
    oc_module_destroy(&mod);
    oc_token_list_free(&tokens);
    oc_source_free(&src);
    oc_diag_destroy(&diag);
}

/* Runs the front end on `code` and checks that it fails with an error matching `err_needle`
 * at `err_line` (if > 0) and a note matching `note_needle` at `note_line` (if > 0). */
static bool sema_rejects_with_note(const char *code, const char *err_needle, uint32_t err_line,
                                   const char *note_needle, uint32_t note_line) {
    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcSourceFile src;
    if (oc_source_from_memory("bad_ct.oct", oc_str_from_cstr(code), &src) != OC_FILE_OK) {
        oc_diag_destroy(&diag);
        return false;
    }
    OcTokenList tokens;
    oc_token_list_init(&tokens);
    OcLexer lex;
    oc_lexer_init(&lex, &src, &diag);
    bool ok = oc_lexer_tokenize_all(&lex, &tokens);
    OcModule mod;
    memset(&mod, 0, sizeof(mod));
    if (ok) ok = oc_parse_module(&src, &tokens, &diag, &mod);
    OcSemaResult sema;
    memset(&sema, 0, sizeof(sema));
    bool ran_sema = false;
    if (ok) {
        ok = oc_sema_analyze(&mod, &diag, &sema);
        ran_sema = true;
    }
    bool saw_err = false;
    bool saw_note = (note_needle == NULL);
    for (size_t i = 0; i < diag.count; i++) {
        const OcDiag *d = &diag.items[i];
        uint32_t line = (d->source != NULL) ? oc_source_line_col(d->source, d->span.start).line : 0u;
        if (d->severity == OC_DIAG_ERROR && strstr(d->message, err_needle) != NULL &&
            (err_line == 0u || line == err_line)) {
            saw_err = true;
        }
        if (note_needle != NULL && d->severity == OC_DIAG_NOTE &&
            strstr(d->message, note_needle) != NULL &&
            (note_line == 0u || line == note_line)) {
            saw_note = true;
        }
    }
    if (ran_sema) oc_sema_result_destroy(&sema);
    oc_module_destroy(&mod);
    oc_token_list_free(&tokens);
    oc_source_free(&src);
    oc_diag_destroy(&diag);
    return !ok && saw_err && saw_note;
}

/* Runs the front end on `code` and checks that it fails with a diagnostic containing `needle`. */
static bool sema_rejects_with(const char *code, const char *needle) {
    return sema_rejects_with_note(code, needle, 0u, NULL, 0u);
}

static void test_comptime_eval_if_assert_e2e(OcTestCtx *ctx) {
    const char *code =
        "fn fact(n: i64) -> i64 {\n"
        "    if n <= 1 { return 1 }\n"
        "    return n * fact(n - 1)\n"
        "}\n"
        "fn sum_to(n: i64) -> i64 {\n"
        "    var acc: i64 = 0\n"
        "    for i in 1..=n {\n"
        "        acc += i\n"
        "    }\n"
        "    return acc\n"
        "}\n"
        "const FACT6: i64 = comptime fact(6)\n"
        "const SUM10: i64 = comptime sum_to(10)\n"
        "fn main() -> i32 {\n"
        "    comptime assert(FACT6 == 720, \"6! must be 720\")\n"
        "    comptime assert(SUM10 == 55)\n"
        "    var chosen: i64 = 0\n"
        "    comptime if sizeof(i64) == 8 {\n"
        "        chosen = comptime (FACT6 + SUM10)\n"
        "    } else {\n"
        "        chosen = -1\n"
        "    }\n"
        "    if chosen == 775 { return 0 }\n"
        "    return 1\n"
        "}\n";

    int exit_o0 = -1, exit_o1 = -1;
    OC_EXPECT(ctx, compile_opt_e2e("comptime", code, OC_OPT_O0, NULL, NULL, NULL, &exit_o0));
    OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_o0, 0u);
    OC_EXPECT(ctx, compile_opt_e2e("comptime", code, OC_OPT_O1, NULL, NULL, NULL, &exit_o1));
    OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_o1, 0u);

    /* Negative test: failing comptime assert must produce a compile-time error */
    OC_EXPECT(ctx, sema_rejects_with("fn main() -> i32 {\n"
                                     "    comptime assert(2 + 2 == 5, \"math broken\")\n"
                                     "    return 0\n"
                                     "}\n",
                                     "math broken"));

    /* Comptime arithmetic has the same checked semantics as run time, and callee errors
     * attach a call-site note pointing back to the comptime invocation. */
    OC_EXPECT(ctx, sema_rejects_with_note("fn fact(n: i64) -> i64 {\n"
                                          "    if n <= 1 { return 1 }\n"
                                          "    return n * fact(n - 1)\n"
                                          "}\n"
                                          "const BIG: i64 = comptime fact(25)\n"
                                          "fn main() -> i32 { return (BIG % 7) as i32 }\n",
                                          "integer overflow", 3u,
                                          "in comptime call to 'fact'", 5u));
    OC_EXPECT(ctx, sema_rejects_with_note("fn sh(n: i32) -> i32 { return 1 << n }\n"
                                          "const S: i32 = comptime sh(32)\n"
                                          "fn main() -> i32 { return S }\n",
                                          "shift amount out of range", 1u,
                                          "in comptime call to 'sh'", 2u));
    OC_EXPECT(ctx, sema_rejects_with_note("fn d(a: i32, b: i32) -> i32 { return a / b }\n"
                                          "const Q: i32 = comptime d(-2147483647 - 1, -1)\n"
                                          "fn main() -> i32 { return Q }\n",
                                          "integer overflow", 1u,
                                          "in comptime call to 'd'", 2u));
}

static void test_tools_test_runner(OcTestCtx *ctx) {
    /* `oc test` runner on a temporary .oct test file */
    const char *test_src =
        "fn fact(n: i64) -> i64 {\n"
        "    if n <= 1 { return 1 }\n"
        "    return n * fact(n - 1)\n"
        "}\n"
        "@test\n"
        "fn check_fact() -> bool {\n"
        "    return comptime fact(5) == 120\n"
        "}\n"
        "fn test_arith() -> i32 {\n"
        "    if 21 + 21 == 42 { return 0 }\n"
        "    return 1\n"
        "}\n";
    const char *tpath = "oc_tool_runner_sample.oct";
    FILE *fp = fopen(tpath, "wb");
    OC_EXPECT(ctx, fp != NULL);
    fwrite(test_src, 1u, strlen(test_src), fp);
    fclose(fp);

    char arg0[] = "-O1";
    char arg1[] = "oc_tool_runner_sample.oct";
    char *argv_test[2] = { arg0, arg1 };
    int rc = oc_cmd_test(2, argv_test);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)rc, 0u);
    remove(tpath);

    /* A panicking test must be reported as a failure without stopping subsequent tests. */
    const char *panic_src =
        "extern \"C\" fn fopen(path: [*]u8, mode: [*]u8) -> ?*u8\n"
        "extern \"C\" fn fclose(fp: *u8) -> i32\n"
        "fn add_ovf(a: i32, b: i32) -> i32 { return a + b }\n"
        "fn test_before_panic() -> bool { return true }\n"
        "fn test_panics() -> i32 { return add_ovf(2147483647, 1) }\n"
        "fn test_normal_fail() -> bool { return false }\n"
        "fn test_after_panic() -> bool {\n"
        "    let p = \"oc_after_panic_ran.txt\"\n"
        "    let m = \"wb\"\n"
        "    unsafe {\n"
        "        if let fp = fopen(p.ptr, m.ptr) {\n"
        "            let _ = fclose(fp)\n"
        "            return true\n"
        "        }\n"
        "    }\n"
        "    return false\n"
        "}\n";
    const char *ppath = "oc_tool_runner_panic.oct";
    const char *marker = "oc_after_panic_ran.txt";
    char oarg0[] = "-O0";
    char oarg1[] = "-O1";
    char *opt_flags[2] = { oarg0, oarg1 };
    for (size_t i = 0; i < 2u; i++) {
        remove(marker);
        FILE *pfp = fopen(ppath, "wb");
        OC_EXPECT(ctx, pfp != NULL);
        fwrite(panic_src, 1u, strlen(panic_src), pfp);
        fclose(pfp);

        char parg[] = "oc_tool_runner_panic.oct";
        char *argv_p[2] = { opt_flags[i], parg };
        int prc = oc_cmd_test(2, argv_p);
        OC_EXPECT_EQ_U64(ctx, (uint64_t)prc, 1u);

        FILE *mfp = fopen(marker, "rb");
        OC_EXPECT(ctx, mfp != NULL);
        if (mfp != NULL) fclose(mfp);
        remove(marker);
        remove(ppath);
    }
}

void oc_register_opt_tooling_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "opt.regalloc_div_peephole_e2e", test_opt_regalloc_div_peephole_e2e);
    oc_run_test(ctx, "backend.direct_coff_elf_and_debug_info", test_direct_coff_elf_and_debug_info);
    oc_run_test(ctx, "comptime.eval_if_assert_e2e", test_comptime_eval_if_assert_e2e);
    oc_run_test(ctx, "tools.test_runner", test_tools_test_runner);
}
