#include "backend/driver.h"
#include "backend/target.h"
#include "backend/x64_codegen.h"
#include "backend/x64_obj.h"
#include "common/diag.h"
#include "common/fs.h"
#include "common/str.h"
#include "frontend/ast.h"
#include "frontend/loader.h"
#include "ir/ir.h"
#include "ir/ir_lower.h"
#include "ir/ir_opt.h"
#include "sema/sema.h"
#include "test_harness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Systems essentials: globals and static data, program entry, C interop, tuples, intrinsics,
 * function literals, and program-wide error codes. */

static bool write_temp_file(const char *path, const char *content) {
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) return false;
    size_t n = strlen(content);
    bool ok = (fwrite(content, 1u, n, fp) == n);
    fclose(fp);
    return ok;
}

static void read_file_into(const char *path, OcStrBuf *out) {
    oc_strbuf_clear(out);
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) return;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1u, sizeof(buf), fp)) > 0u) {
        /* Text-mode stdout on Windows writes "\r\n": compare with plain newlines */
        for (size_t i = 0; i < n; i++) {
            if (buf[i] != '\r') oc_strbuf_push_char(out, buf[i]);
        }
    }
    fclose(fp);
}

typedef struct {
    const char *args;        /* command-line arguments for the program, or NULL */
    bool via_text;           /* link through the formatted assembly text instead of machine IR */
    int exit_code;
    OcStrBuf out;            /* captured stdout */
    OcStrBuf err;            /* captured stderr */
} SysRun;

/* Compiles `code` (repository root and working directory on the import path), links it,
 * runs it with `run->args`, and captures its exit code and output. */
static bool sys_build_and_run(const char *name, const char *code, OcOptLevel opt, SysRun *run) {
    OcStrBuf path, exe_path, cmd, out_path, err_path;
    oc_strbuf_init(&path);
    oc_strbuf_init(&exe_path);
    oc_strbuf_init(&cmd);
    oc_strbuf_init(&out_path);
    oc_strbuf_init(&err_path);
    oc_strbuf_push_fmt(&path, "oc_sys_%s.oct", name);
    if (!write_temp_file(oc_strbuf_cstr(&path), code)) {
        oc_strbuf_free(&path);
        return false;
    }

    const char *spaths[2] = { OC_SOURCE_DIR, "." };
    OcLoadOptions lopts = { .search_paths = spaths, .search_path_count = 2u };
    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcProgram prog;
    OcSemaResult sema;
    OcIrModule ir;
    memset(&prog, 0, sizeof(prog));
    memset(&sema, 0, sizeof(sema));
    memset(&ir, 0, sizeof(ir));

    bool ok = oc_program_load(oc_strbuf_cstr(&path), &lopts, &diag, &prog);
    bool ran_sema = false, ran_ir = false;
    if (ok && !oc_diag_has_errors(&diag)) {
        ok = oc_sema_analyze_program(&prog, &diag, &sema);
        ran_sema = true;
    }
    if (ok && !oc_diag_has_errors(&diag)) {
        ok = oc_ir_lower_program(&prog, &sema, &diag, &ir);
        ran_ir = true;
    }
    if (ok && !oc_diag_has_errors(&diag)) {
        ok = oc_ir_optimize_module(&ir, opt, NULL, &diag);
    }
    OcTargetKind host = oc_target_host_default();
    const OcTargetInfo *tinfo = oc_target_info(host);
    oc_strbuf_push_fmt(&exe_path, "oc_sys_%s_O%d%s", name, (int)opt, tinfo->exe_ext);
    if (ok && !oc_diag_has_errors(&diag)) {
        OcLinkOptions link = { .libs = (const char *const *)ir.link_libs, .lib_count = ir.link_lib_count };
        if (run->via_text) {
            OcStrBuf asm_buf;
            oc_strbuf_init(&asm_buf);
            ok = oc_x64_emit_module(&ir, host, &asm_buf, NULL, &diag) &&
                 oc_backend_assemble_and_link_ex(oc_strbuf_as_str(&asm_buf), host,
                                                 oc_strbuf_cstr(&exe_path), false, &link, &diag);
            oc_strbuf_free(&asm_buf);
        } else {
            OcMachModule mach;
            ok = oc_x64_codegen_module(&ir, host, NULL, &mach, NULL, &diag) &&
                 oc_backend_emit_and_link_ex(&mach, host, oc_strbuf_cstr(&exe_path), false, &link, &diag);
            oc_mach_module_destroy(&mach);
        }
    }
    if (!ok || oc_diag_has_errors(&diag)) {
        oc_diag_print_all(&diag, stderr);
        ok = false;
    } else {
        oc_strbuf_push_fmt(&out_path, "oc_sys_%s.out", name);
        oc_strbuf_push_fmt(&err_path, "oc_sys_%s.err", name);
#if defined(_WIN32)
        oc_strbuf_push_fmt(&cmd, ".\\%s %s > %s 2> %s", oc_strbuf_cstr(&exe_path),
                           run->args != NULL ? run->args : "", oc_strbuf_cstr(&out_path),
                           oc_strbuf_cstr(&err_path));
        run->exit_code = system(oc_strbuf_cstr(&cmd));
#else
        oc_strbuf_push_fmt(&cmd, "./%s %s > %s 2> %s", oc_strbuf_cstr(&exe_path),
                           run->args != NULL ? run->args : "", oc_strbuf_cstr(&out_path),
                           oc_strbuf_cstr(&err_path));
        int raw = system(oc_strbuf_cstr(&cmd));
        run->exit_code = (raw >> 8) & 0xFF;
#endif
        read_file_into(oc_strbuf_cstr(&out_path), &run->out);
        read_file_into(oc_strbuf_cstr(&err_path), &run->err);
        remove(oc_strbuf_cstr(&out_path));
        remove(oc_strbuf_cstr(&err_path));
        remove(oc_strbuf_cstr(&exe_path));
    }

    remove(oc_strbuf_cstr(&path));
    oc_strbuf_free(&cmd);
    oc_strbuf_free(&exe_path);
    oc_strbuf_free(&out_path);
    oc_strbuf_free(&err_path);
    oc_strbuf_free(&path);
    if (ran_ir) oc_ir_module_destroy(&ir);
    if (ran_sema) oc_sema_result_destroy(&sema);
    if (prog.module_count > 0) oc_program_destroy(&prog);
    oc_diag_destroy(&diag);
    return ok;
}

/* Runs `code` at -O0 (through assembly text) and -O1 (through machine IR) with `args`, and
 * checks the exit code and, when `want_out` is given, the exact stdout. */
static bool run_expect_args(OcTestCtx *ctx, const char *name, const char *code, const char *args,
                            int want_exit, const char *want_out) {
    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        SysRun run;
        memset(&run, 0, sizeof(run));
        oc_strbuf_init(&run.out);
        oc_strbuf_init(&run.err);
        run.args = args;
        run.via_text = (i == 0u);
        bool ok = sys_build_and_run(name, code, levels[i], &run);
        if (ok && run.exit_code != want_exit) {
            fprintf(stderr, "  [%s] '%s' at -O%d exited with %d (want %d)\n  stdout: %s\n  stderr: %s\n",
                    ctx->current_test, name, (int)levels[i], run.exit_code, want_exit,
                    oc_strbuf_cstr(&run.out), oc_strbuf_cstr(&run.err));
            ok = false;
        }
        if (ok && want_out != NULL && strcmp(oc_strbuf_cstr(&run.out), want_out) != 0) {
            fprintf(stderr, "  [%s] '%s' at -O%d printed:\n%s\n  want:\n%s\n", ctx->current_test, name,
                    (int)levels[i], oc_strbuf_cstr(&run.out), want_out);
            ok = false;
        }
        oc_strbuf_free(&run.out);
        oc_strbuf_free(&run.err);
        if (!ok) return false;
    }
    return true;
}

static bool run_expect(OcTestCtx *ctx, const char *name, const char *code, int want_exit,
                       const char *want_out) {
    return run_expect_args(ctx, name, code, NULL, want_exit, want_out);
}

/* Runs `code` and checks that it fails (exit code 101, the panic code) with `needle` on stderr */
static bool run_expect_panic(OcTestCtx *ctx, const char *name, const char *code, const char *needle) {
    SysRun run;
    memset(&run, 0, sizeof(run));
    oc_strbuf_init(&run.out);
    oc_strbuf_init(&run.err);
    bool ok = sys_build_and_run(name, code, OC_OPT_O0, &run);
    if (ok && (run.exit_code != 101 || strstr(oc_strbuf_cstr(&run.err), needle) == NULL)) {
        fprintf(stderr, "  [%s] '%s' exited %d with stderr:\n%s\n  want 101 and '%s'\n",
                ctx->current_test, name, run.exit_code, oc_strbuf_cstr(&run.err), needle);
        ok = false;
    }
    oc_strbuf_free(&run.out);
    oc_strbuf_free(&run.err);
    return ok;
}

/* True if compiling `code` fails with an error containing `needle` */
static bool expect_error(const char *code, const char *needle) {
    const char *path = "oc_sys_err_tmp.oct";
    if (!write_temp_file(path, code)) return false;
    const char *spaths[2] = { OC_SOURCE_DIR, "." };
    OcLoadOptions lopts = { .search_paths = spaths, .search_path_count = 2u };
    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcProgram prog;
    OcSemaResult sema;
    OcIrModule ir;
    memset(&prog, 0, sizeof(prog));
    memset(&sema, 0, sizeof(sema));
    memset(&ir, 0, sizeof(ir));
    bool loaded = oc_program_load(path, &lopts, &diag, &prog);
    bool ran_sema = false, ran_ir = false;
    if (loaded && !oc_diag_has_errors(&diag)) {
        oc_sema_analyze_program(&prog, &diag, &sema);
        ran_sema = true;
        if (!oc_diag_has_errors(&diag)) {
            oc_ir_lower_program(&prog, &sema, &diag, &ir);
            ran_ir = true;
        }
    }
    bool found = false;
    for (size_t i = 0; i < diag.count; i++) {
        if (diag.items[i].severity == OC_DIAG_ERROR && strstr(diag.items[i].message, needle) != NULL) {
            found = true;
        }
    }
    if (!found) {
        fprintf(stderr, "    expected error containing '%s'; got:\n", needle);
        oc_diag_print_all(&diag, stderr);
    }
    if (ran_ir) oc_ir_module_destroy(&ir);
    if (ran_sema) oc_sema_result_destroy(&sema);
    if (prog.module_count > 0) oc_program_destroy(&prog);
    oc_diag_destroy(&diag);
    remove(path);
    return found;
}

/* --- Globals & static data --- */

static void test_globals_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, run_expect(ctx, "globals",
        "struct P { x: i32, y: i32 = 7, name: str = \"pt\" }\n"
        "enum Sh { Circle(f64), Rect(i32, i32), None }\n"
        "error E { A, B }\n"
        "const PRIMES: [5]i32 = [2, 3, 5, 7, 11]\n"
        "const ORIGIN = P { x: 1 }\n"
        "const NAMES: []str = [\"zero\", \"one\", \"two\"]\n"
        "const PI: f64 = 3.25\n"
        "const HALF: f64 = PI / 2.0\n"
        "const SHAPES: [3]Sh = [Sh.Circle(1.5), Sh.Rect(2, 3), Sh.None]\n"
        "const OPT: ?i32 = 42\n"
        "const NOPE: ?i32 = null\n"
        "const ERRS: [2]i32 ! E = [5, E.B]\n"
        "const BIG: [1000]u8 = [0; 1000]\n"
        "const TBL: [2][3]u8 = [[1, 2, 3], [4, 5, PRIMES[1] as u8]]\n"
        "var counter: i32 = 10\n"
        "var zeros: [64]i64 = [0; 64]\n"
        "var cur: P = P { x: 3, y: 4 }\n"
        "var buf: [4]u8 = [1, 2, 3, 4]\n"
        "var flag = true\n"
        "fn add(a: i32, b: i32) -> i32 { return a + b }\n"
        "const OPS: [1]fn(i32, i32) -> i32 = [add]\n"
        "fn primes() -> []i32 { return PRIMES }\n"
        "struct W { s: []i32 }\n"
        "fn wrap() -> W { return W { s: PRIMES } }\n"
        "fn part() -> []i32 { let s: []i32 = PRIMES[1..3]; return s }\n"
        "fn names() -> []str { return NAMES }\n"
        "fn bump() { counter += 1 }\n"
        "fn main() -> i32 {\n"
        "    if PRIMES[4] != 11 { return 1 }\n"
        "    let ps = primes()\n"
        "    if ps.len != 5 or ps[2] != 5 { return 2 }\n"
        "    if wrap().s[3] != 7 or part()[1] != 5 or part().len != 2 { return 19 }\n"
        "    if ORIGIN.y != 7 or ORIGIN.x != 1 or ORIGIN.name.len != 2 { return 3 }\n"
        "    if names()[2].len != 3 or NAMES.len != 3 { return 5 }\n"
        "    if HALF != 1.625 { return 6 }\n"
        "    match SHAPES[1] { Sh.Rect(w, h) => { if w * h != 6 { return 7 } }, _ => { return 8 } }\n"
        "    if (OPT orelse 0) != 42 or NOPE != null { return 9 }\n"
        "    if (ERRS[1] catch 99) != 99 or (ERRS[0] catch 0) != 5 { return 10 }\n"
        "    bump()\n"
        "    bump()\n"
        "    if counter != 12 { return 11 }\n"
        "    zeros[63] = 5\n"
        "    if zeros[63] + zeros[0] != 5 { return 12 }\n"
        "    cur.y += 10\n"
        "    if cur.y != 14 { return 13 }\n"
        "    let p: []mut u8 = &mut buf\n"
        "    p[0] = 9\n"
        "    if buf[0] != 9 { return 14 }\n"
        "    if OPS[0](2, 3) != 5 { return 15 }\n"
        "    if BIG[999] != 0 or TBL[1][2] != 3 { return 16 }\n"
        "    let r = &PRIMES\n"
        "    if r.*[0] != 2 { return 17 }\n"
        "    flag = not flag\n"
        "    if flag { return 18 }\n"
        "    return 0\n"
        "}\n", 0, NULL));
}

static void test_globals_cross_module(OcTestCtx *ctx) {
    OC_EXPECT(ctx, write_temp_file("oc_sys_gmod.oct",
        "pub var hits: u64 = 0\n"
        "pub const WORDS: [3]str = [\"a\", \"bb\", \"ccc\"]\n"
        "pub fn hit() { hits += 1 }\n"));
    bool ok = run_expect(ctx, "globals_xmod",
        "import oc_sys_gmod\n"
        "fn main() -> i32 {\n"
        "    oc_sys_gmod.hit()\n"
        "    oc_sys_gmod.hits += 10\n"
        "    if oc_sys_gmod.hits != 11 { return 1 }\n"
        "    let w: []str = oc_sys_gmod.WORDS\n"
        "    if w[2].len != 3 { return 2 }\n"
        "    return 0\n"
        "}\n", 0, NULL);
    remove("oc_sys_gmod.oct");
    OC_EXPECT(ctx, ok);
}

static void test_globals_errors(OcTestCtx *ctx) {
    OC_EXPECT(ctx, expect_error(
        "const T: [2]i32 = [1, 2]\n"
        "fn main() { T[0] = 3 }\n", "cannot assign to"));
    OC_EXPECT(ctx, expect_error(
        "const T: [2]i32 = [1, 2]\n"
        "fn main() { T = [3, 4] }\n", "cannot assign to constant 'T'"));
    OC_EXPECT(ctx, expect_error(
        "fn f() -> i32 { return 3 }\n"
        "var g: i32 = f()\n"
        "fn main() {}\n", "initializer of global variable 'g' is not a compile-time constant"));
    OC_EXPECT(ctx, expect_error(
        "struct R { fd: i32, fn deinit(take self) {} }\n"
        "var r: R = R { fd: 1 }\n"
        "fn main() {}\n", "cannot have owning type"));
    OC_EXPECT(ctx, expect_error(
        "var a: i32 = 1\n"
        "var b: i32 = a\n"
        "fn main() {}\n", "not a compile-time constant"));
    OC_EXPECT(ctx, expect_error(
        "struct P { x: i32 }\n"
        "impl Eq for P { fn eq(self, o: *P) -> bool { return self.x == o.x } }\n"
        "const A = P { x: 1 }\n"
        "const B: bool = A == A\n"
        "fn main() {}\n", "not a compile-time constant"));
    OC_EXPECT(ctx, expect_error(
        "const T: [2]i32 = [1, 2]\n"
        "fn main() { let p = &mut T }\n", "immutable"));
}

/* Stores of aggregates and optionals into fields and array elements copy exactly their size */
static void test_layout_exact_stores(OcTestCtx *ctx) {
    OC_EXPECT(ctx, run_expect(ctx, "layout_stores",
        "struct S { a: ?i32, b: i32 }\n"
        "error MyErr { Bad }\n"
        "struct E { r: i32 ! MyErr, c: i32 }\n"
        "struct P { a: i32, b: i32, c: i32 }\n"
        "struct Q { x: [3]u8, y: u8 }\n"
        "enum Sh { Circle(i32), Rect(i32, i32) }\n"
        "struct H { s: Sh, z: i32 }\n"
        "fn mk() -> i32 ! MyErr { return MyErr.Bad }\n"
        "fn rd(p: *?i32) -> ?i32 { return p.* }\n"
        "fn main() -> i32 {\n"
        "    var s = S { a: null, b: 7 }\n"
        "    s.a = 5\n"
        "    s.b = 9\n"
        "    if rd(&s.a) != 5 { return 1 }\n"
        "    s.a = null\n"
        "    if rd(&s.a) != null or s.b != 9 { return 2 }\n"
        "    var e = E { r: 3, c: 11 }\n"
        "    e.r = mk()\n"
        "    if e.c != 11 { return 3 }\n"
        "    var arr: [3]P = [P { a: 1, b: 2, c: 3 }, P { a: 4, b: 5, c: 6 }, P { a: 7, b: 8, c: 9 }]\n"
        "    arr[0] = P { a: 10, b: 11, c: 12 }\n"
        "    if arr[1].a != 4 or arr[0].c != 12 { return 4 }\n"
        "    var q = Q { x: [1, 2, 3], y: 4 }\n"
        "    q.x = [5, 6, 7]\n"
        "    if q.y != 4 or q.x[2] != 7 { return 5 }\n"
        "    var h = H { s: Sh.Circle(1), z: 5 }\n"
        "    h.s = Sh.Rect(2, 3)\n"
        "    if h.z != 5 { return 6 }\n"
        "    return 0\n"
        "}\n", 0, NULL));
}

/* The SysV object puts address-holding constants in .data.rel.ro with absolute relocations */
static void test_static_data_objects(OcTestCtx *ctx) {
    const char *code =
        "const NAMES: []str = [\"a\", \"b\"]\n"
        "const NUMS: [3]i64 = [1, 2, 3]\n"
        "var count: i64 = 5\n"
        "var zeros: [32]u8 = [0; 32]\n"
        "fn main() -> i32 { count += NUMS[1]; zeros[0] = 1; return (NAMES[1].len + zeros[0] as usize) as i32 }\n";
    OC_EXPECT(ctx, write_temp_file("oc_sys_obj.oct", code));
    OcTargetKind targets[2] = { OC_TARGET_SYSV, OC_TARGET_WIN64 };
    for (size_t t = 0; t < 2u; t++) {
        const char *spaths[2] = { OC_SOURCE_DIR, "." };
        OcLoadOptions lopts = { .search_paths = spaths, .search_path_count = 2u };
        OcDiagEngine diag;
        oc_diag_init(&diag);
        OcProgram prog;
        OcSemaResult sema;
        OcIrModule ir;
        memset(&prog, 0, sizeof(prog));
        memset(&sema, 0, sizeof(sema));
        memset(&ir, 0, sizeof(ir));
        bool ok = oc_program_load("oc_sys_obj.oct", &lopts, &diag, &prog) &&
                  oc_sema_analyze_program(&prog, &diag, &sema) &&
                  oc_ir_lower_program(&prog, &sema, &diag, &ir);
        OcMachModule mach;
        memset(&mach, 0, sizeof(mach));
        ok = ok && oc_x64_codegen_module(&ir, targets[t], NULL, &mach, NULL, &diag) &&
             oc_x64_emit_object(&mach, targets[t], "oc_sys_obj.o", &diag);
        OcStrBuf bytes;
        oc_strbuf_init(&bytes);
        if (ok) read_file_into("oc_sys_obj.o", &bytes);
        const char *want = targets[t] == OC_TARGET_SYSV ? ".data.rel.ro" : ".rdata";
        bool found = false, found_bss = false;
        for (size_t i = 0; i + 12u < bytes.len; i++) {
            if (memcmp(bytes.data + i, want, strlen(want)) == 0) found = true;
            if (memcmp(bytes.data + i, ".bss", 4u) == 0) found_bss = true;
        }
        oc_strbuf_free(&bytes);
        oc_mach_module_destroy(&mach);
        oc_ir_module_destroy(&ir);
        oc_sema_result_destroy(&sema);
        oc_program_destroy(&prog);
        oc_diag_destroy(&diag);
        remove("oc_sys_obj.o");
        OC_EXPECT(ctx, ok && found && found_bss);
    }
    remove("oc_sys_obj.oct");
}

/* --- Program entry --- */

/* Runs `code` at -O0 and checks the exit code and that stderr contains `needle` */
static bool run_expect_stderr(OcTestCtx *ctx, const char *name, const char *code, int want_exit,
                              const char *needle) {
    SysRun run;
    memset(&run, 0, sizeof(run));
    oc_strbuf_init(&run.out);
    oc_strbuf_init(&run.err);
    bool ok = sys_build_and_run(name, code, OC_OPT_O0, &run);
    if (ok && (run.exit_code != want_exit || strstr(oc_strbuf_cstr(&run.err), needle) == NULL)) {
        fprintf(stderr, "  [%s] '%s' exited %d with stderr:\n%s\n  want %d and '%s'\n",
                ctx->current_test, name, run.exit_code, oc_strbuf_cstr(&run.err), want_exit, needle);
        ok = false;
    }
    oc_strbuf_free(&run.out);
    oc_strbuf_free(&run.err);
    return ok;
}

/* `main(args)`, `std.os.args()` / `exit` / `env`, and `main() -> !void` reporting its error */
static void test_entry_point_e2e(OcTestCtx *ctx) {
    static const char *args_prog =
        "import std.io\n"
        "import std.os\n"
        "fn main(args: []str) -> i32 {\n"
        "    for i in 1..args.len {\n"
        "        io.print(args[i])\n"
        "        io.print(\";\")\n"
        "    }\n"
        "    io.println(\"\")\n"
        "    let again = os.args()\n"
        "    if again.len != args.len { return 50 }\n"
        "    if args.len == 4 { os.exit(7) }\n"
        "    return args.len as i32\n"
        "}\n";
    OC_EXPECT(ctx, run_expect_args(ctx, "entry_args", args_prog, "one two", 3, "one;two;\n"));
    OC_EXPECT(ctx, run_expect_args(ctx, "entry_args_none", args_prog, NULL, 1, "\n"));
    OC_EXPECT(ctx, run_expect_args(ctx, "entry_exit", args_prog, "a b c", 7, "a;b;c;\n"));
    OC_EXPECT(ctx, run_expect_stderr(ctx, "entry_error",
        "import std.os\n"
        "error ConfigErr { Missing, Corrupt }\n"
        "fn load(n: i32) -> !i32 {\n"
        "    if n > 2 { return ConfigErr.Corrupt }\n"
        "    return n\n"
        "}\n"
        "fn main() -> !void {\n"
        "    let v = try load(1)\n"
        "    if os.env(\"OC_SURELY_UNSET_VAR_XYZ\") != null { os.exit(9) }\n"
        "    let path = os.env(\"PATH\") orelse \"\"\n"
        "    if path.len == 0 { os.exit(8) }\n"
        "    let _ = try load(v + 5)\n"
        "}\n", 1, "error: Corrupt"));
    OC_EXPECT(ctx, run_expect(ctx, "entry_void_ok",
        "import std.os\n"
        "fn main() -> !void { if os.env(\"OC_SURELY_UNSET_VAR_XYZ\") != null { os.exit(3) } }\n", 0, ""));
    OC_EXPECT(ctx, expect_error(
        "fn main(args: []str, n: i32) -> i32 { return 0 }\n",
        "takes at most one parameter"));
    OC_EXPECT(ctx, expect_error(
        "fn main() -> !i64 { return 0 }\n",
        "must return 'i32'"));
}

/* --- Tuples --- */

static void test_tuples_and_errors_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, run_expect_args(ctx, "tuples",
        "import std.io\n"
        "error FileErr { NotFound, Denied }\n"
        "error NetErr { Timeout, Refused }\n"
        "fn divmod(a: i32, b: i32) -> (i32, i32) { return (a / b, a % b) }\n"
        "fn open(n: i32) -> i32 ! FileErr { if n == 1 { return FileErr.Denied } return n }\n"
        "fn conn(n: i32) -> !i32 { if n == 0 { return NetErr.Refused } let v = try open(n); return v }\n"
        "fn classify(n: i32) -> i32 {\n"
        "    let r = conn(n) catch |e| match e {\n"
        "        FileErr.Denied => 100,\n"
        "        NetErr.Refused => 200,\n"
        "        _ => 300,\n"
        "    }\n"
        "    return r\n"
        "}\n"
        "fn main(args: []str) -> i32 {\n"
        "    let (q, r) = divmod(17, 5)\n"
        "    if q != 3 or r != 2 { return 1 }\n"
        "    let t: (i64, bool, str) = (7, true, \"x\")\n"
        "    if t.0 != 7 or not t.1 or t.2.len != 1 { return 2 }\n"
        "    let nested = ((1, 2), 3)\n"
        "    if nested.0.1 != 2 { return 3 }\n"
        "    if @popcount(0xFF00 as u32) != 8 or @popcount(-1 as i64) != 64 { return 4 }\n"
        "    if @clz(1 as u32) != 31 or @clz(0 as u8) != 8 or @ctz(8 as u16) != 3 or @ctz(0 as u64) != 64 { return 5 }\n"
        "    if @bswap(0x11223344 as u32) != 0x44332211 or @bswap(0x0102 as u16) != 0x0201 { return 6 }\n"
        "    let (s, o) = @add_overflow(200 as u8, 100 as u8)\n"
        "    if s != 44 or not o { return 7 }\n"
        "    let (s2, o2) = @mul_overflow(-3 as i64, 4 as i64)\n"
        "    if s2 != -12 or o2 { return 8 }\n"
        "    let (_, o3) = @mul_overflow(0x7FFFFFFFFFFFFFFF as i64, 2 as i64)\n"
        "    if not o3 { return 9 }\n"
        "    let (s4, o4) = @sub_overflow(-128 as i8, 1 as i8)\n"
        "    if s4 != 127 or not o4 { return 10 }\n"
        "    if @bit_cast(u64, 1.0 as f64) != 0x3FF0000000000000 { return 11 }\n"
        "    if @bit_cast(f32, 0x40000000 as u32) != 2.0 { return 12 }\n"
        "    var buf: [8]u8 = [0; 8]\n"
        "    @memset(&mut buf, 7)\n"
        "    let src: [4]u8 = [1, 2, 3, 4]\n"
        "    @memcpy(buf[0..4], &src)\n"
        "    if buf[3] != 4 or buf[4] != 7 { return 13 }\n"
        "    var wide: [3]i64 = [0; 3]\n"
        "    @memset(&mut wide, -5)\n"
        "    if wide[2] != -5 { return 14 }\n"
        "    if classify(1) != 100 or classify(0) != 200 or classify(5) != 5 { return 15 }\n"
        "    let e: anyerror = NetErr.Timeout\n"
        "    if @error_name(e) != \"Timeout\" { return 16 }\n"
        "    let f: anyerror = FileErr.NotFound as anyerror\n"
        "    let g: anyerror = NetErr.Timeout\n"
        "    if e == f or e != g { return 17 }\n"
        "    if args.len < 1 { return 18 }\n"
        "    if not @likely(true) { return 19 }\n"
        "    io.print(@error_name(FileErr.Denied))\n"
        "    io.print(\" \")\n"
        "    io.println(args[args.len - 1])\n"
        "    return 0\n"
        "}\n", "last", 0, "Denied last\n"));
    OC_EXPECT(ctx, expect_error(
        "fn main() -> i32 { let (a, b) = 5\n"
        " return a }\n",
        "cannot destructure"));
    OC_EXPECT(ctx, expect_error(
        "fn main() -> i32 { let (a, b) = (1, 2, 3)\n"
        " return a }\n",
        "different number of elements"));
    OC_EXPECT(ctx, expect_error(
        "fn f() -> () { }\n",
        "without returning"));
    OC_EXPECT(ctx, run_expect(ctx, "unit_tuple",
        "fn unit() -> () { return () }\n"
        "fn take_unit(u: ()) -> i32 { let _ = u; return 0 }\n"
        "fn main() -> i32 { let u: () = unit(); return take_unit(u) }\n", 0, ""));
    OC_EXPECT(ctx, expect_error(
        "fn main() -> i32 { let t = (1, 2)\n"
        " return t.2 }\n",
        "no field '2'"));
}

/* --- Intrinsics --- */

static void test_intrinsics_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, run_expect(ctx, "intrinsics",
        "fn main() -> i32 {\n"
        "    let z32: u32 = 0\n"
        "    let z8: u8 = 0\n"
        "    if @clz(z32) != 32 { return 1 }\n"
        "    if @ctz(z32) != 32 { return 2 }\n"
        "    if @clz(z8) != 8 { return 3 }\n"
        "    let a: u16 = 0x0100\n"
        "    if @clz(a) != 7 or @ctz(a) != 8 { return 4 }\n"
        "    let m: i64 = -1\n"
        "    if @popcount(m) != 64 { return 5 }\n"
        "    let b: i8 = -128\n"
        "    if @popcount(b) != 1 or @clz(b) != 0 or @ctz(b) != 7 { return 6 }\n"
        "    let w: u32 = 0x11223344\n"
        "    if @bswap(w) != 0x44332211 { return 7 }\n"
        "    let h: u16 = 0xABCD\n"
        "    if @bswap(h) != 0xCDAB { return 8 }\n"
        "    let q: u64 = 0x0102030405060708\n"
        "    if @bswap(q) != 0x0807060504030201 { return 9 }\n"
        "    let x: u8 = 250\n"
        "    let (s1, o1) = @add_overflow(x, 10 as u8)\n"
        "    if s1 != 4 or !o1 { return 10 }\n"
        "    let (s2, o2) = @add_overflow(x, 5 as u8)\n"
        "    if s2 != 255 or o2 { return 11 }\n"
        "    let big: i64 = 9223372036854775807\n"
        "    let (s3, o3) = @add_overflow(big, 1 as i64)\n"
        "    if s3 != -9223372036854775807 - 1 or !o3 { return 12 }\n"
        "    let (s4, o4) = @mul_overflow(big, 2 as i64)\n"
        "    if !o4 or s4 != -2 { return 13 }\n"
        "    let neg: i64 = -9223372036854775807 - 1\n"
        "    let (s5, o5) = @mul_overflow(neg, -1 as i64)\n"
        "    if !o5 or s5 != neg { return 14 }\n"
        "    let (s6, o6) = @mul_overflow(3037000499 as i64, 3037000499 as i64)\n"
        "    if o6 or s6 != 9223372030926249001 { return 15 }\n"
        "    let (s7, o7) = @sub_overflow(0 as u32, 1 as u32)\n"
        "    if !o7 or s7 != 4294967295 { return 16 }\n"
        "    let (s8, o8) = @mul_overflow(65535 as u32, 65537 as u32)\n"
        "    if o8 or s8 != 4294967295 { return 17 }\n"
        "    let (s9, o9) = @mul_overflow(65536 as u32, 65536 as u32)\n"
        "    if !o9 or s9 != 0 { return 18 }\n"
        "    let um: u64 = 18446744073709551615\n"
        "    let (s10, o10) = @mul_overflow(um, 2 as u64)\n"
        "    if !o10 or s10 != 18446744073709551614 { return 19 }\n"
        "    let (s11, o11) = @mul_overflow(-3 as i32, 5 as i32)\n"
        "    if o11 or s11 != -15 { return 20 }\n"
        "    let fb = @bit_cast(u64, 1.0 as f64)\n"
        "    if fb != 0x3FF0000000000000 { return 21 }\n"
        "    let back = @bit_cast(f64, fb)\n"
        "    if back != 1.0 { return 22 }\n"
        "    let f32b = @bit_cast(u32, 1.5 as f32)\n"
        "    if f32b != 0x3FC00000 { return 23 }\n"
        "    let ib = @bit_cast(i32, 4294967295 as u32)\n"
        "    if ib != -1 { return 24 }\n"
        "    var buf: [6]u16 = [0; 6]\n"
        "    let bm: []mut u16 = &mut buf\n"
        "    @memset(bm[1..5], 7)\n"
        "    if buf[0] != 0 or buf[1] != 7 or buf[4] != 7 or buf[5] != 0 { return 25 }\n"
        "    var bytes: [5]u8 = [1, 2, 3, 4, 5]\n"
        "    let bym: []mut u8 = &mut bytes\n"
        "    @memset(bym[0..2], 9)\n"
        "    @memcpy(bym[2..5], [7, 8, 6])\n"
        "    let empty_mut: []mut u8 = []\n"
        "    let empty_ro: []u8 = []\n"
        "    @memset(empty_mut, 3)\n"
        "    @memcpy(empty_mut, empty_ro)\n"
        "    if bytes[0] != 9 or bytes[1] != 9 or bytes[2] != 7 or bytes[4] != 6 { return 26 }\n"
        "    if !@likely(bytes[0] == 9) or @unlikely(bytes[0] != 9) { return 27 }\n"
        "    return 0\n"
        "}\n", 0, ""));
    OC_EXPECT(ctx, run_expect_panic(ctx, "memcpy_len",
        "fn main() { var a: [3]u8 = [0; 3]\n let m: []mut u8 = &mut a\n @memcpy(m, [1, 2]) }\n",
        "'@memcpy' slices have different lengths"));
    OC_EXPECT(ctx, run_expect_panic(ctx, "trap", "fn main() { @trap() }\n", "trap"));
    OC_EXPECT(ctx, expect_error(
        "fn main() -> u32 { return @popcount(1.5 as f64) }\n",
        "integer"));
    OC_EXPECT(ctx, expect_error(
        "fn main() -> i32 { let x = @bit_cast(u32, 1 as u64)\n"
        " return 0 }\n",
        "size"));
    OC_EXPECT(ctx, expect_error(
        "fn main() -> i32 { let a: [2]u8 = [1, 2]\n"
        " let s: []u8 = &a\n"
        " @memcpy(s, s)\n"
        " return 0 }\n",
        "mut"));
    OC_EXPECT(ctx, expect_error(
        "fn main() -> i32 { let (s, o) = @add_overflow(1 as u8, 2 as u16)\n"
        " return 0 }\n",
        "mismatched"));
}

/* --- C interop --- */

static void test_c_interop_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, run_expect(ctx, "c_interop",
        "extern \"C\" fn printf(fmt: [*]u8, ...) -> i32\n"
        "extern \"C\" fn snprintf(buf: [*]mut u8, n: usize, fmt: [*]u8, ...) -> i32\n"
        "extern \"C\" fn qsort(base: [*]mut i32, n: usize, size: usize, cmp: extern \"C\" fn(*i32, *i32) -> i32)\n"
        "@link(\"m\")\n"
        "extern \"C\" fn cbrt(x: f64) -> f64\n"
        "\n"
        "extern union Bits {\n"
        "    f: f64,\n"
        "    u: u64,\n"
        "    b: [8]u8,\n"
        "}\n"
        "\n"
        "enum Color: u8 { Red = 1, Green, Blue = 10 }\n"
        "enum Sign: i8 { Neg = -1, Zero, Pos }\n"
        "\n"
        "export fn oc_add(a: i32, b: i32) -> i32 { return a + b }\n"
        "\n"
        "fn by_value(a: *i32, b: *i32) -> i32 { return a.* - b.* }\n"
        "\n"
        "fn main() -> i32 {\n"
        "    var buf: [64]u8 = [0; 64]\n"
        "    let bufm: []mut u8 = &mut buf\n"
        "    let fmt = \"%d %s %.2f %d %lld|\\0\" as []u8\n"
        "    let name = \"oct\\0\" as []u8\n"
        "    let small: u8 = 200\n"
        "    let f: f32 = 1.5\n"
        "    let n = unsafe { snprintf(bufm.ptr, 64, fmt.ptr, 42, name.ptr, f, small, 1234567890123 as i64) }\n"
        "    let bufr: []u8 = bufm[0..n as usize]\n"
        "    let out = unsafe { bufr as str }\n"
        "    if out != \"42 oct 1.50 200 1234567890123|\" { return 1 }\n"
        "    var xs: [5]i32 = [5, 3, 9, 1, 7]\n"
        "    let xsm: []mut i32 = &mut xs\n"
        "    unsafe { qsort(xsm.ptr, 5, 4, by_value) }\n"
        "    if xs[0] != 1 or xs[4] != 9 { return 2 }\n"
        "    if oc_add(2, 3) != 5 { return 3 }\n"
        "    let c = unsafe { cbrt(27.0) }\n"
        "    if c < 2.999 or c > 3.001 { return 4 }\n"
        "    var u = Bits { u: 0 }\n"
        "    u.f = 1.0\n"
        "    let bits = unsafe { u.u }\n"
        "    if bits != 0x3FF0000000000000 { return 5 }\n"
        "    let top = unsafe { u.b[7] }\n"
        "    if top != 0x3F { return 6 }\n"
        "    if sizeof(Bits) != 8 { return 7 }\n"
        "    if Color.Green as u8 != 2 or Color.Blue as i32 != 10 { return 8 }\n"
        "    if sizeof(Color) != 1 { return 9 }\n"
        "    if Sign.Neg as i32 != -1 or Sign.Pos as i64 != 1 { return 10 }\n"
        "    let cb: extern \"C\" fn(*i32, *i32) -> i32 = by_value\n"
        "    let one = 1\n"
        "    let two = 2\n"
        "    if unsafe { cb(&two, &one) } != 1 { return 11 }\n"
        "    let _ = unsafe { printf(\"printf %d %g\\n\\0\".ptr, 7, 2.5) }\n"
        "    return 0\n"
        "}\n", 0, "printf 7 2.5\n"));
    OC_EXPECT(ctx, expect_error(
        "fn f(a: i32, ...) -> i32 { return a }\n"
        "fn main() -> i32 { return 0 }\n",
        "only 'extern \"C\"' declarations can take variadic arguments"));
    OC_EXPECT(ctx, expect_error(
        "extern \"C\" fn g(..., a: i32)\n"
        "fn main() -> i32 { return 0 }\n",
        "'...' must be the last parameter"));
    OC_EXPECT(ctx, expect_error(
        "extern \"C\" fn printf(fmt: [*]u8, ...) -> i32\n"
        "fn main() -> i32 { let _ = unsafe { printf(\"x\\0\".ptr, \"s\") }\n"
        " return 0 }\n",
        "cannot pass a value of type 'str' as a C variadic argument"));
    OC_EXPECT(ctx, expect_error(
        "extern \"C\" fn printf(fmt: [*]u8, ...) -> i32\n"
        "fn main() -> i32 { let _ = unsafe { printf() }\n"
        " return 0 }\n",
        "expects at least 1 argument"));
    OC_EXPECT(ctx, expect_error(
        "extern union U { a: i32, b: f32 }\n"
        "fn main() -> i32 { let u = U { a: 1, b: 2.0 }\n"
        " return 0 }\n",
        "sets exactly one field"));
    OC_EXPECT(ctx, expect_error(
        "extern union U { a: i32, b: f32 }\n"
        "fn main() -> i32 { let u = U { a: 1 }\n"
        " return u.a }\n",
        "unsafe"));
    OC_EXPECT(ctx, expect_error(
        "enum E: f32 { A }\n"
        "fn main() -> i32 { return 0 }\n",
        "backing type must be an integer type"));
    OC_EXPECT(ctx, expect_error(
        "enum E: u8 { A = 1, B = 1 }\n"
        "fn main() -> i32 { return 0 }\n",
        "has the same value as 'A'"));
    OC_EXPECT(ctx, expect_error(
        "enum E: u8 { A = 300 }\n"
        "fn main() -> i32 { return 0 }\n",
        "300"));
    OC_EXPECT(ctx, expect_error(
        "enum E: u8 { A = 254, B, C }\n"
        "fn main() -> i32 { return 0 }\n",
        "256"));
    OC_EXPECT(ctx, expect_error(
        "enum E: u8 { A(i32), B }\n"
        "fn main() -> i32 { return 0 }\n",
        "an enum with payloads cannot have a backing type"));
    OC_EXPECT(ctx, expect_error(
        "enum E: u64 { A }\n"
        "fn main() -> i32 { return 0 }\n",
        "at most 32 bits"));
    OC_EXPECT(ctx, expect_error(
        "fn cb(x: i32) -> i32 { return x }\n"
        "fn main() -> i32 { let f: extern \"C\" fn(i32) -> i32 = cb\n"
        " return f(1) }\n",
        "unsafe"));
    OC_EXPECT(ctx, expect_error(
        "extern \"C\" fn c(x: i32) -> i32\n"
        "fn main() -> i32 { let f: fn(i32) -> i32 = c\n"
        " return 0 }\n",
        "mismatched types"));
    OC_EXPECT(ctx, expect_error(
        "@link(\"m\")\n"
        "fn f() {}\n"
        "fn main() -> i32 { return 0 }\n",
        "'@link' belongs on an 'extern' declaration"));
    OC_EXPECT(ctx, expect_error(
        "@link(\"m; rm -rf\")\n"
        "extern \"C\" fn cbrt(x: f64) -> f64\n"
        "fn main() -> i32 { return 0 }\n",
        "invalid library name"));
    OC_EXPECT(ctx, expect_error(
        "export fn g[T](x: T) -> T { return x }\n"
        "fn main() -> i32 { return 0 }\n",
        "an 'export fn' cannot have generic parameters"));
    OC_EXPECT(ctx, expect_error(
        "extern \"D\" fn x()\n"
        "fn main() -> i32 { let f: extern \"D\" fn() = x\n"
        " return 0 }\n",
        "only the \"C\" ABI"));
}

/* `export fn` keeps its own symbol name and is callable directly from C */
static void test_export_symbol(OcTestCtx *ctx) {
    const char *oct_code =
        "export fn oc_exported_add(a: i32, b: i32) -> i32 { return a + b }\n"
        "export fn oc_exported_mul(a: i64, b: i64) -> i64 { return a * b }\n";
    const char *c_code =
        "#include <stdint.h>\n"
        "extern int32_t oc_exported_add(int32_t a, int32_t b);\n"
        "extern int64_t oc_exported_mul(int64_t a, int64_t b);\n"
        "int main(void) {\n"
        "    if (oc_exported_add(17, 25) != 42) return 1;\n"
        "    if (oc_exported_mul(6, 7) != 42) return 2;\n"
        "    return 0;\n"
        "}\n";
    OC_EXPECT(ctx, write_temp_file("oc_sys_export.oct", oct_code));
    OC_EXPECT(ctx, write_temp_file("oc_sys_export_caller.c", c_code));
    OcTargetKind host = oc_target_host_default();
    const OcTargetInfo *tinfo = oc_target_info(host);
    const char *spaths[1] = { "." };
    OcLoadOptions lopts = { .search_paths = spaths, .search_path_count = 1u };
    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcProgram prog;
    OcSemaResult sema;
    OcIrModule ir;
    OcMachModule mach;
    memset(&prog, 0, sizeof(prog));
    memset(&sema, 0, sizeof(sema));
    memset(&ir, 0, sizeof(ir));
    memset(&mach, 0, sizeof(mach));
    OcStrBuf obj_path, exe_path, cmd;
    oc_strbuf_init(&obj_path);
    oc_strbuf_init(&exe_path);
    oc_strbuf_init(&cmd);
    oc_strbuf_push_fmt(&obj_path, "oc_sys_export%s", host == OC_TARGET_WIN64 ? ".obj" : ".o");
    oc_strbuf_push_fmt(&exe_path, "oc_sys_export_bin%s", tinfo->exe_ext);
    bool ok = oc_program_load("oc_sys_export.oct", &lopts, &diag, &prog) &&
              oc_sema_analyze_program(&prog, &diag, &sema) &&
              oc_ir_lower_program(&prog, &sema, &diag, &ir) &&
              oc_x64_codegen_module(&ir, host, NULL, &mach, NULL, &diag) &&
              oc_x64_emit_object(&mach, host, oc_strbuf_cstr(&obj_path), &diag);
    if (ok) {
        oc_strbuf_push_fmt(&cmd, "gcc oc_sys_export_caller.c \"%s\" -o \"%s\"",
                           oc_strbuf_cstr(&obj_path), oc_strbuf_cstr(&exe_path));
        if (system(oc_strbuf_cstr(&cmd)) != 0) {
            oc_strbuf_clear(&cmd);
            oc_strbuf_push_fmt(&cmd, "clang oc_sys_export_caller.c \"%s\" -o \"%s\"",
                               oc_strbuf_cstr(&obj_path), oc_strbuf_cstr(&exe_path));
            ok = (system(oc_strbuf_cstr(&cmd)) == 0);
        }
    }
    if (ok) {
        oc_strbuf_clear(&cmd);
#if defined(_WIN32)
        oc_strbuf_push_fmt(&cmd, ".\\%s", oc_strbuf_cstr(&exe_path));
        ok = (system(oc_strbuf_cstr(&cmd)) == 0);
#else
        oc_strbuf_push_fmt(&cmd, "./%s", oc_strbuf_cstr(&exe_path));
        int raw = system(oc_strbuf_cstr(&cmd));
        ok = (((raw >> 8) & 0xFF) == 0);
#endif
    }
    OC_EXPECT(ctx, ok);
    remove(oc_strbuf_cstr(&exe_path));
    remove(oc_strbuf_cstr(&obj_path));
    remove("oc_sys_export_caller.c");
    remove("oc_sys_export.oct");
    oc_strbuf_free(&cmd);
    oc_strbuf_free(&exe_path);
    oc_strbuf_free(&obj_path);
    oc_mach_module_destroy(&mach);
    oc_ir_module_destroy(&ir);
    oc_sema_result_destroy(&sema);
    oc_program_destroy(&prog);
    oc_diag_destroy(&diag);
}

/* --- Function literals --- */

static void test_fn_literals_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, run_expect(ctx, "fn_literals",
        "extern \"C\" fn qsort(base: [*]mut i32, n: usize, size: usize, cmp: extern \"C\" fn(*i32, *i32) -> i32)\n"
        "\n"
        "fn apply(f: fn(i32) -> i32, x: i32) -> i32 { return f(x) }\n"
        "\n"
        "fn main() -> i32 {\n"
        "    let double = fn(x: i32) -> i32 { return x * 2 }\n"
        "    if double(4) != 8 { return 1 }\n"
        "    if apply(fn(x: i32) -> i32 { return x + 100 }, 1) != 101 { return 2 }\n"
        "    var xs: [4]i32 = [3, 1, 4, 2]\n"
        "    let xsm: []mut i32 = &mut xs\n"
        "    unsafe { qsort(xsm.ptr, 4, 4, fn(a: *i32, b: *i32) -> i32 { return b.* - a.* }) }\n"
        "    if xs[0] != 4 or xs[3] != 1 { return 3 }\n"
        "    let nested = fn(n: i32) -> i32 {\n"
        "        let inner = fn(m: i32) -> i32 { return m * m }\n"
        "        return inner(n) + 1\n"
        "    }\n"
        "    if nested(3) != 10 { return 4 }\n"
        "    return 0\n"
        "}\n", 0, ""));
    OC_EXPECT(ctx, expect_error(
        "fn main() -> i32 { let k = 5\n"
        " let f = fn(x: i32) -> i32 { return x + k }\n"
        " return f(1) }\n",
        "use of undeclared identifier 'k'"));
    OC_EXPECT(ctx, expect_error(
        "fn main() -> i32 { let f = fn[T](x: T) -> T { return x }\n"
        " return 0 }\n",
        "cannot have generic parameters"));
}

/* --- Program-wide error codes --- */

static void test_error_codes_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, run_expect(ctx, "error_codes",
        "error NetErr { Timeout, Refused }\n"
        "error FileErr { NotFound, Denied }\n"
        "fn conn(n: i32) -> i32 ! NetErr {\n"
        "    if n == 1 { return NetErr.Timeout }\n"
        "    if n == 2 { return NetErr.Refused }\n"
        "    return n\n"
        "}\n"
        "fn any(n: i32) -> !i32 {\n"
        "    if n == 3 { return FileErr.Denied }\n"
        "    let v = try conn(n)\n"
        "    return v\n"
        "}\n"
        "fn code(n: i32) -> i32 {\n"
        "    return any(n) catch |e| match e {\n"
        "        NetErr.Timeout => 10,\n"
        "        FileErr.Denied => 30,\n"
        "        _ => 99,\n"
        "    }\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    if code(1) != 10 or code(2) != 99 or code(3) != 30 or code(7) != 7 { return 1 }\n"
        "    let a = any(1)\n"
        "    let b = any(1)\n"
        "    let c = any(2)\n"
        "    if (a catch |e| 0) != 0 { return 2 }\n"
        "    let ea: anyerror = NetErr.Timeout\n"
        "    let ec: anyerror = NetErr.Refused\n"
        "    let fd: anyerror = FileErr.Denied\n"
        "    if ea == ec or ea == fd or ec == fd { return 3 }\n"
        "    if @error_name(ea) != \"Timeout\" or @error_name(fd) != \"Denied\" { return 4 }\n"
        "    if @error_name(NetErr.Refused) != \"Refused\" { return 5 }\n"
        "    let _ = b\n"
        "    let _ = c\n"
        "    return 0\n"
        "}\n", 0, ""));
    OC_EXPECT(ctx, run_expect_panic(ctx, "error_name_panic",
        "error NetErr { Timeout, Refused }\n"
        "fn conn(n: i32) -> i32 ! NetErr {\n"
        "    if n > 1 { return NetErr.Refused }\n"
        "    return n\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let v = conn(5) catch |e| @panic(@error_name(e))\n"
        "    return v\n"
        "}\n", "panic: Refused"));
    OC_EXPECT(ctx, expect_error(
        "error A { X, Y }\n"
        "fn f(e: anyerror) -> i32 { return match e { A.X => 1, A.Y => 2 } }\n"
        "fn main() -> i32 { return 0 }\n",
        "'_'"));
    OC_EXPECT(ctx, expect_error(
        "error A { X }\n"
        "fn f(e: anyerror) -> i32 { return match e { A.Z => 1, _ => 2 } }\n"
        "fn main() -> i32 { return 0 }\n",
        "Z"));
    OC_EXPECT(ctx, expect_error(
        "fn main() -> i32 { let n = @error_name(5)\n"
        " return 0 }\n",
        "error"));
    OC_EXPECT(ctx, expect_error(
        "error A { X }\n"
        "error B { Y }\n"
        "fn main() -> i32 { let a: A = A.X\n"
        " let b: B = a\n"
        " return 0 }\n",
        "mismatched types"));
}

static void test_panic_output(OcTestCtx *ctx) {
    OC_EXPECT(ctx, run_expect_panic(ctx, "panic_msg",
        "var stage: i32 = 0\n"
        "fn main() { stage = 2; if stage == 2 { @panic(\"boom\") } }\n", "boom"));
}

void oc_register_systems_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "systems.panic_output", test_panic_output);
    oc_run_test(ctx, "systems.globals_e2e", test_globals_e2e);
    oc_run_test(ctx, "systems.globals_cross_module", test_globals_cross_module);
    oc_run_test(ctx, "systems.globals_errors", test_globals_errors);
    oc_run_test(ctx, "systems.layout_exact_stores", test_layout_exact_stores);
    oc_run_test(ctx, "systems.static_data_objects", test_static_data_objects);
    oc_run_test(ctx, "systems.entry_point_e2e", test_entry_point_e2e);
    oc_run_test(ctx, "systems.tuples_and_errors_e2e", test_tuples_and_errors_e2e);
    oc_run_test(ctx, "systems.intrinsics_e2e", test_intrinsics_e2e);
    oc_run_test(ctx, "systems.c_interop_e2e", test_c_interop_e2e);
    oc_run_test(ctx, "systems.export_symbol", test_export_symbol);
    oc_run_test(ctx, "systems.fn_literals_e2e", test_fn_literals_e2e);
    oc_run_test(ctx, "systems.error_codes_e2e", test_error_codes_e2e);
}
