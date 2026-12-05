#include "backend/driver.h"
#include "backend/target.h"
#include "backend/x64_codegen.h"
#include "common/diag.h"
#include "common/str.h"
#include "frontend/loader.h"
#include "ir/ir.h"
#include "ir/ir_lower.h"
#include "ir/ir_opt.h"
#include "sema/sema.h"
#include "tools/test_runner.h"
#include "test_harness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Standard library tests: allocators, std.fs, std.io, std.fmt, std.map, std.sort (binary_search),
 * std.soa, std.str, std.testing, and `oc test -k <filter>`. */

static bool write_file(const char *path, const char *content) {
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) return false;
    size_t n = strlen(content);
    bool ok = (fwrite(content, 1u, n, fp) == n);
    fclose(fp);
    return ok;
}

static void read_file_norm(const char *path, OcStrBuf *out) {
    oc_strbuf_clear(out);
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) return;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1u, sizeof(buf), fp)) > 0u) {
        for (size_t i = 0; i < n; i++) {
            if (buf[i] != '\r') oc_strbuf_push_char(out, buf[i]);
        }
    }
    fclose(fp);
}

static bool std_run_one(OcTestCtx *ctx, const char *name, const char *code, OcOptLevel opt,
                        int want_exit, const char *want_out, const char *want_err) {
    OcStrBuf path, exe_path, cmd, out_path, err_path, out_buf, err_buf;
    oc_strbuf_init(&path);
    oc_strbuf_init(&exe_path);
    oc_strbuf_init(&cmd);
    oc_strbuf_init(&out_path);
    oc_strbuf_init(&err_path);
    oc_strbuf_init(&out_buf);
    oc_strbuf_init(&err_buf);
    oc_strbuf_push_fmt(&path, "oc_std_%s.oct", name);
    if (!write_file(oc_strbuf_cstr(&path), code)) {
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
    oc_strbuf_push_fmt(&exe_path, "oc_std_%s_O%d%s", name, (int)opt, tinfo->exe_ext);
    if (ok && !oc_diag_has_errors(&diag)) {
        OcLinkOptions link = { .libs = (const char *const *)ir.link_libs, .lib_count = ir.link_lib_count };
        OcMachModule mach;
        ok = oc_x64_codegen_module(&ir, host, NULL, &mach, NULL, &diag) &&
             oc_backend_emit_and_link_ex(&mach, host, oc_strbuf_cstr(&exe_path), false, &link, &diag);
        oc_mach_module_destroy(&mach);
    }
    if (!ok || oc_diag_has_errors(&diag)) {
        oc_diag_print_all(&diag, stderr);
        ok = false;
    } else {
        oc_strbuf_push_fmt(&out_path, "oc_std_%s.out", name);
        oc_strbuf_push_fmt(&err_path, "oc_std_%s.err", name);
#if defined(_WIN32)
        oc_strbuf_push_fmt(&cmd, ".\\%s > %s 2> %s", oc_strbuf_cstr(&exe_path),
                           oc_strbuf_cstr(&out_path), oc_strbuf_cstr(&err_path));
        int rc = system(oc_strbuf_cstr(&cmd));
#else
        oc_strbuf_push_fmt(&cmd, "./%s > %s 2> %s", oc_strbuf_cstr(&exe_path),
                           oc_strbuf_cstr(&out_path), oc_strbuf_cstr(&err_path));
        int raw = system(oc_strbuf_cstr(&cmd));
        int rc = (raw >> 8) & 0xFF;
#endif
        read_file_norm(oc_strbuf_cstr(&out_path), &out_buf);
        read_file_norm(oc_strbuf_cstr(&err_path), &err_buf);
        if (rc != want_exit) {
            fprintf(stderr, "  [%s] '%s' at -O%d exited %d (want %d)\n  stdout: %s\n  stderr: %s\n",
                    ctx->current_test, name, (int)opt, rc, want_exit,
                    oc_strbuf_cstr(&out_buf), oc_strbuf_cstr(&err_buf));
            ok = false;
        }
        if (ok && want_out != NULL && strcmp(oc_strbuf_cstr(&out_buf), want_out) != 0) {
            fprintf(stderr, "  [%s] '%s' at -O%d stdout:\n%s\n  want:\n%s\n",
                    ctx->current_test, name, (int)opt, oc_strbuf_cstr(&out_buf), want_out);
            ok = false;
        }
        if (ok && want_err != NULL && strstr(oc_strbuf_cstr(&err_buf), want_err) == NULL) {
            fprintf(stderr, "  [%s] '%s' at -O%d stderr:\n%s\n  want substring:\n%s\n",
                    ctx->current_test, name, (int)opt, oc_strbuf_cstr(&err_buf), want_err);
            ok = false;
        }
        remove(oc_strbuf_cstr(&out_path));
        remove(oc_strbuf_cstr(&err_path));
        remove(oc_strbuf_cstr(&exe_path));
    }

    remove(oc_strbuf_cstr(&path));
    oc_strbuf_free(&out_buf);
    oc_strbuf_free(&err_buf);
    oc_strbuf_free(&out_path);
    oc_strbuf_free(&err_path);
    oc_strbuf_free(&cmd);
    oc_strbuf_free(&exe_path);
    oc_strbuf_free(&path);
    if (ran_ir) oc_ir_module_destroy(&ir);
    if (ran_sema) oc_sema_result_destroy(&sema);
    if (prog.module_count > 0) oc_program_destroy(&prog);
    oc_diag_destroy(&diag);
    return ok;
}

static bool std_run_both(OcTestCtx *ctx, const char *name, const char *code,
                         const char *want_out, const char *want_err) {
    return std_run_one(ctx, name, code, OC_OPT_O0, 0, want_out, want_err) &&
           std_run_one(ctx, name, code, OC_OPT_O1, 0, want_out, want_err);
}

static bool std_expect_error(const char *code, const char *needle) {
    const char *path = "oc_std_err_tmp.oct";
    if (!write_file(path, code)) return false;
    const char *spaths[2] = { OC_SOURCE_DIR, "." };
    OcLoadOptions lopts = { .search_paths = spaths, .search_path_count = 2u };
    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcProgram prog;
    OcSemaResult sema;
    memset(&prog, 0, sizeof(prog));
    memset(&sema, 0, sizeof(sema));
    bool loaded = oc_program_load(path, &lopts, &diag, &prog);
    bool ran_sema = false;
    if (loaded && !oc_diag_has_errors(&diag)) {
        oc_sema_analyze_program(&prog, &diag, &sema);
        ran_sema = true;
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
    if (ran_sema) oc_sema_result_destroy(&sema);
    if (prog.module_count > 0) oc_program_destroy(&prog);
    oc_diag_destroy(&diag);
    remove(path);
    return found;
}

/* --- Allocators & allocator-backed containers --- */

static void test_std_allocators_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, std_run_both(ctx, "allocators",
        "import std.mem as mem\n"
        "import std.vec as vec\n"
        "import std.map as map\n"
        "fn fill_vec(al: *dyn mem.Allocator) -> i64 {\n"
        "    with v = vec.Vec[i64].new_in(al) {\n"
        "        for i in 0..32 {\n"
        "            if not v.push(i as i64 * 3) { return -1 }\n"
        "        }\n"
        "        var sum: i64 = 0\n"
        "        for p in v.iter() { sum += p.* }\n"
        "        return sum\n"
        "    }\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let h = mem.Heap.new()\n"
        "    let ha: *dyn mem.Allocator = &h\n"
        "    let hblk = ha.alloc(16) orelse { return 1 }\n"
        "    if hblk.len != 16 { ha.free(hblk); return 2 }\n"
        "    let grown = ha.resize(hblk, 40) orelse { ha.free(hblk); return 3 }\n"
        "    if grown.len != 40 { ha.free(grown); return 4 }\n"
        "    ha.free(grown)\n"
        "    let empty = ha.alloc(0) orelse { return 5 }\n"
        "    if empty.len != 0 { return 6 }\n"
        "    ha.free(empty)\n"
        "    if fill_vec(&h) != 1488 { return 7 }\n"
        "\n"
        "    with arena = mem.Arena.new(4096) {\n"
        "        if fill_vec(&arena) != 1488 { return 8 }\n"
        "        with buf = vec.ByteBuf.new_in(&arena) {\n"
        "            let _ = buf.push_str(\"arena-backed\")\n"
        "            if buf.as_str() != \"arena-backed\" { return 9 }\n"
        "        }\n"
        "        with m = map.HashMap[str, i64].new_in(&arena) {\n"
        "            let _ = m.insert(\"one\", 1)\n"
        "            let _ = m.insert(\"two\", 2)\n"
        "            let k = \"two\"\n"
        "            let vp = m.get(&k) orelse { return 10 }\n"
        "            if vp.* != 2 { return 11 }\n"
        "        }\n"
        "        if arena.used() == 0 { return 12 }\n"
        "    }\n"
        "\n"
        "    var backing: [2048]u8 = [0; 2048]\n"
        "    var fb = mem.FixedBuffer.new(&mut backing)\n"
        "    if fill_vec(&fb) != 1488 { return 13 }\n"
        "    if fb.used() == 0 { return 14 }\n"
        "    fb.reset()\n"
        "    if fb.used() != 0 { return 15 }\n"
        "    with v2 = vec.Vec[i32].with_capacity_in(10, &fb) {\n"
        "        let _ = v2.push(7)\n"
        "        let _ = v2.push(8)\n"
        "        if v2.len() != 2 { return 16 }\n"
        "    }\n"
        "    return 0\n"
        "}\n", "", NULL));

    /* An arena-backed container borrows the arena and cannot escape its `with` scope */
    OC_EXPECT(ctx, std_expect_error(
        "import std.mem as mem\n"
        "import std.vec as vec\n"
        "fn bad() -> vec.Vec[i64] {\n"
        "    with arena = mem.Arena.new(1024) {\n"
        "        let v = vec.Vec[i64].new_in(&arena)\n"
        "        return v\n"
        "    }\n"
        "}\n"
        "fn main() -> i32 { let v = bad(); v.deinit(); return 0 }\n",
        "does not outlive"));
    OC_EXPECT(ctx, std_expect_error(
        "import std.mem as mem\n"
        "import std.map as map\n"
        "fn bad() -> map.HashMap[str, i64] {\n"
        "    with arena = mem.Arena.new(1024) {\n"
        "        let m = map.HashMap[str, i64].new_in(&arena)\n"
        "        return m\n"
        "    }\n"
        "}\n"
        "fn main() -> i32 { let m = bad(); m.deinit(); return 0 }\n",
        "does not outlive"));
}

/* --- std.fs and std.io --- */

static void test_std_fs_and_io_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, std_run_both(ctx, "fs_io",
        "import std.fs as fs\n"
        "import std.io as io\n"
        "import std.fmt as fmt\n"
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    let path = \"oc_std_fs_test_tmp.txt\"\n"
        "    fs.write_file(path, \"line1\\n\" as []u8) catch |_| { return 1 }\n"
        "    if not fs.exists(path) { return 2 }\n"
        "    with f = fs.File.append(path) catch |_| { return 3 } {\n"
        "        {\n"
        "            let w: *mut dyn io.Writer = &mut f\n"
        "            if not fmt.write(w, \"n={} ok\\n\", 42) { return 4 }\n"
        "        }\n"
        "        f.flush() catch |_| { return 5 }\n"
        "    }\n"
        "    with contents = fs.read_file(path) catch |_| { return 6 } {\n"
        "        if contents.as_str() != \"line1\\nn=42 ok\\n\" { return 7 }\n"
        "    }\n"
        "    var rf = fs.File.open(path) catch |_| { return 8 }\n"
        "    var part: [5]u8 = [0; 5]\n"
        "    var got: usize = 0\n"
        "    var rd_ok: bool = true\n"
        "    {\n"
        "        let rd: *mut dyn io.Reader = &mut rf\n"
        "        got = rd.read(&mut part) catch |_| { rd_ok = false; 0 }\n"
        "    }\n"
        "    if not rd_ok or got != 5 { rf.deinit(); return 9 }\n"
        "    let head = unsafe { part[0..5] as str }\n"
        "    if head != \"line1\" { rf.deinit(); return 11 }\n"
        "    rf.close() catch |_| { return 12 }\n"
        "    fs.remove_file(path) catch |_| { return 13 }\n"
        "    if fs.exists(path) { return 14 }\n"
        "    var is_nf: bool = false\n"
        "    let opened = fs.File.open(\"oc_surely_missing_file_xyz.bin\") catch |e| {\n"
        "        is_nf = match e {\n"
        "            fs.FsError.NotFound => true,\n"
        "            _ => false,\n"
        "        }\n"
        "        if not is_nf { return 15 }\n"
        "        var cbuf: [8]u8 = [0; 8]\n"
        "        {\n"
        "            let cs = fs.to_cstr(\"abc\", &mut cbuf) orelse { return 16 }\n"
        "            let back = fs.cstr_bytes(cs)\n"
        "            if back.len != 3 or back[2] != 'c' { return 17 }\n"
        "        }\n"
        "        if fs.to_cstr(\"a\\0b\", &mut cbuf) != null { return 18 }\n"
        "        io.print(\"stdout-ok\\n\")\n"
        "        io.eprintln(\"stderr-ok\")\n"
        "        io.flush()\n"
        "        return 0\n"
        "    }\n"
        "    opened.deinit()\n"
        "    return 19\n"
        "}\n", "stdout-ok\n", "stderr-ok\n"));
}

/* --- std.process, fs.is_dir / list_dir / real_path --- */

static void test_std_process_and_dirs_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, std_run_both(ctx, "proc_dirs",
        "import std.fs as fs\n"
        "import std.process as process\n"
        "import std.io as io\n"
        "import std.vec as vec\n"
        "fn main(args: []str) -> i32 {\n"
        "    if args.len == 3 and args[1] == \"child\" {\n"
        "        if args[2] != \"a \\\"b\\\" c\\\\\" { return 40 }\n"
        "        return 7\n"
        "    }\n"
        "    // run: the arguments arrive unchanged (spaces, quotes, a trailing backslash)\n"
        "    let code = process.run([args[0], \"child\", \"a \\\"b\\\" c\\\\\"]) catch |_| { return 1 }\n"
        "    if code != 7 { return 2 }\n"
        "    let missing = process.run([\"oc-surely-missing-program-xyz\"]) catch |e| {\n"
        "        match e {\n"
        "            process.ProcessError.NotFound => 127,\n"
        "            _ => 0,\n"
        "        }\n"
        "    }\n"
        "    if missing != 127 { return 3 }\n"
        "    let sh = process.shell(\"exit 3\") catch |_| { return 4 }\n"
        "    if sh != 3 { return 5 }\n"
        "    // directories\n"
        "    fs.write_file(\"oc_std_dir_b.txt\", \"b\" as []u8) catch |_| { return 6 }\n"
        "    fs.write_file(\"oc_std_dir_a.txt\", \"a\" as []u8) catch |_| { return 7 }\n"
        "    if not fs.is_dir(\".\") or fs.is_dir(\"oc_std_dir_a.txt\") or fs.is_dir(\"oc-missing-dir\") {\n"
        "        return 8\n"
        "    }\n"
        "    var list = fs.list_dir(\".\") catch |_| { return 9 }\n"
        "    var at_a: usize = list.len()\n"
        "    var at_b: usize = list.len()\n"
        "    for i in 0..list.len() {\n"
        "        let name = list.name(i)\n"
        "        if name == \".\" or name == \"..\" { at_a = 0; at_b = 0; break }\n"
        "        if i > 0 and not (list.name(i - 1) < name) { at_a = 0; at_b = 0; break }\n"
        "        if name == \"oc_std_dir_a.txt\" and not list.is_dir(i) { at_a = i }\n"
        "        if name == \"oc_std_dir_b.txt\" and not list.is_dir(i) { at_b = i }\n"
        "    }\n"
        "    list.deinit()\n"
        "    if at_a >= at_b { return 10 }\n"
        "    var rp = fs.real_path(\"oc_std_dir_a.txt\") catch |_| { return 11 }\n"
        "    var absolute = false\n"
        "    var tail = false\n"
        "    {\n"
        "        let p = rp.as_str()\n"
        "        absolute = p.len > 2 and (p[0] == '/' or p[1] == ':' or p[0] == '\\\\')\n"
        "        tail = p.len > 16 and p[p.len - 16..p.len] == \"oc_std_dir_a.txt\"\n"
        "    }\n"
        "    rp.deinit()\n"
        "    if not absolute or not tail { return 12 }\n"
        "    var not_found = false\n"
        "    let gone = fs.real_path(\"oc-missing-dir/x.txt\") catch |_| {\n"
        "        not_found = true\n"
        "        vec.ByteBuf.new()\n"
        "    }\n"
        "    gone.deinit()\n"
        "    if not not_found { return 13 }\n"
        "    let bad = fs.list_dir(\"oc-missing-dir\") catch |_| {\n"
        "        fs.remove_file(\"oc_std_dir_a.txt\") catch |_| { return 14 }\n"
        "        fs.remove_file(\"oc_std_dir_b.txt\") catch |_| { return 15 }\n"
        "        io.print(\"ok\\n\")\n"
        "        io.flush()\n"
        "        return 0\n"
        "    }\n"
        "    bad.deinit()\n"
        "    return 16\n"
        "}\n", "ok\n", NULL));
}

/* --- std.fmt --- */

static void test_std_fmt_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, std_run_both(ctx, "fmt",
        "import std.fmt as fmt\n"
        "import std.io as io\n"
        "import std.vec as vec\n"
        "error MyErr { BadInput }\n"
        "struct Pt { x: i32, y: i32 }\n"
        "impl fmt.Format for Pt {\n"
        "    fn format(self, w: *mut dyn io.Writer) -> bool {\n"
        "        return fmt.write(w, \"({}, {})\", (self.x, self.y))\n"
        "    }\n"
        "}\n"
        "const GREET: str = \"hi {}!\"\n"
        "fn main() -> i32 {\n"
        "    with s1 = fmt.to_string(\"x={} y={} hex={} b={}\", (-7 as i32, \"ok\", fmt.hex(255), true)) {\n"
        "        if s1.as_str() != \"x=-7 y=ok hex=0xff b=true\" { return 1 }\n"
        "    }\n"
        "    with s2 = fmt.to_string(\"braces {{}} plain\", ()) {\n"
        "        if s2.as_str() != \"braces {} plain\" { return 2 }\n"
        "    }\n"
        "    with s3 = fmt.to_string(GREET, \"oct\") {\n"
        "        if s3.as_str() != \"hi oct!\" { return 3 }\n"
        "    }\n"
        "    let p = Pt { x: 3, y: 4 }\n"
        "    let e: anyerror = MyErr.BadInput\n"
        "    with s4 = fmt.to_string(\"pt={} err={}\", (p, e)) {\n"
        "        if s4.as_str() != \"pt=(3, 4) err=BadInput\" { return 4 }\n"
        "    }\n"
        "    let neg_zero: f64 = -0.0\n"
        "    let pos_inf: f64 = 1.0 / 0.0\n"
        "    let neg_inf: f64 = -1.0 / 0.0\n"
        "    let nan_v: f64 = 0.0 / 0.0\n"
        "    let f32_v: f32 = 0.1\n"
        "    with sf = fmt.to_string(\"{}|{}|{}|{}|{}|{}|{}|{}|{}\",\n"
        "                            (0.0, neg_zero, 0.1, 1.0, 1e16, 2.5e-7, f32_v, pos_inf, nan_v)) {\n"
        "        if sf.as_str() != \"0.0|-0.0|0.1|1.0|1e16|2.5e-7|0.1|inf|nan\" {\n"
        "            io.eprintln(sf.as_str())\n"
        "            return 5\n"
        "        }\n"
        "    }\n"
        "    with si = fmt.to_string(\"{}\", neg_inf) {\n"
        "        if si.as_str() != \"-inf\" { return 6 }\n"
        "    }\n"
        "    fmt.println(\"done {}\", 99)\n"
        "    return 0\n"
        "}\n", "done 99\n", NULL));

    /* Compile-time format string validation */
    OC_EXPECT(ctx, std_expect_error(
        "import std.fmt as fmt\n"
        "fn main() { fmt.print(\"{} {}\", 1) }\n",
        "2 '{}' placeholders but 1 value is given"));
    OC_EXPECT(ctx, std_expect_error(
        "import std.fmt as fmt\n"
        "const F = \"{} {}\"\n"
        "fn main() { fmt.print(F, (1, 2, 3)) }\n",
        "2 '{}' placeholders but 3 values are given"));
    OC_EXPECT(ctx, std_expect_error(
        "import std.fmt as fmt\n"
        "fn main() { fmt.print(\"{bad}\", 1) }\n",
        "invalid format string"));
    OC_EXPECT(ctx, std_expect_error(
        "import std.fmt as fmt\n"
        "fn main() { fmt.print(\"x}\", ()) }\n",
        "unmatched '}'"));
    OC_EXPECT(ctx, std_expect_error(
        "import std.fmt as fmt\n"
        "struct NoFmt { a: i32 }\n"
        "fn main() { fmt.print(\"{}\", NoFmt { a: 1 }) }\n",
        "does not implement 'fmt.Format'"));
}

/* --- std.map (HashMap) --- */

static void test_std_map_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, std_run_both(ctx, "hashmap",
        "import std.map as map\n"
        "import std.vec as vec\n"
        "@derive(Eq, Hash)\n"
        "struct Key { a: i32, b: i32 }\n"
        "fn main() -> i32 {\n"
        "    with m = map.HashMap[str, i64].new() {\n"
        "        if not m.is_empty() { return 1 }\n"
        "        if not m.insert(\"alpha\", 10) { return 2 }\n"
        "        if not m.insert(\"beta\", 20) { return 3 }\n"
        "        if not m.insert(\"alpha\", 99) { return 4 }\n"
        "        if m.len() != 2 { return 5 }\n"
        "        let ka = \"alpha\"\n"
        "        let kb = \"beta\"\n"
        "        let kc = \"gamma\"\n"
        "        {\n"
        "            let pa = m.get(&ka) orelse { return 6 }\n"
        "            if pa.* != 99 { return 7 }\n"
        "        }\n"
        "        if m.contains(&kc) { return 8 }\n"
        "        if let pmut = m.get_mut(&kb) { pmut.* = 25 } else { return 9 }\n"
        "        let removed = m.remove(&kb) orelse { return 10 }\n"
        "        if removed != 25 or m.len() != 1 or m.contains(&kb) { return 11 }\n"
        "        if not m.insert(\"beta\", 30) { return 12 }\n"
        "        var total: i64 = 0\n"
        "        for entry in m.iter() {\n"
        "            let (_, vp) = entry\n"
        "            total += vp.*\n"
        "        }\n"
        "        if total != 129 { return 13 }\n"
        "        m.clear()\n"
        "        if not m.is_empty() { return 14 }\n"
        "    }\n"
        "\n"
        "    /* Growth, rehashing, and heavy delete/re-insert churn */\n"
        "    with nums = map.HashMap[i64, i64].new() {\n"
        "        for i in 0..120 {\n"
        "            if not nums.insert(i as i64, (i as i64) * (i as i64)) { return 15 }\n"
        "        }\n"
        "        if nums.len() != 120 { return 16 }\n"
        "        for i in 0..120 {\n"
        "            if i % 2 == 0 {\n"
        "                let k: i64 = i as i64\n"
        "                let old = nums.remove(&k) orelse { return 17 }\n"
        "                if old != k * k { return 18 }\n"
        "            }\n"
        "        }\n"
        "        if nums.len() != 60 { return 19 }\n"
        "        for i in 0..120 {\n"
        "            let k: i64 = i as i64\n"
        "            if i % 2 == 0 {\n"
        "                if nums.contains(&k) { return 20 }\n"
        "            } else {\n"
        "                let vp = nums.get(&k) orelse { return 21 }\n"
        "                if vp.* != k * k { return 22 }\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "\n"
        "    /* Derived struct keys and zero-sized value set */\n"
        "    with kset = map.HashMap[Key, ()].new() {\n"
        "        let k1 = Key { a: 1, b: 2 }\n"
        "        let k2 = Key { a: 3, b: 4 }\n"
        "        let _ = kset.insert(k1, ())\n"
        "        if not kset.contains(&k1) or kset.contains(&k2) { return 23 }\n"
        "    }\n"
        "\n"
        "    /* Owning values (ByteBuf): replace, remove, and deinit without leaking */\n"
        "    with owned = map.HashMap[str, vec.ByteBuf].new() {\n"
        "        var b1 = vec.ByteBuf.new()\n"
        "        let _ = b1.push_str(\"first\")\n"
        "        let _ = owned.insert(\"k\", b1)\n"
        "        var b2 = vec.ByteBuf.new()\n"
        "        let _ = b2.push_str(\"second\")\n"
        "        let _ = owned.insert(\"k\", b2)\n"
        "        let k = \"k\"\n"
        "        {\n"
        "            let got = owned.get(&k) orelse { return 24 }\n"
        "            if got.as_str() != \"second\" { return 25 }\n"
        "        }\n"
        "        var b3 = vec.ByteBuf.new()\n"
        "        let _ = b3.push_str(\"third\")\n"
        "        let _ = owned.insert(\"k2\", b3)\n"
        "        if let taken = owned.remove(&k) {\n"
        "            if taken.as_str() != \"second\" { taken.deinit(); return 26 }\n"
        "            taken.deinit()\n"
        "        } else { return 27 }\n"
        "    }\n"
        "    return 0\n"
        "}\n", "", NULL));
}

/* --- std.sort (binary_search) and std.soa --- */

static void test_std_sort_and_soa_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, std_run_both(ctx, "sort_soa",
        "import std.sort as sort\n"
        "import std.soa as soa\n"
        "import std.mem as mem\n"
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    var xs: [7]i64 = [40, 10, 50, 20, 30, 20, 60]\n"
        "    sort.sort(xs[..])\n"
        "    if not sort.is_sorted(xs[..]) { return 1 }\n"
        "    let k30: i64 = 30\n"
        "    let k20: i64 = 20\n"
        "    let k25: i64 = 25\n"
        "    let k99: i64 = 99\n"
        "    let i30 = sort.binary_search(xs[..], &k30) orelse { return 2 }\n"
        "    if xs[i30] != 30 { return 3 }\n"
        "    if sort.binary_search(xs[..], &k25) != null { return 4 }\n"
        "    if sort.binary_search(xs[..], &k99) != null { return 5 }\n"
        "    if sort.lower_bound(xs[..], &k20) != 1 { return 6 }\n"
        "    if sort.lower_bound(xs[..], &k25) != 3 { return 7 }\n"
        "    if sort.lower_bound(xs[..], &k99) != 7 { return 8 }\n"
        "\n"
        "    var words: [4]str = [\"pear\", \"apple\", \"orange\", \"banana\"]\n"
        "    sort.sort(words[..])\n"
        "    let target = \"orange\"\n"
        "    let wi = sort.binary_search(words[..], &target) orelse { return 9 }\n"
        "    if wi != 2 { return 10 }\n"
        "\n"
        "    with pts = soa.Soa2[i64, f64].new() {\n"
        "        let _ = pts.push(10, 1.5)\n"
        "        let _ = pts.push(20, 2.5)\n"
        "        let _ = pts.push(30, 3.5)\n"
        "        if pts.len() != 3 { return 11 }\n"
        "        {\n"
        "            let a_slice = pts.as_a()\n"
        "            let b_slice = pts.as_b()\n"
        "            if a_slice[0] + a_slice[1] + a_slice[2] != 60 { return 12 }\n"
        "            if b_slice[1] != 2.5 { return 13 }\n"
        "        }\n"
        "        {\n"
        "            let bm = pts.as_b_mut()\n"
        "            bm[0] = 9.5\n"
        "        }\n"
        "        {\n"
        "            let (pa, pb) = pts.get(0) orelse { return 14 }\n"
        "            if pa.* != 10 or pb.* != 9.5 { return 15 }\n"
        "        }\n"
        "        let (la, lb) = pts.pop() orelse { return 16 }\n"
        "        if la != 30 or lb != 3.5 or pts.len() != 2 { return 17 }\n"
        "    }\n"
        "\n"
        "    with arena = mem.Arena.new(4096) {\n"
        "        with entities = soa.Soa3[i32, f64, vec.ByteBuf].new_in(&arena) {\n"
        "            var n1 = vec.ByteBuf.new()\n"
        "            let _ = n1.push_str(\"hero\")\n"
        "            var n2 = vec.ByteBuf.new()\n"
        "            let _ = n2.push_str(\"slime\")\n"
        "            let _ = entities.push(1, 100.0, n1)\n"
        "            let _ = entities.push(2, 25.0, n2)\n"
        "            if entities.len() != 2 { return 18 }\n"
        "            let (id, hp, name) = entities.get(1) orelse { return 19 }\n"
        "            if id.* != 2 or hp.* != 25.0 or name.as_str() != \"slime\" { return 20 }\n"
        "        }\n"
        "    }\n"
        "    return 0\n"
        "}\n", "", NULL));
}

/* --- std.str --- */

static void test_std_str_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, std_run_both(ctx, "str",
        "import std.str as strings\n"
        "fn main() -> i32 {\n"
        "    if (strings.find(\"hello world world\", \"world\") orelse 99) != 6 { return 1 }\n"
        "    if (strings.rfind(\"hello world world\", \"world\") orelse 99) != 12 { return 2 }\n"
        "    if strings.find(\"abc\", \"xyz\") != null { return 3 }\n"
        "    if not strings.contains(\"octopus\", \"top\") or strings.contains(\"octopus\", \"cat\") { return 4 }\n"
        "    if strings.trim(\"  \\t\\nhello world\\r\\n \") != \"hello world\" { return 5 }\n"
        "    if strings.trim_start(\"  abc \") != \"abc \" { return 6 }\n"
        "    if strings.trim_end(\"  abc \") != \"  abc\" { return 7 }\n"
        "    if strings.trim(\"   \") != \"\" { return 8 }\n"
        "\n"
        "    var scount: usize = 0\n"
        "    var total_len: usize = 0\n"
        "    for part in strings.split(\"a::bb::::ccc\", \"::\") {\n"
        "        if scount == 0 and part != \"a\" { return 9 }\n"
        "        if scount == 1 and part != \"bb\" { return 10 }\n"
        "        if scount == 2 and part != \"\" { return 11 }\n"
        "        if scount == 3 and part != \"ccc\" { return 12 }\n"
        "        scount += 1\n"
        "        total_len += part.len\n"
        "    }\n"
        "    if scount != 4 or total_len != 6 { return 13 }\n"
        "\n"
        "    var bcount: usize = 0\n"
        "    for part in strings.split_byte(\"x,y,\", ',') {\n"
        "        if bcount == 0 and part != \"x\" { return 14 }\n"
        "        if bcount == 1 and part != \"y\" { return 15 }\n"
        "        if bcount == 2 and part != \"\" { return 16 }\n"
        "        bcount += 1\n"
        "    }\n"
        "    if bcount != 3 { return 17 }\n"
        "\n"
        "    var lcount: usize = 0\n"
        "    for line in strings.lines(\"one\\r\\ntwo\\nthree\\n\") {\n"
        "        if lcount == 0 and line != \"one\" { return 18 }\n"
        "        if lcount == 1 and line != \"two\" { return 19 }\n"
        "        if lcount == 2 and line != \"three\" { return 20 }\n"
        "        lcount += 1\n"
        "    }\n"
        "    if lcount != 3 { return 21 }\n"
        "\n"
        "    /* UTF-8: 'A' (1B), U+00E9 'e-acute' (2B), U+20AC euro (3B), U+1F419 octopus (4B) */\n"
        "    let utf8_bytes: [10]u8 = [0x41, 0xC3, 0xA9, 0xE2, 0x82, 0xAC, 0xF0, 0x9F, 0x90, 0x99]\n"
        "    if not strings.is_valid_utf8(&utf8_bytes) { return 22 }\n"
        "    let bad_overlong: [2]u8 = [0xC0, 0xAF]\n"
        "    let bad_surrogate: [3]u8 = [0xED, 0xA0, 0x80]\n"
        "    let bad_trunc: [2]u8 = [0xE2, 0x82]\n"
        "    if strings.is_valid_utf8(&bad_overlong) { return 23 }\n"
        "    if strings.is_valid_utf8(&bad_surrogate) { return 24 }\n"
        "    if strings.is_valid_utf8(&bad_trunc) { return 25 }\n"
        "    let s = unsafe { utf8_bytes[..] as str }\n"
        "    if strings.char_count(s) != 4 { return 26 }\n"
        "    var cps: [4]u32 = [0; 4]\n"
        "    var ci: usize = 0\n"
        "    for cp in strings.chars(s) {\n"
        "        cps[ci] = cp\n"
        "        ci += 1\n"
        "    }\n"
        "    if cps[0] != 0x41 or cps[1] != 0xE9 or cps[2] != 0x20AC or cps[3] != 0x1F419 { return 27 }\n"
        "\n"
        "    with sb = strings.StringBuilder.new() {\n"
        "        let _ = sb.push_str(\"hello\")\n"
        "        let _ = sb.push(' ')\n"
        "        let _ = sb.push_str(\"world\")\n"
        "        if sb.as_str() != \"hello world\" { return 28 }\n"
        "    }\n"
        "    return 0\n"
        "}\n", "", NULL));
}

/* --- std.testing and `oc test -k <filter>` --- */

static void test_std_testing_and_filter(OcTestCtx *ctx) {
    const char *src =
        "import std.testing as t\n"
        "error CalcErr { DivZero }\n"
        "fn safe_div(a: i32, b: i32) -> i32 ! CalcErr {\n"
        "    if b == 0 { return CalcErr.DivZero }\n"
        "    return a / b\n"
        "}\n"
        "@test\n"
        "fn math_passes() {\n"
        "    t.expect(2 + 2 == 4)\n"
        "    t.expect_true(true)\n"
        "    t.expect_false(false)\n"
        "    t.expect_eq(6 * 7, 42)\n"
        "    t.expect_ne(1, 2)\n"
        "    t.expect_eq_fmt(100 as i64, 100 as i64)\n"
        "    t.expect_str_eq(\"oct\", \"oct\")\n"
        "    let none: ?i32 = null\n"
        "    t.expect_null(none)\n"
        "    let some: ?i32 = 9\n"
        "    t.expect_eq(t.expect_some(some), 9)\n"
        "    let ok_v: !i32 = safe_div(10, 2)\n"
        "    t.expect_eq(t.expect_ok(ok_v), 5)\n"
        "    let err_v: !i32 = safe_div(10, 0)\n"
        "    let e = t.expect_err(err_v)\n"
        "    t.expect_str_eq(@error_name(e), \"DivZero\")\n"
        "}\n"
        "@test\n"
        "fn intentional_fail() {\n"
        "    t.expect_eq_fmt(1 as i32, 2 as i32)\n"
        "}\n";
    const char *path = "oc_std_testing_sample.oct";
    OC_EXPECT(ctx, write_file(path, src));

    /* With `-k math`, only `math_passes` runs -> exit 0 */
    char inc_flag[] = "-I";
    char inc_dir[] = OC_SOURCE_DIR;
    char k_flag[] = "-k";
    char k_math[] = "math";
    char k_fail[] = "intentional";
    char file_arg[] = "oc_std_testing_sample.oct";

    char *argv_pass[5] = { inc_flag, inc_dir, k_flag, k_math, file_arg };
    OC_EXPECT_EQ_U64(ctx, (uint64_t)oc_cmd_test(5, argv_pass), 0u);

    /* With `-k intentional`, `intentional_fail` runs and panics -> exit 1 */
    char *argv_fail[5] = { inc_flag, inc_dir, k_flag, k_fail, file_arg };
    OC_EXPECT_EQ_U64(ctx, (uint64_t)oc_cmd_test(5, argv_fail), 1u);

    remove(path);
}

void oc_register_std_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "std.allocators_e2e", test_std_allocators_e2e);
    oc_run_test(ctx, "std.fs_and_io_e2e", test_std_fs_and_io_e2e);
    oc_run_test(ctx, "std.process_and_dirs_e2e", test_std_process_and_dirs_e2e);
    oc_run_test(ctx, "std.fmt_e2e", test_std_fmt_e2e);
    oc_run_test(ctx, "std.map_e2e", test_std_map_e2e);
    oc_run_test(ctx, "std.sort_and_soa_e2e", test_std_sort_and_soa_e2e);
    oc_run_test(ctx, "std.str_e2e", test_std_str_e2e);
    oc_run_test(ctx, "std.testing_and_filter", test_std_testing_and_filter);
}
