#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700 /* symlink() under strict -std=c11 */
#endif

#include "backend/driver.h"
#include "backend/target.h"
#include "backend/x64_codegen.h"
#include "common/diag.h"
#include "common/fs.h"
#include "common/str.h"
#include "frontend/loader.h"
#include "ir/ir.h"
#include "ir/ir_lower.h"
#include "ir/ir_opt.h"
#include "sema/sema.h"
#include "test_harness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <direct.h>
#define OC_MKDIR(p) _mkdir(p)
#define OC_RMDIR(p) _rmdir(p)
#else
#include <sys/stat.h>
#include <unistd.h>
#define OC_MKDIR(p) mkdir((p), 0755)
#define OC_RMDIR(p) rmdir(p)
#endif

#ifndef OC_SOURCE_DIR
#define OC_SOURCE_DIR "."
#endif

static int decode_status(int raw_status) {
#if defined(_WIN32)
    return raw_status;
#else
    return (raw_status >> 8) & 0xFF;
#endif
}

static bool write_temp_file(const char *path, const char *content) {
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) return false;
    size_t len = strlen(content);
    bool ok = (fwrite(content, 1u, len, fp) == len);
    fclose(fp);
    return ok;
}

static bool build_and_run_program(const char *name, const char *entry_path,
                                  const char *const *search_paths, size_t search_count,
                                  OcOptLevel opt, int *out_exit, OcStrBuf *out_stdout) {
    OcDiagEngine diag;
    oc_diag_init(&diag);

    OcLoadOptions lopts = {
        .search_paths = search_paths,
        .search_path_count = search_count
    };
    OcProgram prog;
    bool loaded = oc_program_load(entry_path, &lopts, &diag, &prog);

    OcSemaResult sema;
    memset(&sema, 0, sizeof(sema));
    bool ran_sema = false;
    if (loaded && !oc_diag_has_errors(&diag)) {
        oc_sema_analyze_program(&prog, &diag, &sema);
        ran_sema = true;
    }

    OcIrModule ir;
    memset(&ir, 0, sizeof(ir));
    bool ran_ir = false;
    if (ran_sema && !oc_diag_has_errors(&diag)) {
        if (oc_ir_lower_program(&prog, &sema, &diag, &ir)) {
            oc_ir_optimize_module(&ir, opt, NULL, &diag);
        }
        ran_ir = true;
    }

    OcTargetKind host = oc_target_host_default();
    const OcTargetInfo *tinfo = oc_target_info(host);
    OcStrBuf asm_buf;
    oc_strbuf_init(&asm_buf);
    bool ok = false;

    if (ran_ir && !oc_diag_has_errors(&diag)) {
        ok = oc_x64_emit_module(&ir, host, &asm_buf, NULL, &diag);
    }

    if (!ok || oc_diag_has_errors(&diag)) {
        oc_diag_print_all(&diag, stderr);
        ok = false;
        goto cleanup;
    }

    OcStrBuf exe_path, out_file, cmd;
    oc_strbuf_init(&exe_path);
    oc_strbuf_init(&out_file);
    oc_strbuf_init(&cmd);

    oc_strbuf_push_fmt(&exe_path, "oc_mod_e2e_%s_O%d%s", name, (int)opt, tinfo->exe_ext);
    oc_strbuf_push_fmt(&out_file, "oc_mod_e2e_%s_O%d.stdout.txt", name, (int)opt);

    ok = oc_backend_assemble_and_link(oc_strbuf_as_str(&asm_buf), host,
                                      oc_strbuf_cstr(&exe_path), false, &diag);
    if (!ok) {
        oc_diag_print_all(&diag, stderr);
        goto cleanup_files;
    }

#if defined(_WIN32)
    oc_strbuf_push_fmt(&cmd, ".\\%s > \"%s\" 2>&1", oc_strbuf_cstr(&exe_path), oc_strbuf_cstr(&out_file));
#else
    oc_strbuf_push_fmt(&cmd, "./%s > \"%s\" 2>&1", oc_strbuf_cstr(&exe_path), oc_strbuf_cstr(&out_file));
#endif

    int raw = system(oc_strbuf_cstr(&cmd));
    if (out_exit != NULL) {
        *out_exit = decode_status(raw);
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

cleanup_files:
    remove(oc_strbuf_cstr(&exe_path));
    remove(oc_strbuf_cstr(&out_file));
    oc_strbuf_free(&exe_path);
    oc_strbuf_free(&out_file);
    oc_strbuf_free(&cmd);

cleanup:
    oc_strbuf_free(&asm_buf);
    if (ran_ir) oc_ir_module_destroy(&ir);
    if (ran_sema) oc_sema_result_destroy(&sema);
    oc_program_destroy(&prog);
    oc_diag_destroy(&diag);
    return ok;
}

static void test_systems_primitives_e2e(OcTestCtx *ctx) {
    const char *src =
        "@packed\n"
        "struct PackedHdr {\n"
        "    tag: u8,\n"
        "    val: u32,\n"
        "}\n"
        "@align(16)\n"
        "struct AlignedVec {\n"
        "    x: i64,\n"
        "    y: i64,\n"
        "}\n"
        "struct Triple {\n"
        "    a: i64,\n"
        "    b: i64,\n"
        "    c: i64,\n"
        "    fn sum(self) -> i64 {\n"
        "        return self.a + self.b + self.c\n"
        "    }\n"
        "}\n"
        "fn make_triple(x: i64) -> Triple {\n"
        "    return Triple { a: x, b: x * 2, c: x * 3 }\n"
        "}\n"
        "enum Shape {\n"
        "    Circle(i64),\n"
        "    Rect(i64, i64),\n"
        "}\n"
        "fn area_score(sh: Shape) -> i64 {\n"
        "    match sh {\n"
        "        Shape.Circle(r) => { return r * r * 3 }\n"
        "        Shape.Rect(w, h) => { return w * h }\n"
        "    }\n"
        "    return 0\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    if sizeof(PackedHdr) != 5 { return 1 }\n"
        "    if alignof(PackedHdr) != 1 { return 2 }\n"
        "    if sizeof(AlignedVec) != 16 { return 3 }\n"
        "    if alignof(AlignedVec) != 16 { return 4 }\n"
        "    if sizeof(Triple) != 24 { return 5 }\n"
        "\n"
        "    let t: Triple = make_triple(7)\n"
        "    if t.sum() != 42 { return 6 }\n"
        "\n"
        "    var arr: [5]i64 = [10, 20, 30, 40, 50]\n"
        "    let sub: []i64 = arr[1..4]\n"
        "    if sub.len != 3 { return 7 }\n"
        "    if sub[0] + sub[1] + sub[2] != 90 { return 8 }\n"
        "    let sub2: []i64 = sub[1..3]\n"
        "    if sub2.len != 2 or sub2[0] != 30 or sub2[1] != 40 { return 9 }\n"
        "\n"
        "    let greeting: str = \"hello octopus\"\n"
        "    let word: str = greeting[6..13]\n"
        "    if word.len != 7 or word[0] != 'o' or word[6] != 's' { return 10 }\n"
        "    let bytes: []u8 = word as []u8\n"
        "    if bytes.len != 7 or bytes[1] != 'c' { return 11 }\n"
        "    var roundtrip: str = \"\"\n"
        "    unsafe {\n"
        "        roundtrip = bytes as str\n"
        "    }\n"
        "    if roundtrip.len != 7 or roundtrip[2] != 't' { return 12 }\n"
        "\n"
        "    let s1 = Shape.Circle(4)\n"
        "    let s2 = Shape.Rect(5, 6)\n"
        "    if area_score(s1) != 48 or area_score(s2) != 30 { return 13 }\n"
        "    return 0\n"
        "}\n";

    const char *path = "oc_mod_sysprim.oct";
    OC_EXPECT(ctx, write_temp_file(path, src));

    int exit_o0 = -1, exit_o1 = -1;
    OC_EXPECT(ctx, build_and_run_program("sysprim", path, NULL, 0u, OC_OPT_O0, &exit_o0, NULL));
    OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_o0, 0u);
    OC_EXPECT(ctx, build_and_run_program("sysprim", path, NULL, 0u, OC_OPT_O1, &exit_o1, NULL));
    OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_o1, 0u);

    remove(path);
}

static bool expect_sema_error_contains(const char *code, const char *needle) {
    const char *path = "oc_mod_sema_neg.oct";
    if (!write_temp_file(path, code)) return false;

    const char *spaths[1] = { OC_SOURCE_DIR };
    OcLoadOptions lopts = { .search_paths = spaths, .search_path_count = 1u };
    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcProgram prog;
    bool loaded = oc_program_load(path, &lopts, &diag, &prog);

    OcSemaResult sema;
    memset(&sema, 0, sizeof(sema));
    bool ran_sema = false;
    if (loaded && !oc_diag_has_errors(&diag)) {
        oc_sema_analyze_program(&prog, &diag, &sema);
        ran_sema = true;
    }

    bool found = false;
    if (oc_diag_has_errors(&diag)) {
        for (size_t i = 0; i < diag.count; i++) {
            if (diag.items[i].severity == OC_DIAG_ERROR &&
                strstr(diag.items[i].message, needle) != NULL) {
                found = true;
                break;
            }
        }
    }

    if (ran_sema) oc_sema_result_destroy(&sema);
    oc_program_destroy(&prog);
    oc_diag_destroy(&diag);
    remove(path);
    return found;
}

static void test_scoped_arena_escape_rejected(OcTestCtx *ctx) {
    /* Case 1: returning a slice allocated from a `with` arena */
    const char *escape_return =
        "import std.mem as mem\n"
        "fn bad() -> ?[]mut u8 {\n"
        "    with arena = mem.Arena.new(256) {\n"
        "        let buf = arena.alloc_bytes(32)\n"
        "        return buf\n"
        "    }\n"
        "    return null\n"
        "}\n";
    OC_EXPECT(ctx, expect_sema_error_contains(escape_return, "scoped arena"));

    /* Case 2: assigning an unwrapped arena slice into an outer variable */
    const char *escape_outer =
        "import std.mem as mem\n"
        "fn bad() -> usize {\n"
        "    var leaked: str = \"\"\n"
        "    with arena = mem.Arena.new(256) {\n"
        "        if let copy = arena.alloc_str_copy(\"temp\") {\n"
        "            leaked = copy\n"
        "        }\n"
        "    }\n"
        "    return leaked.len\n"
        "}\n";
    OC_EXPECT(ctx, expect_sema_error_contains(escape_outer, "scoped arena"));

    /* Case 3: escaping through an out-pointer parameter */
    const char *escape_ptr =
        "import std.mem as mem\n"
        "fn bad(out: *mut ?[]mut u8) {\n"
        "    with arena = mem.Arena.new(256) {\n"
        "        out.* = arena.alloc_bytes(16)\n"
        "    }\n"
        "}\n";
    OC_EXPECT(ctx, expect_sema_error_contains(escape_ptr, "scoped arena"));
}

static void test_scoped_with_deinit_e2e(OcTestCtx *ctx) {
    const char *src =
        "struct Guard {\n"
        "    counter: *mut i64,\n"
        "    delta: i64,\n"
        "    fn new(c: *mut i64, d: i64) -> Guard {\n"
        "        return Guard { counter: c, delta: d }\n"
        "    }\n"
        "    fn deinit(take self) {\n"
        "        self.counter.* = self.counter.* + self.delta\n"
        "    }\n"
        "}\n"
        "fn early_exit(c: *mut i64) -> i64 {\n"
        "    with g1 = Guard.new(c, 10) {\n"
        "        with g2 = Guard.new(c, 100) {\n"
        "            return 7\n"
        "        }\n"
        "    }\n"
        "    return 0\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    var count: i64 = 0\n"
        "    with g = Guard.new(&mut count, 1) {\n"
        "        if count != 0 { return 1 }\n"
        "    }\n"
        "    if count != 1 { return 2 }\n"
        "    let r = early_exit(&mut count)\n"
        "    if r != 7 { return 3 }\n"
        "    if count != 111 { return 4 }\n"
        "    for i in 0..5 {\n"
        "        with lg = Guard.new(&mut count, 1000) {\n"
        "            if i == 2 {\n"
        "                break\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    if count != 3111 { return 5 }\n"
        "    return 0\n"
        "}\n";

    const char *path = "oc_mod_with_deinit.oct";
    OC_EXPECT(ctx, write_temp_file(path, src));

    int exit_o0 = -1, exit_o1 = -1;
    OC_EXPECT(ctx, build_and_run_program("with_deinit", path, NULL, 0u, OC_OPT_O0, &exit_o0, NULL));
    OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_o0, 0u);
    OC_EXPECT(ctx, build_and_run_program("with_deinit", path, NULL, 0u, OC_OPT_O1, &exit_o1, NULL));
    OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_o1, 0u);

    remove(path);
}

static void test_c_ffi_e2e(OcTestCtx *ctx) {
#if defined(_WIN32)
    const char *src =
        "extern \"C\" fn malloc(size: usize) -> ?[*]mut u8\n"
        "extern \"C\" fn free(ptr: ?[*]mut u8)\n"
        "extern \"C\" fn strlen(s: [*]u8) -> usize\n"
        "extern \"C\" fn GetCurrentProcessId() -> u32\n"
        "fn main() -> i32 {\n"
        "    var pid: u32 = 0\n"
        "    var slen: usize = 0\n"
        "    let msg = \"octopus-ffi\"\n"
        "    unsafe {\n"
        "        pid = GetCurrentProcessId()\n"
        "        slen = strlen(msg.ptr)\n"
        "    }\n"
        "    if pid == 0 { return 1 }\n"
        "    if slen != 11 { return 2 }\n"
        "    var raw: ?[*]mut u8 = null\n"
        "    unsafe { raw = malloc(64) }\n"
        "    if let p = raw {\n"
        "        unsafe {\n"
        "            p[0] = 65\n"
        "            p[1] = 66\n"
        "            p[2] = 0\n"
        "            let clen = strlen(p as [*]u8)\n"
        "            free(p)\n"
        "            if clen != 2 { return 3 }\n"
        "        }\n"
        "        return 0\n"
        "    }\n"
        "    return 4\n"
        "}\n";
#else
    const char *src =
        "extern \"C\" fn malloc(size: usize) -> ?[*]mut u8\n"
        "extern \"C\" fn free(ptr: ?[*]mut u8)\n"
        "extern \"C\" fn strlen(s: [*]u8) -> usize\n"
        "extern \"C\" fn getpid() -> i32\n"
        "fn main() -> i32 {\n"
        "    var pid: i32 = 0\n"
        "    var slen: usize = 0\n"
        "    let msg = \"octopus-ffi\"\n"
        "    unsafe {\n"
        "        pid = getpid()\n"
        "        slen = strlen(msg.ptr)\n"
        "    }\n"
        "    if pid <= 0 { return 1 }\n"
        "    if slen != 11 { return 2 }\n"
        "    var raw: ?[*]mut u8 = null\n"
        "    unsafe { raw = malloc(64) }\n"
        "    if let p = raw {\n"
        "        unsafe {\n"
        "            p[0] = 65\n"
        "            p[1] = 66\n"
        "            p[2] = 0\n"
        "            let clen = strlen(p as [*]u8)\n"
        "            free(p)\n"
        "            if clen != 2 { return 3 }\n"
        "        }\n"
        "        return 0\n"
        "    }\n"
        "    return 4\n"
        "}\n";
#endif

    const char *path = "oc_mod_ffi.oct";
    OC_EXPECT(ctx, write_temp_file(path, src));

    int exit_o0 = -1, exit_o1 = -1;
    OC_EXPECT(ctx, build_and_run_program("ffi", path, NULL, 0u, OC_OPT_O0, &exit_o0, NULL));
    OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_o0, 0u);
    OC_EXPECT(ctx, build_and_run_program("ffi", path, NULL, 0u, OC_OPT_O1, &exit_o1, NULL));
    OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_o1, 0u);

    remove(path);
}

static bool expect_sema_ok(const char *code) {
    const char *path = "oc_mod_sema_pos.oct";
    if (!write_temp_file(path, code)) return false;
    const char *spaths[1] = { OC_SOURCE_DIR };
    OcLoadOptions lopts = { .search_paths = spaths, .search_path_count = 1u };
    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcProgram prog;
    bool ok = oc_program_load(path, &lopts, &diag, &prog) && !oc_diag_has_errors(&diag);
    OcSemaResult sema;
    memset(&sema, 0, sizeof(sema));
    if (ok) {
        ok = oc_sema_analyze_program(&prog, &diag, &sema) && !oc_diag_has_errors(&diag);
        oc_sema_result_destroy(&sema);
    }
    if (!ok) oc_diag_print_all(&diag, stderr);
    oc_program_destroy(&prog);
    oc_diag_destroy(&diag);
    remove(path);
    return ok;
}

/* Borrows survive being passed through calls, struct values and field stores; private
 * struct members stay private across modules. */
static void test_borrows_through_values_and_privacy(OcTestCtx *ctx) {
    /* A struct returned from a call keeps the receiver borrowed (use-after-free otherwise) */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "struct View { s: []i64 }\n"
        "fn wrap(s: []i64) -> View { return View { s: s } }\n"
        "fn main() -> i32 {\n"
        "    var v = vec.VecI64.new()\n"
        "    let _ = v.push(7)\n"
        "    let w = wrap(v.as_slice())\n"
        "    v.deinit()\n"
        "    return w.s[0] as i32\n"
        "}\n",
        "holds a shared borrow"));
    /* ... also through a struct literal and a field store */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "struct View { s: []i64 }\n"
        "fn main() -> i32 {\n"
        "    var v = vec.VecI64.new()\n"
        "    var w = View { s: [] }\n"
        "    w.s = v.as_slice()\n"
        "    let _ = v.push(1)\n"
        "    return w.s.len as i32\n"
        "}\n",
        "holds a shared borrow"));
    /* Argument borrowed from the mutably borrowed receiver in the same call */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() -> i32 {\n"
        "    var b = vec.ByteBuf.new()\n"
        "    let _ = b.push_str(b.as_str())\n"
        "    return 0\n"
        "}\n",
        "both mutably and immutably in the same call"));
    /* A borrow of a local returned inside a struct */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct View { s: []i64 }\n"
        "fn wrap(s: []i64) -> View { return View { s: s } }\n"
        "fn make() -> View {\n"
        "    var arr: [4]i64 = [1, 2, 3, 4]\n"
        "    return wrap(arr[0..4])\n"
        "}\n"
        "fn main() -> i32 { return make().s[0] as i32 }\n",
        "does not outlive function"));
    /* `take self` is by-value: a reference into its inline storage can't be returned */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct View { s: []i64 }\n"
        "fn wrap(s: []i64) -> View { return View { s: s } }\n"
        "struct Buf {\n"
        "    arr: [4]i64,\n"
        "    pub fn view(take self) -> View { return wrap(self.arr[0..4]) }\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let b = Buf { arr: [1, 2, 3, 4] }\n"
        "    return b.view().s[0] as i32\n"
        "}\n",
        "does not outlive function"));
    /* Plain `self` borrows the caller: returning a view is valid, and keeps `b` borrowed */
    OC_EXPECT(ctx, expect_sema_ok(
        "struct View { s: []i64 }\n"
        "fn wrap(s: []i64) -> View { return View { s: s } }\n"
        "struct Buf {\n"
        "    arr: [4]i64,\n"
        "    pub fn view(self) -> View { return wrap(self.arr[0..4]) }\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let b = Buf { arr: [1, 2, 3, 4] }\n"
        "    return b.view().s[0] as i32\n"
        "}\n"));
    /* Arena: reset while an allocation is in use */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.mem\n"
        "fn main() -> i32 {\n"
        "    with ar = mem.Arena.new(64) {\n"
        "        if let a = ar.alloc_i64(2) {\n"
        "            ar.reset()\n"
        "            return a[0] as i32\n"
        "        }\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "holds a shared borrow"));
    /* ...while any number of allocations may be live together, and a borrow ends with its block */
    OC_EXPECT(ctx, expect_sema_ok(
        "import std.mem\n"
        "import std.vec\n"
        "fn main() -> i32 {\n"
        "    var r: i64 = 0\n"
        "    with ar = mem.Arena.new(64) {\n"
        "        if let a = ar.alloc_i64(2) {\n"
        "            if let b = ar.alloc_i64(2) {\n"
        "                a[0] = 1\n"
        "                b[0] = 2\n"
        "                r = a[0] + b[0]\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    var v = vec.VecI64.new()\n"
        "    {\n"
        "        let s = v.as_slice()\n"
        "        r = r + (s.len as i64)\n"
        "    }\n"
        "    let _ = v.push(r)\n"
        "    v.deinit()\n"
        "    return r as i32\n"
        "}\n"));

    /* Privacy: fields and methods without `pub` are module-private */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() -> i32 {\n"
        "    var v = vec.VecI64.new()\n"
        "    v.len = 100000\n"
        "    return 0\n"
        "}\n",
        "field 'len' of struct 'Vec[i64]' is private"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.mem\n"
        "fn main() -> i32 {\n"
        "    let a = mem.Arena { block: null, capacity: 99 }\n"
        "    return 0\n"
        "}\n",
        "cannot construct 'Arena' outside its module"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.mem\n"
        "fn main() -> i32 {\n"
        "    with ar = mem.Arena.new(64) {\n"
        "        let _ = ar.reserve(8)\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "method 'reserve' of struct 'Arena' is private"));
}

/* A panic inside an imported module names that module's file and line; inclusive ranges
 * reach the type's maximum; std parsing reports overflow as null instead of panicking. */
static void test_panic_locations_and_integer_edges(OcTestCtx *ctx) {
    (void)OC_MKDIR("oc_panicmod");
    OC_EXPECT(ctx, write_temp_file("oc_panicmod/lib.oct",
        "// helper module\n"
        "pub fn bump(x: u8) -> u8 { return x + 1 }\n"));
    OC_EXPECT(ctx, write_temp_file("oc_panicmod_main.oct",
        "import oc_panicmod.lib as lib\n"
        "fn main() -> i32 { return lib.bump(255) as i32 }\n"));
    OC_EXPECT(ctx, write_temp_file("oc_edges_main.oct",
        "import std.str as strings\n"
        "fn main() -> i32 {\n"
        "    var n: u32 = 0\n"
        "    for i in (250 as u8)..=(255 as u8) { n = n + (i as u32) }\n"
        "    if n != 1515 { return 1 }\n"
        "    var steps: i64 = 0\n"
        "    for j in (9223372036854775805 as i64)..=(9223372036854775807 as i64) { steps = steps + 1 }\n"
        "    if steps != 3 { return 2 }\n"
        "    if strings.parse_u64(\"18446744073709551615\") != 18446744073709551615 { return 3 }\n"
        "    if strings.parse_u64(\"18446744073709551616\") != null { return 4 }\n"
        "    if strings.parse_i64(\"-9223372036854775808\") != (-9223372036854775807 - 1) { return 5 }\n"
        "    if strings.parse_i64(\"9223372036854775808\") != null { return 6 }\n"
        "    if strings.parse_i64(\"99999999999999999999999\") != null { return 7 }\n"
        "    return 0\n"
        "}\n"));

    const char *spaths[1] = { OC_SOURCE_DIR };
    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int exit_code = -1;
        OcStrBuf out;
        oc_strbuf_init(&out);
        OC_EXPECT(ctx, build_and_run_program("panicmod", "oc_panicmod_main.oct", NULL, 0u,
                                             levels[i], &exit_code, &out));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 101u);
        if (strstr(oc_strbuf_cstr(&out), "oc_panicmod/lib.oct:2: panic: integer overflow") == NULL) {
            fprintf(stderr, "    panic output was '%s'\n", oc_strbuf_cstr(&out));
            OC_EXPECT(ctx, false);
        }
        oc_strbuf_free(&out);

        exit_code = -1;
        OC_EXPECT(ctx, build_and_run_program("edges", "oc_edges_main.oct", spaths, 1u,
                                             levels[i], &exit_code, NULL));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);
    }

    remove("oc_panicmod_main.oct");
    remove("oc_edges_main.oct");
    remove("oc_panicmod/lib.oct");
    (void)OC_RMDIR("oc_panicmod");
}

static void test_multi_file_modules_and_visibility(OcTestCtx *ctx) {
    (void)OC_MKDIR("oc_modtest_math");

    const char *vec_src =
        "pub const SCALE: i64 = 10\n"
        "fn secret_bias() -> i64 { return 3 }\n"
        "pub struct Vec2 {\n"
        "    x: i64,\n"
        "    y: i64,\n"
        "    pub fn new(x: i64, y: i64) -> Vec2 {\n"
        "        return Vec2 { x: x, y: y }\n"
        "    }\n"
        "    pub fn dot(self, other: Vec2) -> i64 {\n"
        "        return self.x * other.x + self.y * other.y\n"
        "    }\n"
        "}\n"
        "pub fn biased_dot(a: Vec2, b: Vec2) -> i64 {\n"
        "    return a.dot(b) + secret_bias()\n"
        "}\n";

    const char *main_ok_src =
        "import oc_modtest_math.vec as vec\n"
        "fn main() -> i32 {\n"
        "    let a: vec.Vec2 = vec.Vec2.new(3, 4)\n"
        "    let b: vec.Vec2 = vec.Vec2.new(2, 5)\n"
        "    let d: i64 = vec.biased_dot(a, b)\n"
        "    if d != 29 { return 1 }\n"
        "    if vec.SCALE != 10 { return 2 }\n"
        "    return 0\n"
        "}\n";

    const char *main_priv_src =
        "import oc_modtest_math.vec as vec\n"
        "fn main() -> i32 {\n"
        "    let _ = vec.secret_bias()\n"
        "    return 0\n"
        "}\n";

    OC_EXPECT(ctx, write_temp_file("oc_modtest_math/vec.oct", vec_src));
    OC_EXPECT(ctx, write_temp_file("oc_modtest_main.oct", main_ok_src));

    int exit_o1 = -1;
    OC_EXPECT(ctx, build_and_run_program("multifile", "oc_modtest_main.oct", NULL, 0u,
                                         OC_OPT_O1, &exit_o1, NULL));
    OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_o1, 0u);

    /* Private symbol access must be rejected */
    OC_EXPECT(ctx, expect_sema_error_contains(main_priv_src, "private"));

    /* Circular import detection */
    OC_EXPECT(ctx, write_temp_file("oc_modtest_cyc_a.oct", "import oc_modtest_cyc_b\nfn a() -> i32 { return 1 }\n"));
    OC_EXPECT(ctx, write_temp_file("oc_modtest_cyc_b.oct", "import oc_modtest_cyc_a\nfn b() -> i32 { return 2 }\n"));
    {
        OcDiagEngine diag;
        oc_diag_init(&diag);
        OcProgram prog;
        bool ok = oc_program_load("oc_modtest_cyc_a.oct", NULL, &diag, &prog);
        OC_EXPECT(ctx, !ok);
        bool saw_cycle = false;
        for (size_t i = 0; i < diag.count; i++) {
            if (strstr(diag.items[i].message, "circular import") != NULL) {
                saw_cycle = true;
                break;
            }
        }
        OC_EXPECT(ctx, saw_cycle);
        oc_program_destroy(&prog);
        oc_diag_destroy(&diag);
    }

    /* Missing import error */
    OC_EXPECT(ctx, expect_sema_error_contains("import nonexistent.module\nfn main() -> i32 { return 0 }\n",
                                              "could not resolve import"));

    remove("oc_modtest_cyc_a.oct");
    remove("oc_modtest_cyc_b.oct");
    remove("oc_modtest_main.oct");
    remove("oc_modtest_math/vec.oct");
    (void)OC_RMDIR("oc_modtest_math");
}

/* The same file reached through a relative path (importer-relative) and through an
 * absolute `-I` search path must load as ONE module with ONE set of types. */
static void test_module_identity_across_paths(OcTestCtx *ctx) {
    (void)OC_MKDIR("oc_modid");
    (void)OC_MKDIR("oc_modid/lib");

    OC_EXPECT(ctx, write_temp_file("oc_modid/lib/shape.oct",
        "pub struct Box {\n"
        "    v: i64,\n"
        "    pub fn new(v: i64) -> Box { return Box { v: v } }\n"
        "    pub fn inc(mut self) { self.v += 1 }\n"
        "    pub fn get(self) -> i64 { return self.v }\n"
        "}\n"));
    /* Resolves `lib.shape` via the absolute search path (not importer-relative) */
    OC_EXPECT(ctx, write_temp_file("oc_modid/lib/user.oct",
        "import lib.shape as shape\n"
        "pub fn bump(b: *mut shape.Box) { b.inc() }\n"));
    /* Resolves `lib.shape` importer-relative, i.e. through a relative path */
    OC_EXPECT(ctx, write_temp_file("oc_modid/main.oct",
        "import lib.shape as shape\n"
        "import lib.user as user\n"
        "fn main() -> i32 {\n"
        "    var b = shape.Box.new(41)\n"
        "    user.bump(&mut b)\n"
        "    if b.get() != 42 { return 1 }\n"
        "    return 0\n"
        "}\n"));

    char *abs_main = oc_fs_canonical_path("oc_modid/main.oct");
    OC_EXPECT(ctx, abs_main != NULL);
    if (abs_main != NULL) {
        size_t n = strlen(abs_main);
        while (n > 0 && abs_main[n - 1u] != '/' && abs_main[n - 1u] != '\\') n--;
        if (n > 0) abs_main[n - 1u] = '\0'; /* absolute directory of main.oct */
        const char *spaths[1] = { abs_main };
        int exit_code = -1;
        OC_EXPECT(ctx, build_and_run_program("modid", "oc_modid/main.oct", spaths, 1u,
                                             OC_OPT_O0, &exit_code, NULL));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);
        free(abs_main);
    }

    remove("oc_modid/main.oct");
    remove("oc_modid/lib/user.oct");
    remove("oc_modid/lib/shape.oct");
    (void)OC_RMDIR("oc_modid/lib");
    (void)OC_RMDIR("oc_modid");

#if defined(_WIN32)
    /* Windows file names are case-insensitive. One file reached under two module names through
     * two search paths that differ only in letter case must still be ONE module: `a.Box` and
     * `b.Box` are then the same type. Identity must come from the file system, not the text. */
    (void)OC_MKDIR("oc_modcase");
    (void)OC_MKDIR("oc_modcase/shared");
    (void)OC_MKDIR("oc_modcase/app");
    OC_EXPECT(ctx, write_temp_file("oc_modcase/shared/shape.oct",
        "pub struct Box {\n"
        "    v: i64,\n"
        "    pub fn new(v: i64) -> Box { return Box { v: v } }\n"
        "    pub fn get(self) -> i64 { return self.v }\n"
        "}\n"));
    OC_EXPECT(ctx, write_temp_file("oc_modcase/app/main.oct",
        "import shared.shape as a\n"
        "import shape as b\n"
        "fn main() -> i32 {\n"
        "    let x: a.Box = b.Box.new(7)\n"
        "    return (x.get() - 7) as i32\n"
        "}\n"));
    char *root = oc_fs_canonical_path("oc_modcase/shared/shape.oct");
    OC_EXPECT(ctx, root != NULL);
    if (root != NULL) {
        size_t n = strlen(root);
        while (n > 0 && root[n - 1u] != '\\' && root[n - 1u] != '/') n--;
        if (n > 0) root[n - 1u] = '\0'; /* .../oc_modcase/shared */
        char *shared_dir = (char *)malloc(strlen(root) + 1u);
        OC_EXPECT(ctx, shared_dir != NULL);
        if (shared_dir != NULL) {
            /* shared_dir: the `shared` directory with every letter's case swapped */
            for (size_t i = 0; root[i] != '\0'; i++) {
                char ch = root[i];
                if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
                else if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
                shared_dir[i] = ch;
            }
            shared_dir[strlen(root)] = '\0';
            n = strlen(root);
            while (n > 0 && root[n - 1u] != '\\' && root[n - 1u] != '/') n--;
            if (n > 0) root[n - 1u] = '\0'; /* .../oc_modcase */
            const char *spaths[2] = { root, shared_dir };
            int exit_code = -1;
            OC_EXPECT(ctx, build_and_run_program("modcase", "oc_modcase/app/main.oct", spaths, 2u,
                                                 OC_OPT_O0, &exit_code, NULL));
            OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);
            free(shared_dir);
        }
        free(root);
    }
    remove("oc_modcase/app/main.oct");
    remove("oc_modcase/shared/shape.oct");
    (void)OC_RMDIR("oc_modcase/app");
    (void)OC_RMDIR("oc_modcase/shared");
    (void)OC_RMDIR("oc_modcase");
#endif

    /* A file reached both directly and through a directory junction (Windows) or symlink
     * (POSIX) has two completely different lexical paths (`real/shape.oct` vs `alias/shape.oct`),
     * so identity must resolve through the filesystem to treat `a.Box` and `b.Box` as one type. */
    (void)OC_MKDIR("oc_modlink");
    (void)OC_MKDIR("oc_modlink/real");
    OC_EXPECT(ctx, write_temp_file("oc_modlink/real/shape.oct",
        "pub struct Box {\n"
        "    v: i64,\n"
        "    pub fn new(v: i64) -> Box { return Box { v: v } }\n"
        "    pub fn get(self) -> i64 { return self.v }\n"
        "}\n"));
    OC_EXPECT(ctx, write_temp_file("oc_modlink/main.oct",
        "import real.shape as a\n"
        "import alias.shape as b\n"
        "fn main() -> i32 {\n"
        "    let x: a.Box = b.Box.new(7)\n"
        "    return (x.get() - 7) as i32\n"
        "}\n"));

    bool link_created = false;
#if defined(_WIN32)
    (void)OC_RMDIR("oc_modlink/alias");
    if (system("cmd /c mklink /J oc_modlink\\alias oc_modlink\\real >NUL 2>&1") == 0) {
        link_created = true;
    } else {
        fprintf(stderr, "    note: skipping junction check (mklink /J denied by filesystem/environment)\n");
    }
#else
    (void)unlink("oc_modlink/alias");
    link_created = (symlink("real", "oc_modlink/alias") == 0);
    OC_EXPECT(ctx, link_created);
#endif

    if (link_created) {
        char *canon_real = oc_fs_canonical_path("oc_modlink/real/shape.oct");
        char *canon_alias = oc_fs_canonical_path("oc_modlink/alias/shape.oct");
        OC_EXPECT(ctx, canon_real != NULL && canon_alias != NULL);
        if (canon_real != NULL && canon_alias != NULL) {
            OC_EXPECT_STR_EQ(ctx, canon_alias, canon_real);
        }
        free(canon_real);
        free(canon_alias);

        int exit_code = -1;
        OC_EXPECT(ctx, build_and_run_program("modlink", "oc_modlink/main.oct", NULL, 0u,
                                             OC_OPT_O0, &exit_code, NULL));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);
#if defined(_WIN32)
        (void)OC_RMDIR("oc_modlink/alias");
#else
        (void)unlink("oc_modlink/alias");
#endif
    }

    remove("oc_modlink/main.oct");
    remove("oc_modlink/real/shape.oct");
    (void)OC_RMDIR("oc_modlink/real");
    (void)OC_RMDIR("oc_modlink");
}

/* Drops '\r' so expected output can be written with plain '\n' on every platform */
static void strip_cr(OcStrBuf *out) {
    size_t w = 0;
    for (size_t r = 0; r < out->len; r++) {
        if (out->data[r] != '\r') out->data[w++] = out->data[r];
    }
    out->len = w;
    if (out->data != NULL) out->data[w] = '\0';
}

/* Every kind of constant: forward references, struct / enum / error / float / fn-pointer /
 * array constants, constants of types declared later, cross-module aggregates, local
 * aggregate constants, and table lookups in a loop. */
static void test_constants_e2e(OcTestCtx *ctx) {
    (void)OC_MKDIR("oc_constmod");
    OC_EXPECT(ctx, write_temp_file("oc_constmod/tbl.oct",
        "pub struct Pair { pub a: i64, pub b: i64 }\n"
        "pub const PAIRS: [2]Pair = [Pair { a: 1, b: 2 }, Pair { a: 3, b: 4 }]\n"
        "pub const NAMES: [3]str = [\"zero\", \"one\", \"two\"]\n"
        "pub const SCALE: f64 = 2.5\n"));
    OC_EXPECT(ctx, write_temp_file("oc_const_main.oct",
        "import std.io\n"
        "import oc_constmod.tbl as tbl\n"
        "const FIRST: i64 = SECOND - 1\n"
        "const SECOND: i64 = 42\n"
        "const SIZE: usize = sizeof(Vec3)\n"
        "struct Vec3 { x: f64, y: f64, z: f64 }\n"
        "const UNIT: Vec3 = Vec3 { x: 1.0, y: 0.5, z: 0.25 }\n"
        "const TABLE: [8]u64 = [1, 3, 7, 15, 31, 63, 127, 255]\n"
        "const DOUBLED: [2]i64 = [FIRST * 2, SECOND * 2]\n"
        "enum Mode { Off, Level(i64) }\n"
        "const MODE: Mode = Mode.Level(7)\n"
        "error ParseErr { Empty, Bad }\n"
        "const ERR: ParseErr = ParseErr.Bad\n"
        "fn sq(x: i64) -> i64 { return x * x }\n"
        "const OP: fn(i64) -> i64 = sq\n"
        "const UX: f64 = UNIT.x\n"
        "const BIG: bool = UNIT.y > 0.25\n"
        "const MIX: u64 = TABLE[2] ^ TABLE[5]\n"
        "fn sum(xs: []u64) -> u64 {\n"
        "    var t: u64 = 0\n"
        "    for x in xs { t += x }\n"
        "    return t\n"
        "}\n"
        "fn pick(i: usize) -> u64 { return TABLE[i % 8] }\n"
        "fn main() -> i32 {\n"
        "    io.println_i64(FIRST)\n"
        "    io.println_u64(SIZE as u64)\n"
        "    io.println_i64((UNIT.x * 100.0 + UNIT.z * 4.0) as i64)\n"
        "    io.println_u64(sum(TABLE))\n"
        "    var acc: u64 = 0\n"
        "    for i in 0..1000 { acc = acc +% pick(i as usize) }\n"
        "    io.println_u64(acc)\n"
        "    io.println_i64(DOUBLED[0] + DOUBLED[1])\n"
        "    match MODE {\n"
        "        Mode.Off => io.println(\"off\")\n"
        "        Mode.Level(n) => io.println_i64(n)\n"
        "    }\n"
        "    if ERR == ParseErr.Bad { io.println(\"bad\") }\n"
        "    io.println_i64(OP(9))\n"
        "    io.println_bool(BIG)\n"
        "    io.println_i64((UX * 10.0) as i64)\n"
        "    io.println_i64(tbl.PAIRS[1].a + tbl.PAIRS[0].b)\n"
        "    io.println(tbl.NAMES[2])\n"
        "    io.println_i64((tbl.SCALE * 4.0) as i64)\n"
        "    const LOCAL: [2]i64 = [SECOND, 1]\n"
        "    io.println_i64(LOCAL[0] + LOCAL[1])\n"
        "    io.println_u64(MIX)\n"
        "    return 0\n"
        "}\n"));

    const char *spaths[1] = { OC_SOURCE_DIR };
    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int exit_code = -1;
        OcStrBuf out;
        oc_strbuf_init(&out);
        OC_EXPECT(ctx, build_and_run_program("consts", "oc_const_main.oct", spaths, 1u,
                                             levels[i], &exit_code, &out));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);
        strip_cr(&out);
        OC_EXPECT_STR_EQ(ctx, oc_strbuf_cstr(&out),
                         "41\n24\n101\n502\n62750\n166\n7\nbad\n81\ntrue\n10\n5\ntwo\n10\n43\n56\n");
        oc_strbuf_free(&out);
    }

    remove("oc_const_main.oct");
    remove("oc_constmod/tbl.oct");
    (void)OC_RMDIR("oc_constmod");
}

/* Constants must be compile-time constants, and slices of temporary arrays (including
 * constants, which are copied into the using function) must not outlive the function. */
static void test_constants_and_temporaries_rejected(OcTestCtx *ctx) {
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn f() -> i64 { return 3 }\n"
        "const X: i64 = f()\n"
        "fn main() -> i32 { return 0 }\n",
        "initializer of constant 'X' is not a compile-time constant"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn f() -> i64 { return 3 }\n"
        "fn main() -> i32 { const L: i64 = f(); return L as i32 }\n",
        "initializer of constant 'L' is not a compile-time constant"));
    /* Checked arithmetic on a value that isn't folded could panic at every use */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct P { x: i64 }\n"
        "const ORIGIN: P = P { x: 3 }\n"
        "const X: i64 = ORIGIN.x + 1\n"
        "fn main() -> i32 { return 0 }\n",
        "initializer of constant 'X' is not a compile-time constant"));
    /* An element read needs a constant index, so it can't panic */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "const T: [2]i64 = [1, 2]\n"
        "fn idx() -> usize { return 1 }\n"
        "const B: i64 = T[idx()]\n"
        "fn main() -> i32 { return 0 }\n",
        "initializer of constant 'B' is not a compile-time constant"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "const A: i64 = B\n"
        "const B: i64 = A\n"
        "fn main() -> i32 { return 0 }\n",
        "depends on its own value"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct S { buf: [N]u8 }\n"
        "const N: usize = sizeof(P)\n"
        "struct P { a: i64 }\n"
        "fn main() -> i32 { return 0 }\n",
        "sizeof of 'P' is needed before the members of 'P' are known"));

    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn f() -> []i64 { return [1, 2, 3] }\n"
        "fn main() -> i32 { return 0 }\n",
        "reference to a temporary array escapes the function"));
    /* (Slices of top-level constants point into static data and may escape: systems tests) */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn f() -> []i64 { let t: [3]i64 = [1, 2, 3]; let s: []i64 = t[0..2]; return s }\n"
        "fn main() -> i32 { return 0 }\n",
        "escapes"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct W { s: []i64 }\n"
        "fn f() -> W { return W { s: [1, 2, 3] } }\n"
        "fn main() -> i32 { return 0 }\n",
        "reference to a temporary array escapes the function"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn f(out: *mut []i64) { out.* = [1, 2, 3] }\n"
        "fn main() -> i32 { return 0 }\n",
        "reference to a temporary array escapes through pointer or slice assignment"));
    /* Within the function, a slice of a temporary is fine */
    OC_EXPECT(ctx, expect_sema_ok(
        "const T: [3]i64 = [4, 5, 6]\n"
        "fn f() -> i64 { let s: []i64 = T; var t: []i64 = s; return t[0] + T[2] }\n"
        "fn main() -> i32 { return f() as i32 }\n"));
}

/* Returns whether lowering `code` (no errors expected) produces a program entry point */
static bool lowered_has_main(const char *code) {
    const char *path = "oc_mod_entry.oct";
    if (!write_temp_file(path, code)) return false;
    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcLoadOptions lopts = { .search_paths = NULL, .search_path_count = 0u };
    OcProgram prog;
    bool has_main = false;
    if (oc_program_load(path, &lopts, &diag, &prog) && !oc_diag_has_errors(&diag)) {
        OcSemaResult sema;
        if (oc_sema_analyze_program(&prog, &diag, &sema)) {
            OcIrModule ir;
            memset(&ir, 0, sizeof(ir));
            if (oc_ir_lower_program(&prog, &sema, &diag, &ir)) {
                has_main = oc_ir_module_has_main(&ir);
            }
            oc_ir_module_destroy(&ir);
        }
        oc_sema_result_destroy(&sema);
    }
    oc_diag_print_all(&diag, stderr);
    oc_program_destroy(&prog);
    oc_diag_destroy(&diag);
    remove(path);
    return has_main;
}

/* `main` signatures, `fn main()` exiting with 0, closed error sets in `match`, and
 * comparison operators on types that don't define them. */
static void test_entry_point_and_error_sets(OcTestCtx *ctx) {
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main(args: [][]u8) -> i32 { return 0 }\n",
        "the parameter of the program entry point 'main' must have type '[]str', not '[][]u8'"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main(a: []str, b: i32) -> i32 { return 0 }\n",
        "takes at most one parameter"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i64 { return 0 }\n",
        "the program entry point 'main' must return 'i32' (the exit status), nothing, or an error union of those, not 'i64'"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "extern \"C\" fn main() -> i32\n",
        "the program entry point 'main' cannot be an 'extern' declaration"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main[T]() -> i32 { return 0 }\n",
        "the program entry point 'main' cannot have generic parameters"));
    OC_EXPECT(ctx, lowered_has_main("fn main() {}\n"));
    OC_EXPECT(ctx, !lowered_has_main("fn helper() -> i32 { return 1 }\n"));

    OC_EXPECT(ctx, expect_sema_error_contains(
        "error PE { Empty, Bad, Huge }\n"
        "fn f(e: PE) -> i32 {\n"
        "    match e {\n"
        "        PE.Empty => return 1\n"
        "    }\n"
        "    return 0\n"
        "}\n"
        "fn main() -> i32 { return f(PE.Bad) }\n",
        "non-exhaustive match on error set 'PE': missing PE.Bad, PE.Huge"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "error PE { Empty }\n"
        "error QE { Empty }\n"
        "fn f(e: PE) -> i32 { match e { QE.Empty => return 1 } }\n"
        "fn main() -> i32 { return f(PE.Empty) }\n",
        "pattern error set 'QE' does not match subject type 'PE'"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct P { x: i32 }\n"
        "fn main() -> i32 { let a = P { x: 1 }; if a == a { return 1 }; return 0 }\n",
        "operator '==' is not defined for struct 'P'"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i32 { if true < false { return 1 }; return 0 }\n",
        "operator '<' is not defined for type 'bool'"));

    /* Each arm must match only its own error (arms deliberately out of declaration order),
     * and a `fn main()` exits with status 0 after running its defers */
    OC_EXPECT(ctx, write_temp_file("oc_errset_main.oct",
        "import std.io\n"
        "error PE { Empty, Bad, Huge }\n"
        "fn parse(k: i32) -> i64 ! PE {\n"
        "    if k == 0 { return PE.Empty }\n"
        "    if k == 1 { return PE.Bad }\n"
        "    if k == 2 { return PE.Huge }\n"
        "    return 5\n"
        "}\n"
        "fn code(k: i32) -> i64 {\n"
        "    let v = parse(k) catch |e| {\n"
        "        match e {\n"
        "            PE.Huge => return 300\n"
        "            PE.Bad => return 200\n"
        "            PE.Empty => return 100\n"
        "        }\n"
        "    }\n"
        "    return v\n"
        "}\n"
        "fn main() {\n"
        "    defer io.println(\"done\")\n"
        "    for k in 0..4 { io.println_i64(code(k)) }\n"
        "}\n"));
    const char *spaths[1] = { OC_SOURCE_DIR };
    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int exit_code = -1;
        OcStrBuf out;
        oc_strbuf_init(&out);
        OC_EXPECT(ctx, build_and_run_program("errset", "oc_errset_main.oct", spaths, 1u,
                                             levels[i], &exit_code, &out));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);
        strip_cr(&out);
        OC_EXPECT_STR_EQ(ctx, oc_strbuf_cstr(&out), "100\n200\n300\n5\ndone\n");
        oc_strbuf_free(&out);
    }
    remove("oc_errset_main.oct");
}

static void test_std_library_e2e(OcTestCtx *ctx) {
    const char *src =
        "import std.io as io\n"
        "import std.mem as mem\n"
        "import std.str as sstr\n"
        "import std.vec as vec\n"
        "import std.fmt as fmt\n"
        "\n"
        "fn main() -> i32 {\n"
        "    // 1. Scoped Arena (`std.mem`)\n"
        "    with arena = mem.Arena.new(4096) {\n"
        "        if let buf = arena.alloc_zeroed(16) {\n"
        "            if buf.len != 16 or buf[0] != 0 or buf[15] != 0 { return 1 }\n"
        "            buf[0] = 42\n"
        "        } else {\n"
        "            return 2\n"
        "        }\n"
        "        if let nums = arena.alloc_i64(4) {\n"
        "            nums[0] = 10\n"
        "            nums[1] = 20\n"
        "            nums[2] = 30\n"
        "            nums[3] = 40\n"
        "            if nums[0] + nums[1] + nums[2] + nums[3] != 100 { return 3 }\n"
        "        } else {\n"
        "            return 4\n"
        "        }\n"
        "        if let copy = arena.alloc_str_copy(\"octopus\") {\n"
        "            if not sstr.eq(copy, \"octopus\") { return 5 }\n"
        "        } else {\n"
        "            return 6\n"
        "        }\n"
        "        if arena.used() == 0 or arena.remaining() >= 4096 { return 7 }\n"
        "        arena.reset()\n"
        "        if arena.used() != 0 { return 8 }\n"
        "    }\n"
        "\n"
        "    // 2. String utilities (`std.str`)\n"
        "    if not sstr.starts_with(\"octopus-lang\", \"octopus\") { return 10 }\n"
        "    if not sstr.ends_with(\"octopus-lang\", \"lang\") { return 11 }\n"
        "    if not sstr.contains_byte(\"octopus-lang\", '-') { return 12 }\n"
        "    if let idx = sstr.find_byte(\"octopus-lang\", '-') {\n"
        "        if idx != 7 { return 13 }\n"
        "    } else {\n"
        "        return 14\n"
        "    }\n"
        "    if let uval = sstr.parse_u64(\"12345\") {\n"
        "        if uval != 12345 { return 15 }\n"
        "    } else {\n"
        "        return 16\n"
        "    }\n"
        "    if let ival = sstr.parse_i64(\"-9876\") {\n"
        "        if ival != -9876 { return 17 }\n"
        "    } else {\n"
        "        return 18\n"
        "    }\n"
        "    if let _ = sstr.parse_u64(\"12x4\") {\n"
        "        return 19\n"
        "    }\n"
        "\n"
        "    // 3. Dynamic VecI64 (`std.vec`) with automatic `deinit`\n"
        "    var vec_sum: i64 = 0\n"
        "    with nums = vec.VecI64.new() {\n"
        "        for i in 1..=20 {\n"
        "            if not nums.push(i as i64) { return 20 }\n"
        "        }\n"
        "        if not nums.set(0, 100) { return 21 }\n"
        "        if let last = nums.pop() {\n"
        "            if last != 20 { return 22 }\n"
        "        } else {\n"
        "            return 23\n"
        "        }\n"
        "        let sl: []i64 = nums.as_slice()\n"
        "        if sl.len != 19 { return 24 }\n"
        "        for i in 0..sl.len {\n"
        "            vec_sum += sl[i]\n"
        "        }\n"
        "    }\n"
        "    // 100 + (2..=19) = 100 + 189 = 289\n"
        "    if vec_sum != 289 { return 25 }\n"
        "\n"
        "    // 4. Formatting + I/O (`std.fmt`, `std.vec.ByteBuf`, `std.io`)\n"
        "    with buf = vec.ByteBuf.new() {\n"
        "        let _ = fmt.write_str(&mut buf, \"sum=\")\n"
        "        let _ = fmt.write_i64(&mut buf, vec_sum)\n"
        "        let _ = fmt.write_str(&mut buf, \" neg=\")\n"
        "        let _ = fmt.write_i64(&mut buf, -42)\n"
        "        let _ = fmt.write_str(&mut buf, \" hex=\")\n"
        "        let _ = fmt.write_hex(&mut buf, 48879)\n"
        "        let _ = fmt.write_str(&mut buf, \" ok=\")\n"
        "        let _ = fmt.write_bool(&mut buf, true)\n"
        "        let _ = fmt.write_str(&mut buf, \" no=\")\n"
        "        let _ = fmt.write_bool(&mut buf, false)\n"
        "        io.println(buf.as_str())\n"
        "    }\n"
        "\n"
        "    // 5. Edge paths: empty and preallocated vectors, '+' signs, short copies\n"
        "    with ev = vec.VecI64.new() {\n"
        "        if ev.as_slice().len != 0 { return 30 }\n"
        "    }\n"
        "    with cv = vec.VecI64.with_capacity(3) {\n"
        "        for i in 0..10 {\n"
        "            if not cv.push(i as i64) { return 31 }\n"
        "        }\n"
        "        if cv.len() != 10 { return 32 }\n"
        "    }\n"
        "    if let pv = sstr.parse_i64(\"+42\") {\n"
        "        if pv != 42 { return 33 }\n"
        "    } else {\n"
        "        return 34\n"
        "    }\n"
        "    if let _ = sstr.parse_i64(\"+\") { return 35 }\n"
        "    var dst: [4]u8 = [0; 4]\n"
        "    let src: [6]u8 = [1, 2, 3, 4, 5, 6]\n"
        "    if mem.copy_bytes(dst[..], src[..]) != 4 or dst[3] != 4 { return 36 }\n"
        "    if mem.copy_bytes(dst[..], src[4..]) != 2 or dst[0] != 5 or dst[2] != 3 { return 37 }\n"
        "    return 0\n"
        "}\n";

    const char *path = "oc_mod_std_e2e.oct";
    OC_EXPECT(ctx, write_temp_file(path, src));

    const char *spaths[1] = { OC_SOURCE_DIR };

    for (int level = 0; level < 2; level++) {
        OcOptLevel opt = (level == 0) ? OC_OPT_O0 : OC_OPT_O1;
        int exit_code = -1;
        OcStrBuf out;
        oc_strbuf_init(&out);

        OC_EXPECT(ctx, build_and_run_program("std_all", path, spaths, 1u, opt, &exit_code, &out));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);

        /* Trim trailing CR/LF differences across platforms */
        while (out.len > 0 && (out.data[out.len - 1] == '\n' || out.data[out.len - 1] == '\r')) {
            out.len--;
            out.data[out.len] = '\0';
        }
        OC_EXPECT_STR_EQ(ctx, oc_strbuf_cstr(&out), "sum=289 neg=-42 hex=0xbeef ok=true no=false");
        oc_strbuf_free(&out);
    }

    remove(path);
}

/* `if` / `match` / blocks / `catch` blocks / `loop` used as values */
static void test_value_expressions_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, write_temp_file("oc_valexpr_main.oct",
        "import std.io\n"
        "enum Tok { Num(i64), Plus, Minus }\n"
        "error PE { Bad, Empty }\n"
        "fn parse(s: str) -> i64 ! PE {\n"
        "    if s.len == 0 { return PE.Empty }\n"
        "    if s[0] == 120 { return PE.Bad }\n"
        "    return s.len as i64\n"
        "}\n"
        "fn classify(n: i64) -> str {\n"
        "    return if n < 0 { \"neg\" } else if n == 0 { \"zero\" } else { \"pos\" }\n"
        "}\n"
        "fn tokval(t: Tok) -> i64 {\n"
        "    let v = match t {\n"
        "        Tok.Num(n) => n * 10,\n"
        "        Tok.Plus => { let a: i64 = 1; a + 1 },\n"
        "        Tok.Minus => -1,\n"
        "    }\n"
        "    return v\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let c = true\n"
        "    let x: i64 = if c { 3 } else { 4 }\n"
        "    io.println_i64(x)\n"
        "    let y: i64 = if not c { 100 } else { let t: i64 = 7; t * 2 }\n"
        "    io.println_i64(y)\n"
        "    io.println(classify(-5))\n"
        "    io.println(classify(0))\n"
        "    io.println(classify(9))\n"
        "    io.println_i64(tokval(Tok.Num(4)))\n"
        "    io.println_i64(tokval(Tok.Plus))\n"
        "    io.println_i64(tokval(Tok.Minus))\n"
        "    let b = { let p: i64 = 5; let q: i64 = 6; p * q }\n"
        "    io.println_i64(b)\n"
        "    let v = parse(\"abc\") catch |e| { io.println(\"err\"); 0 }\n"
        "    io.println_i64(v)\n"
        "    let w = parse(\"\") catch |e| {\n"
        "        let r: i64 = match e { PE.Bad => 1, PE.Empty => 2 }\n"
        "        r + 40\n"
        "    }\n"
        "    io.println_i64(w)\n"
        "    let o: ?i64 = if c { null } else { 5 }\n"
        "    io.println_i64(o orelse 77)\n"
        "    let o2 = if c { 9 as i64 } else { null }\n"
        "    io.println_i64(o2 orelse 0)\n"
        "    let z: i64 = 1 + if c { 10 } else { 20 } * 2\n"
        "    io.println_i64(z)\n"
        "    return 0\n"
        "}\n"));
    (void)OC_MKDIR("oc_valmod");
    OC_EXPECT(ctx, write_temp_file("oc_valmod/cfg.oct",
        "pub const LIMIT: i64 = 64\n"
        "pub struct Opts {\n"
        "    pub depth: i64 = LIMIT / 2,\n"
        "    pub tag: str = \"opts\",\n"
        "    pub weights: [3]i64 = [1, 2, 3],\n"
        "    pub id: i64\n"
        "}\n"));
    OC_EXPECT(ctx, write_temp_file("oc_valmix_main.oct",
        "import std.io\n"
        "import oc_valmod.cfg as cfg\n"
        "const DEF: cfg.Opts = cfg.Opts { id: 5 }\n"
        "fn clamp(x: i64, lo: i64, hi: i64) -> i64 {\n"
        "    return if x < lo { lo } else if x > hi { hi } else { x }\n"
        "}\n"
        "fn tri(n: i64) -> i64 {\n"
        "    var i: i64 = 0\n"
        "    var s: i64 = 0\n"
        "    return loop {\n"
        "        if i > n { break s }\n"
        "        s += i\n"
        "        i += 1\n"
        "    }\n"
        "}\n"
        "const T10: i64 = comptime tri(10)\n"
        "const C1: i64 = comptime clamp(500, 0, 100)\n"
        "fn pick[T](c: bool, a: T, b: T) -> T {\n"
        "    return if c { a } else { b }\n"
        "}\n"
        "fn noisy(n: i64) -> i64 {\n"
        "    let v = {\n"
        "        defer io.println(\"defer ran\")\n"
        "        io.println(\"block body\")\n"
        "        n * 3\n"
        "    }\n"
        "    io.println(\"after block\")\n"
        "    return v\n"
        "}\n"
        "fn first_neg(xs: []i64) -> ?i64 {\n"
        "    for x in xs {\n"
        "        if x < 0 { return x }\n"
        "    }\n"
        "    return null\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    io.println_i64(clamp(-5, 0, 10))\n"
        "    io.println_i64(clamp(50, 0, 10))\n"
        "    io.println_i64(T10)\n"
        "    io.println_i64(C1)\n"
        "    io.println_i64(pick[i64](false, 1, 2))\n"
        "    io.println(pick[str](true, \"yes\", \"no\"))\n"
        "    io.println_i64(noisy(4))\n"
        "    let o = cfg.Opts { id: 9, tag: \"custom\" }\n"
        "    io.println_i64(o.depth + o.id)\n"
        "    io.println(o.tag)\n"
        "    io.println_i64(o.weights[2])\n"
        "    io.println_i64(DEF.depth + DEF.id)\n"
        "    let xs: [3]i64 = [4, -2, 9]\n"
        "    let label = if let n = first_neg(xs[..]) { if n < -1 { \"very\" } else { \"slightly\" } } else { \"none\" }\n"
        "    io.println(label)\n"
        "    let u = unsafe { 11 as i64 }\n"
        "    io.println_i64(u)\n"
        "    let fallback = first_neg(xs[2..]) orelse { io.println(\"no negatives\"); 0 }\n"
        "    io.println_i64(fallback)\n"
        "    var hits: i64 = 0\n"
        "    for i in 0..10 {\n"
        "        let kind = match i % 3 { 0 => \"a\", 1 => \"b\", _ => \"c\" }\n"
        "        if kind == \"b\" { hits += 1 }\n"
        "    }\n"
        "    io.println_i64(hits)\n"
        "    return 0\n"
        "}\n"));

    const char *spaths[1] = { OC_SOURCE_DIR };
    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int exit_code = -1;
        OcStrBuf out;
        oc_strbuf_init(&out);
        OC_EXPECT(ctx, build_and_run_program("valexpr", "oc_valexpr_main.oct", spaths, 1u,
                                             levels[i], &exit_code, &out));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);
        strip_cr(&out);
        OC_EXPECT_STR_EQ(ctx, oc_strbuf_cstr(&out), "3\n14\nneg\nzero\npos\n40\n2\n-1\n30\n3\n42\n77\n9\n21\n");
        oc_strbuf_free(&out);
    }

    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int exit_code = -1;
        OcStrBuf out;
        oc_strbuf_init(&out);
        OC_EXPECT(ctx, build_and_run_program("valmix", "oc_valmix_main.oct", spaths, 1u,
                                             levels[i], &exit_code, &out));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);
        strip_cr(&out);
        OC_EXPECT_STR_EQ(ctx, oc_strbuf_cstr(&out), "0\n10\n55\n100\n2\nyes\nblock body\ndefer ran\nafter block\n12\n41\ncustom\n3\n37\nvery\n11\nno negatives\n0\n3\n");
        oc_strbuf_free(&out);
    }

    remove("oc_valexpr_main.oct");
    remove("oc_valmix_main.oct");
    remove("oc_valmod/cfg.oct");
    (void)OC_RMDIR("oc_valmod");
}

/* `for i, x in xs`, `while let`, labeled `break` / `continue`, `break value` */
static void test_loop_forms_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, write_temp_file("oc_loops_main.oct",
        "import std.io\n"
        "fn find(xs: []i64, target: i64) -> ?usize {\n"
        "    for i, x in xs {\n"
        "        if x == target { return i }\n"
        "    }\n"
        "    return null\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    var n: i64 = 0\n"
        "    let first_big = loop {\n"
        "        n += 1\n"
        "        if n * n > 50 { break n }\n"
        "    }\n"
        "    io.println_i64(first_big)\n"
        "    var count: i64 = 0\n"
        "    outer: for i in 0..5 {\n"
        "        for j in 0..5 {\n"
        "            if j > i { continue outer }\n"
        "            if i == 4 { break outer }\n"
        "            count += 1\n"
        "        }\n"
        "    }\n"
        "    io.println_i64(count)\n"
        "    let arr: [4]i64 = [5, 6, 7, 8]\n"
        "    for i, x in arr {\n"
        "        io.println_i64((i as i64) * 100 + x)\n"
        "    }\n"
        "    for k, v in 10..13 {\n"
        "        io.println_i64((k as i64) * 1000 + (v as i64))\n"
        "    }\n"
        "    if let p = find(arr[..], 7) { io.println_u64(p as u64) }\n"
        "    var stack: [4]?i64 = [1, 2, null, 4]\n"
        "    var sp: usize = 0\n"
        "    while let top = stack[sp] {\n"
        "        io.println_i64(top)\n"
        "        sp += 1\n"
        "    }\n"
        "    let found = outer2: loop {\n"
        "        var k: i64 = 0\n"
        "        loop {\n"
        "            k += 1\n"
        "            if k == 3 { break outer2 k * 11 }\n"
        "        }\n"
        "    }\n"
        "    io.println_i64(found)\n"
        "    var total: i64 = 0\n"
        "    lbl: while total < 100 {\n"
        "        total += 30\n"
        "        if total > 50 { break lbl }\n"
        "    }\n"
        "    io.println_i64(total)\n"
        "    return 0\n"
        "}\n"));
    const char *spaths[1] = { OC_SOURCE_DIR };
    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int exit_code = -1;
        OcStrBuf out;
        oc_strbuf_init(&out);
        OC_EXPECT(ctx, build_and_run_program("loops", "oc_loops_main.oct", spaths, 1u,
                                             levels[i], &exit_code, &out));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);
        strip_cr(&out);
        OC_EXPECT_STR_EQ(ctx, oc_strbuf_cstr(&out), "8\n10\n5\n106\n207\n308\n10\n1011\n2012\n2\n1\n2\n33\n60\n");
        oc_strbuf_free(&out);
    }

    remove("oc_loops_main.oct");
}

/* `[v; n]`, open-ended slicing, `*[N]T` as `[]T`, `[]` as an empty slice, field defaults */
static void test_array_conveniences_and_field_defaults_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, write_temp_file("oc_arrconv_main.oct",
        "import std.io\n"
        "struct Cfg {\n"
        "    retries: u32 = 3,\n"
        "    name: str = \"default\",\n"
        "    verbose: bool = false\n"
        "    level: i64\n"
        "}\n"
        "struct Pair[T] {\n"
        "    a: T,\n"
        "    n: i64 = 42\n"
        "}\n"
        "fn sum(xs: []i64) -> i64 {\n"
        "    var s: i64 = 0\n"
        "    for x in xs { s += x }\n"
        "    return s\n"
        "}\n"
        "fn empty() -> []i64 { return [] }\n"
        "fn main() -> i32 {\n"
        "    var buf: [20]i64 = [7; 20]\n"
        "    io.println_i64(sum(buf[..]))\n"
        "    buf[3] = 100\n"
        "    io.println_i64(sum(buf[3..]))\n"
        "    io.println_i64(sum(buf[..4]))\n"
        "    io.println_i64(sum(&buf))\n"
        "    let small = [2 as i64; 3]\n"
        "    io.println_i64(sum(&small))\n"
        "    io.println_u64(empty().len as u64)\n"
        "    let s = \"hello\"\n"
        "    io.println(s[1..])\n"
        "    io.println(s[..2])\n"
        "    let c = Cfg { level: 9 }\n"
        "    io.println_u64(c.retries as u64)\n"
        "    io.println(c.name)\n"
        "    io.println_i64(c.level)\n"
        "    let d = Cfg { level: 1, retries: 8 }\n"
        "    io.println_u64(d.retries as u64)\n"
        "    let p = Pair[i64] { a: 5 }\n"
        "    io.println_i64(p.a + p.n)\n"
        "    let z: [0]i64 = [0; 0]\n"
        "    io.println_u64(z.len as u64)\n"
        "    return 0\n"
        "}\n"));
    const char *spaths[1] = { OC_SOURCE_DIR };
    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int exit_code = -1;
        OcStrBuf out;
        oc_strbuf_init(&out);
        OC_EXPECT(ctx, build_and_run_program("arrconv", "oc_arrconv_main.oct", spaths, 1u,
                                             levels[i], &exit_code, &out));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 0u);
        strip_cr(&out);
        OC_EXPECT_STR_EQ(ctx, oc_strbuf_cstr(&out), "140\n212\n121\n233\n6\n0\nello\nhe\n3\ndefault\n9\n8\n47\n0\n");
        oc_strbuf_free(&out);
    }

    remove("oc_arrconv_main.oct");
}

/* `assert`, `@panic` and `unreachable` panic with their message and the source line */
static void test_assert_and_panics_e2e(OcTestCtx *ctx) {
    OC_EXPECT(ctx, write_temp_file("oc_assert_main.oct",
        "import std.io\n"
        "fn check(x: ?i64) {\n"
        "    assert(x != null)\n"
        "    io.println_i64(x + 1)\n"
        "    assert(1 + 1 == 2, \"math works\")\n"
        "    io.println(\"ok\")\n"
        "    assert(x == 6, \"x should be six\")\n"
        "    io.println(\"unreached\")\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    check(5)\n"
        "    return 0\n"
        "}\n"));
    OC_EXPECT(ctx, write_temp_file("oc_panicmsg_main.oct",
        "import std.io\n"
        "fn get(n: i64) -> i64 {\n"
        "    return match n {\n"
        "        1 => 10,\n"
        "        2 => 20,\n"
        "        _ => @panic(\"bad n\"),\n"
        "    }\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    io.println_i64(get(1))\n"
        "    io.println_i64(get(3))\n"
        "    return 0\n"
        "}\n"));
    OC_EXPECT(ctx, write_temp_file("oc_unreach_main.oct",
        "import std.io\n"
        "fn f(b: bool) -> i64 {\n"
        "    if b { return 1 }\n"
        "    unreachable\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    io.println_i64(f(true))\n"
        "    io.println_i64(f(false))\n"
        "    return 0\n"
        "}\n"));
    const char *spaths[1] = { OC_SOURCE_DIR };
    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int exit_code = -1;
        OcStrBuf out;
        oc_strbuf_init(&out);
        OC_EXPECT(ctx, build_and_run_program("assert", "oc_assert_main.oct", spaths, 1u,
                                             levels[i], &exit_code, &out));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 101u);
        strip_cr(&out);
        if (strstr(oc_strbuf_cstr(&out), "6\nok\noc_assert_main.oct:7: panic: assertion failed: x should be six") == NULL) {
            fprintf(stderr, "    output was '%s'\n", oc_strbuf_cstr(&out));
            OC_EXPECT(ctx, false);
        }
        oc_strbuf_free(&out);
    }

    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int exit_code = -1;
        OcStrBuf out;
        oc_strbuf_init(&out);
        OC_EXPECT(ctx, build_and_run_program("panicmsg", "oc_panicmsg_main.oct", spaths, 1u,
                                             levels[i], &exit_code, &out));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 101u);
        strip_cr(&out);
        if (strstr(oc_strbuf_cstr(&out), "10\noc_panicmsg_main.oct:3: panic: bad n") == NULL) {
            fprintf(stderr, "    output was '%s'\n", oc_strbuf_cstr(&out));
            OC_EXPECT(ctx, false);
        }
        oc_strbuf_free(&out);
    }

    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int exit_code = -1;
        OcStrBuf out;
        oc_strbuf_init(&out);
        OC_EXPECT(ctx, build_and_run_program("unreach", "oc_unreach_main.oct", spaths, 1u,
                                             levels[i], &exit_code, &out));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)exit_code, 101u);
        strip_cr(&out);
        if (strstr(oc_strbuf_cstr(&out), "1\noc_unreach_main.oct:4: panic: reached unreachable code") == NULL) {
            fprintf(stderr, "    output was '%s'\n", oc_strbuf_cstr(&out));
            OC_EXPECT(ctx, false);
        }
        oc_strbuf_free(&out);
    }

    remove("oc_assert_main.oct");
    remove("oc_panicmsg_main.oct");
    remove("oc_unreach_main.oct");
}

/* Misuse of the value forms, loop forms, panics, array conveniences and field defaults */
static void test_value_and_loop_forms_rejected(OcTestCtx *ctx) {
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i32 { let c = true\n let a: i64 = if c { 1 }\n return 0 }\n",
        "an 'if' used as a value needs an 'else' branch"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i32 { let c = true\n let a = if c { 1 } else { \"x\" }\n return 0 }\n",
        "the branches of this 'if' expression have different types"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i32 { let n: i64 = match 3 { 1 => 2, _ => { let q = 1 } }\n return 0 }\n",
        "the 'match' expression needs a value here"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i32 { let b = {}\n return 0 }\n",
        "this block is empty"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn f() {}\nfn main() -> i32 { let c = true\n let v = if c { f() } else { f() }\n return 0 }\n",
        "this expression has no value"));
    /* A value leaving a block must not borrow a local of the block */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i32 {\n"
        "    let s: []i64 = { let a: [3]i64 = [1, 2, 3]\n a[..] }\n"
        "    return s.len as i32\n"
        "}\n",
        "this value borrows 'a', which does not live past the end of its block"));
    /* `break value` only in a `loop` used as a value; such a loop needs one */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i32 { for i in 0..3 { break 5 }\n return 0 }\n",
        "only 'loop' can produce a value with 'break'"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i32 { loop { break 4 }\n return 0 }\n",
        "'break' has a value, but this 'loop' is not used as a value"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i32 { let v: i64 = loop { break }\n return 0 }\n",
        "this 'loop' is used as a value, so 'break' needs one"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i32 { var n: i64 = 5\n while let v = n { }\n return 0 }\n",
        "'while let' expects an optional expression"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i32 { let xs: [2]i64 = [1, 2]\n for i, i in xs { }\n return 0 }\n",
        "need different names"));
    /* Panic messages are constant strings */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i32 { let m = \"x\"\n assert(true, m)\n return 0 }\n",
        "a panic message must be a constant string"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i32 { @panic(5) }\n",
        "mismatched types in panic message: expected 'str'"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i32 { let c = 2\n assert(c)\n return 0 }\n",
        "'assert' condition"));
    /* Array conveniences */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i32 { let n = 4\n let a = [0; n]\n return 0 }\n",
        "the length in '[value; length]' must be a constant integer"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn main() -> i32 { let r = 0..\n return 0 }\n",
        "a range needs both ends here"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn f(p: [*]i64) -> []i64 { unsafe { return p[2..] } }\nfn main() -> i32 { return 0 }\n",
        "a raw pointer has no length"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn g(p: *[4]i64) -> []mut i64 { return p }\nfn main() -> i32 { return 0 }\n",
        "mismatched types in return statement"));
    /* Field defaults are constants; fields without one stay required */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn f() -> i64 { return 3 }\nstruct T { x: i64 = f() }\nfn main() -> i32 { return 0 }\n",
        "the default of field 'x' is not a compile-time constant"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct S { a: i64 = 1, b: i64 }\nfn main() -> i32 { let s = S { a: 2 }\n return 0 }\n",
        "missing field 'b'"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct S { a: i64 = \"no\" }\nfn main() -> i32 { return 0 }\n",
        "field default"));

    /* Accepted: narrowing through `assert`, a diverging branch, `orelse` with a block */
    OC_EXPECT(ctx, expect_sema_ok(
        "fn f(o: ?i64) -> i64 { assert(o != null)\n return o + 1 }\n"
        "fn g(o: ?i64) -> i64 { let v = if o == null { return 0 } else { o + 2 }\n return v }\n"
        "fn h(o: ?i64) -> i64 { let v = o orelse { return 9 }\n return v }\n"
        "fn main() -> i32 { return (f(1) + g(2) + h(null)) as i32 }\n"));
}

void oc_register_module_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "modules.systems_primitives_e2e", test_systems_primitives_e2e);
    oc_run_test(ctx, "modules.scoped_arena_escape_rejected", test_scoped_arena_escape_rejected);
    oc_run_test(ctx, "modules.scoped_with_deinit_e2e", test_scoped_with_deinit_e2e);
    oc_run_test(ctx, "modules.c_ffi_e2e", test_c_ffi_e2e);
    oc_run_test(ctx, "modules.multi_file_and_visibility", test_multi_file_modules_and_visibility);
    oc_run_test(ctx, "modules.panic_locations_and_integer_edges", test_panic_locations_and_integer_edges);
    oc_run_test(ctx, "modules.borrows_through_values_and_privacy", test_borrows_through_values_and_privacy);
    oc_run_test(ctx, "modules.module_identity_across_paths", test_module_identity_across_paths);
    oc_run_test(ctx, "modules.std_library_e2e", test_std_library_e2e);
    oc_run_test(ctx, "modules.constants_e2e", test_constants_e2e);
    oc_run_test(ctx, "modules.constants_and_temporaries_rejected", test_constants_and_temporaries_rejected);
    oc_run_test(ctx, "modules.entry_point_and_error_sets", test_entry_point_and_error_sets);
    oc_run_test(ctx, "modules.value_expressions_e2e", test_value_expressions_e2e);
    oc_run_test(ctx, "modules.loop_forms_e2e", test_loop_forms_e2e);
    oc_run_test(ctx, "modules.array_conveniences_and_field_defaults_e2e", test_array_conveniences_and_field_defaults_e2e);
    oc_run_test(ctx, "modules.assert_and_panics_e2e", test_assert_and_panics_e2e);
    oc_run_test(ctx, "modules.value_and_loop_forms_rejected", test_value_and_loop_forms_rejected);
}
