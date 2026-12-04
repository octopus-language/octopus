#include "backend/driver.h"
#include "backend/target.h"
#include "backend/x64_codegen.h"
#include "common/diag.h"
#include "common/fs.h"
#include "common/str.h"
#include "frontend/ast.h"
#include "frontend/lexer.h"
#include "frontend/loader.h"
#include "frontend/parser.h"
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

static bool write_temp_file(const char *path, const char *content) {
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) return false;
    size_t n = strlen(content);
    bool ok = (fwrite(content, 1u, n, fp) == n);
    fclose(fp);
    return ok;
}

static bool build_and_run_single(const char *name, const char *code,
                                 const char *const *search_paths, size_t search_count,
                                 OcOptLevel opt, int *out_exit_code) {
    OcStrBuf path;
    oc_strbuf_init(&path);
    oc_strbuf_push_fmt(&path, "oc_gen_%s.oct", name);
    if (!write_temp_file(oc_strbuf_cstr(&path), code)) {
        oc_strbuf_free(&path);
        return false;
    }

    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcProgram prog;
    OcSemaResult sema;
    OcIrModule ir;
    memset(&sema, 0, sizeof(sema));
    memset(&ir, 0, sizeof(ir));
    OcStrBuf asm_buf, exe_path, cmd;
    oc_strbuf_init(&asm_buf);
    oc_strbuf_init(&exe_path);
    oc_strbuf_init(&cmd);

    OcLoadOptions lopts = {
        .search_paths = search_paths,
        .search_path_count = search_count
    };
    memset(&prog, 0, sizeof(prog));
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
    if (ok && !oc_diag_has_errors(&diag)) {
        ok = oc_x64_emit_module(&ir, host, &asm_buf, NULL, &diag);
    }
    if (ok && !oc_diag_has_errors(&diag)) {
        oc_strbuf_push_fmt(&exe_path, "oc_gen_%s_O%d%s", name, (int)opt, tinfo->exe_ext);
        ok = oc_backend_assemble_and_link(oc_strbuf_as_str(&asm_buf), host,
                                          oc_strbuf_cstr(&exe_path), false, &diag);
    }
    if (!ok) {
        oc_diag_print_all(&diag, stderr);
    } else {
#if defined(_WIN32)
        oc_strbuf_push_fmt(&cmd, ".\\%s > NUL 2>&1", oc_strbuf_cstr(&exe_path));
        int raw = system(oc_strbuf_cstr(&cmd));
        if (out_exit_code != NULL) *out_exit_code = raw;
#else
        oc_strbuf_push_fmt(&cmd, "./%s > /dev/null 2>&1", oc_strbuf_cstr(&exe_path));
        int raw = system(oc_strbuf_cstr(&cmd));
        if (out_exit_code != NULL) *out_exit_code = (raw >> 8) & 0xFF;
#endif
        remove(oc_strbuf_cstr(&exe_path));
    }

    remove(oc_strbuf_cstr(&path));
    oc_strbuf_free(&cmd);
    oc_strbuf_free(&exe_path);
    oc_strbuf_free(&asm_buf);
    oc_strbuf_free(&path);
    if (ran_ir) oc_ir_module_destroy(&ir);
    if (ran_sema) oc_sema_result_destroy(&sema);
    if (prog.module_count > 0) oc_program_destroy(&prog);
    oc_diag_destroy(&diag);
    return ok;
}

static bool expect_sema_error_contains(const char *code, const char *needle, const char *note_needle) {
    const char *path = "oc_gen_err_tmp.oct";
    if (!write_temp_file(path, code)) return false;

    const char *spaths[1] = { OC_SOURCE_DIR };
    OcLoadOptions lopts = {
        .search_paths = spaths,
        .search_path_count = 1u
    };
    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcProgram prog;
    memset(&prog, 0, sizeof(prog));
    OcSemaResult sema;
    memset(&sema, 0, sizeof(sema));

    bool loaded = oc_program_load(path, &lopts, &diag, &prog);
    bool sema_ok = false;
    if (loaded) {
        sema_ok = oc_sema_analyze_program(&prog, &diag, &sema);
    }

    bool found_err = false;
    bool found_note = (note_needle == NULL);
    for (size_t i = 0; i < diag.count; i++) {
        if (diag.items[i].severity == OC_DIAG_ERROR &&
            strstr(diag.items[i].message, needle) != NULL) {
            found_err = true;
        }
        if (note_needle != NULL && diag.items[i].severity == OC_DIAG_NOTE &&
            strstr(diag.items[i].message, note_needle) != NULL) {
            found_note = true;
        }
    }
    if (sema_ok || !found_err || !found_note) {
        fprintf(stderr, "    expected error containing '%s'", needle);
        if (note_needle != NULL) fprintf(stderr, " and note containing '%s'", note_needle);
        fprintf(stderr, "\n");
        oc_diag_print_all(&diag, stderr);
    }

    remove(path);
    if (loaded) {
        oc_sema_result_destroy(&sema);
        oc_program_destroy(&prog);
    }
    oc_diag_destroy(&diag);
    return !sema_ok && found_err && found_note;
}

/* 1. Parsing ambiguity cases: `a[b](c)` index-then-call vs generic instantiation,
 *    complex type args (`[]u8`, `*mut T`, `?T`, `[4]u8`, `T ! E`), and generic params. */
static void test_generics_parse_and_ambiguity(OcTestCtx *ctx) {
    const char *valid_code =
        "fn inc(x: i32) -> i32 { return x + 1 }\n"
        "fn dec(x: i32) -> i32 { return x - 1 }\n"
        "fn id[T](x: T) -> T { return x }\n"
        "fn slice_len[T](s: []T) -> usize { return s.len }\n"
        "fn ptr_read[T](p: *T) -> T { return p.* }\n"
        "fn opt_or[T](o: ?T, fallback: T) -> T { return o orelse fallback }\n"
        "error CalcErr { Bad }\n"
        "fn id_err[T](x: T) -> T { return x }\n"
        "struct Dispatch {\n"
        "    cbs: [2]fn(i32) -> i32,\n"
        "    pub fn run_typed[T](self, x: T) -> T { return x }\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let fns: [2]fn(i32) -> i32 = [inc, dec]\n"
        "    let a = fns[0](40)\n"
        "    let b = fns[1](42)\n"
        "    let c = id[i32](41)\n"
        "    let d = id(41)\n"
        "    let fp: fn(i32) -> i32 = id[i32]\n"
        "    let e = fp(41)\n"
        "    let bytes: [3]u8 = [1, 2, 3]\n"
        "    let sl = slice_len[u8](bytes)\n"
        "    let nested = id[[]u8](bytes)\n"
        "    let arr_id = id[[3]u8](bytes)\n"
        "    let v: i64 = 99\n"
        "    let pr = ptr_read[i64](&v)\n"
        "    let p2 = id[*i64](&v)\n"
        "    let ov = opt_or[i32](null, 7)\n"
        "    let ev: i32 ! CalcErr = id_err[i32 ! CalcErr](12)\n"
        "    let ev_val = ev catch 0\n"
        "    let disp = Dispatch { cbs: [inc, dec] }\n"
        "    let m1 = disp.cbs[0](10)\n"
        "    let m2 = disp.run_typed[i32](11)\n"
        "    if a != 41 or b != 41 or c != 41 or d != 41 or e != 41 { return 1 }\n"
        "    if sl != 3 or nested.len != 3 or arr_id[2] != 3 { return 2 }\n"
        "    if pr != 99 or p2.* != 99 or ov != 7 or ev_val != 12 { return 3 }\n"
        "    if m1 != 11 or m2 != 11 { return 4 }\n"
        "    return 0\n"
        "}\n";

    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int ec = -1;
        OC_EXPECT(ctx, build_and_run_single("ambig", valid_code, NULL, 0u, levels[i], &ec));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)ec, 0u);
    }
}

/* 2. Generic functions, inference, recursive generics, generic structs/enums,
 *    const integer generic params [T, N: usize], generic methods, @type_name, comptime. */
static void test_generics_core_e2e(OcTestCtx *ctx) {
    const char *code =
        "import std.str as strings\n"
        "fn max_val[T](a: T, b: T) -> T {\n"
        "    if a > b { return a }\n"
        "    return b\n"
        "}\n"
        "fn fact[T](n: T) -> T {\n"
        "    if n <= 1 { return 1 }\n"
        "    return n * fact(n - 1)\n"
        "}\n"
        "fn add_const[T, N: usize](x: T) -> T {\n"
        "    return x + (N as T)\n"
        "}\n"
        "fn sum_arr[T, N: usize](arr: [N]T) -> T {\n"
        "    var acc: T = 0\n"
        "    for i in 0..N {\n"
        "        acc = acc + arr[i]\n"
        "    }\n"
        "    return acc\n"
        "}\n"
        "struct FixedBuf[T, N: usize] {\n"
        "    data: [N]T,\n"
        "    len: usize,\n"
        "    pub fn new(init: [N]T) -> FixedBuf[T, N] {\n"
        "        return FixedBuf[T, N] { data: init, len: 0 }\n"
        "    }\n"
        "    pub fn capacity(self) -> usize { return N }\n"
        "    pub fn push(mut self, v: T) -> bool {\n"
        "        if self.len >= N { return false }\n"
        "        self.data[self.len] = v\n"
        "        self.len += 1\n"
        "        return true\n"
        "    }\n"
        "    pub fn get(self, idx: usize) -> ?T {\n"
        "        if idx >= self.len { return null }\n"
        "        return self.data[idx]\n"
        "    }\n"
        "}\n"
        "struct Box[T] {\n"
        "    pub val: T,\n"
        "    pub fn make(v: T) -> Box[T] { return Box[T] { val: v } }\n"
        "    pub fn combine[U](self, other: U) -> U {\n"
        "        return (self.val as U) + other\n"
        "    }\n"
        "}\n"
        "struct Factory {\n"
        "    bias: i64,\n"
        "    pub fn wrap[T](x: T) -> Box[T] { return Box[T].make(x) }\n"
        "    pub fn shift[T](self, x: T) -> T { return x + (self.bias as T) }\n"
        "}\n"
        "enum MyOpt[T] {\n"
        "    Some(T),\n"
        "    None,\n"
        "}\n"
        "struct Node[T] {\n"
        "    pub val: T,\n"
        "    pub next: ?*Node[T],\n"
        "}\n"
        "fn unwrap_opt[T](o: MyOpt[T], fallback: T) -> T {\n"
        "    match o {\n"
        "        MyOpt.Some(v) => return v\n"
        "        MyOpt.None => return fallback\n"
        "    }\n"
        "}\n"
        "const CT_MAX: i32 = comptime max_val(12, 30)\n"
        "const CT_ADD: i64 = comptime add_const[i64, 10](32)\n"
        "fn main() -> i32 {\n"
        "    // Inference with mixed literals and explicit widths\n"
        "    let x8: u8 = 7\n"
        "    let m1: u8 = max_val(4, x8)\n"
        "    let m2: u8 = max_val(x8, 12)\n"
        "    let m3: u8 = max_val[u8](3, 9)\n"
        "    let m4: i32 = max_val(10, 20)\n"
        "    if m1 != 7 or m2 != 12 or m3 != 9 or m4 != 20 { return 1 }\n"
        "    // Recursive generic function at two widths\n"
        "    if fact[i32](5) != 120 or fact[i64](6) != 720 { return 2 }\n"
        "    // Const generic param on fn & inferred from [N]T array\n"
        "    let a4: [4]i64 = [10, 20, 30, 40]\n"
        "    if sum_arr(a4) != 100 { return 3 }\n"
        "    if add_const[i32, 5](37) != 42 { return 4 }\n"
        "    // FixedBuf[T, N] with expression in const arg\n"
        "    var fb = FixedBuf[i64, 2 + 2].new([0, 0, 0, 0])\n"
        "    if fb.capacity() != 4 { return 5 }\n"
        "    let _ = fb.push(11)\n"
        "    let _ = fb.push(22)\n"
        "    if (fb.get(0) orelse 0) != 11 or (fb.get(1) orelse 0) != 22 { return 6 }\n"
        "    // Generic methods on generic and non-generic structs\n"
        "    let b = Box[i32].make(10)\n"
        "    let comb: i64 = b.combine[i64](32)\n"
        "    let comb2: i64 = b.combine(32 as i64)\n"
        "    if comb != 42 or comb2 != 42 { return 7 }\n"
        "    let w = Factory.wrap(99 as i64)\n"
        "    let fac = Factory { bias: 5 }\n"
        "    if w.val != 99 or fac.shift(10 as i32) != 15 or fac.shift[u8](3) != 8 { return 8 }\n"
        "    // Generic enum + match (explicit & base-name patterns)\n"
        "    let o1: MyOpt[i64] = MyOpt[i64].Some(55)\n"
        "    let o2: MyOpt[i64] = MyOpt[i64].None\n"
        "    if unwrap_opt(o1, 0) != 55 or unwrap_opt(o2, 9) != 9 { return 9 }\n"
        "    var mval: i64 = 0\n"
        "    match o1 {\n"
        "        MyOpt[i64].Some(v) => { mval = v },\n"
        "        MyOpt[i64].None => { mval = -1 },\n"
        "    }\n"
        "    if mval != 55 { return 10 }\n"
        "    // Recursive generic struct via pointer\n"
        "    let n2 = Node[i32] { val: 2, next: null }\n"
        "    let n1 = Node[i32] { val: 1, next: &n2 }\n"
        "    if let nxt = n1.next {\n"
        "        if n1.val + nxt.val != 3 { return 11 }\n"
        "    } else {\n"
        "        return 11\n"
        "    }\n"
        "    // @type_name and comptime generic calls\n"
        "    if not strings.eq(@type_name(Box[i64]), \"Box[i64]\") { return 12 }\n"
        "    if not strings.eq(@type_name(FixedBuf[u8, 4]), \"FixedBuf[u8, 4]\") { return 13 }\n"
        "    if CT_MAX != 30 or CT_ADD != 42 { return 14 }\n"
        "    // generic arguments inferred from the expected result type\n"
        "    let none_i: ?i64 = nothing()\n"
        "    if none_i != null { return 15 }\n"
        "    let empty: []u8 = no_items()\n"
        "    if empty.len != 0 { return 16 }\n"
        "    let small: u8 = ident(200)\n"
        "    if small != 200 { return 17 }\n"
        "    return 0\n"
        "}\n"
        "fn nothing[T]() -> ?T { return null }\n"
        "fn no_items[T]() -> []T { return [] }\n"
        "fn ident[T](x: T) -> T { return x }\n";

    const char *spaths[1] = { OC_SOURCE_DIR };
    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int ec = -1;
        OC_EXPECT(ctx, build_and_run_single("core", code, spaths, 1u, levels[i], &ec));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)ec, 0u);
    }
}

/* 3. std.vec.Vec[T] end-to-end across multiple element types (i64, u8, user struct, nested Vec)
 *    plus `with` automatic `deinit()` and @type_name(vec.Vec[i64]). */
static void test_generics_std_vec_e2e(OcTestCtx *ctx) {
    const char *code =
        "import std.vec\n"
        "import std.str as strings\n"
        "struct Pt { pub x: i64, pub y: i64 }\n"
        "fn main() -> i32 {\n"
        "    if not strings.eq(@type_name(vec.Vec[i64]), \"Vec[i64]\") { return 1 }\n"
        "    with pts = vec.Vec[Pt].new() {\n"
        "        let _ = pts.push(Pt { x: 1, y: 2 })\n"
        "        let _ = pts.push(Pt { x: 3, y: 4 })\n"
        "        let _ = pts.push(Pt { x: 5, y: 6 })\n"
        "        if pts.len() != 3 { return 2 }\n"
        "        var sum: i64 = 0\n"
        "        {\n"
        "            let s: []Pt = pts.as_slice()\n"
        "            for i in 0..s.len {\n"
        "                sum += s[i].x + s[i].y\n"
        "            }\n"
        "        }\n"
        "        if sum != 21 { return 3 }\n"
        "        if let last = pts.pop() {\n"
        "            if last.x != 5 or last.y != 6 { return 4 }\n"
        "        } else {\n"
        "            return 4\n"
        "        }\n"
        "    }\n"
        "    with bytes = vec.Vec[u8].with_capacity(4) {\n"
        "        let _ = bytes.push(10)\n"
        "        let _ = bytes.push(20)\n"
        "        let _ = bytes.set(1, 30)\n"
        "        if let p0 = bytes.get(0) {\n"
        "            if p0.* != 10 { return 5 }\n"
        "        } else { return 5 }\n"
        "        if let p1 = bytes.get(1) {\n"
        "            if p1.* != 30 { return 5 }\n"
        "        } else { return 5 }\n"
        "        if let pm = bytes.get_mut(1) {\n"
        "            pm.* = 35\n"
        "        } else { return 5 }\n"
        "        if let p1b = bytes.get(1) {\n"
        "            if p1b.* != 35 { return 5 }\n"
        "        } else { return 5 }\n"
        "    }\n"
        "    with buf = vec.ByteBuf.new() {\n"
        "        let _ = buf.push_str(\"hello \")\n"
        "        let _ = buf.push_str(\"generics\")\n"
        "        if not strings.eq(buf.as_str(), \"hello generics\") { return 6 }\n"
        "    }\n"
        "    return 0\n"
        "}\n";

    const char *spaths[1] = { OC_SOURCE_DIR };
    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int ec = -1;
        OC_EXPECT(ctx, build_and_run_single("stdvec", code, spaths, 1u, levels[i], &ec));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)ec, 0u);
    }
}

/* 4. Cross-module generic instantiation identity: Vec[i64] in two modules is the same type. */
static void test_generics_cross_module_identity(OcTestCtx *ctx) {
    (void)OC_MKDIR("oc_genmod");
    OC_EXPECT(ctx, write_temp_file("oc_genmod/helper.oct",
        "import std.vec\n"
        "pub fn push_two(v: *mut vec.Vec[i64]) {\n"
        "    let _ = v.push(19)\n"
        "    let _ = v.push(23)\n"
        "}\n"
        "pub fn add_g[T](a: T, b: T) -> T { return a + b }\n"));

    const char *main_code =
        "import std.vec\n"
        "import oc_genmod.helper as h\n"
        "fn main() -> i32 {\n"
        "    with v = vec.Vec[i64].new() {\n"
        "        h.push_two(&mut v)\n"
        "        var a: i64 = 0\n"
        "        var b: i64 = 0\n"
        "        if let pa = v.get(0) { a = pa.* }\n"
        "        if let pb = v.get(1) { b = pb.* }\n"
        "        let s1 = h.add_g(a, b)\n"
        "        let s2 = h.add_g[i32](20, 22)\n"
        "        if s1 != 42 or s2 != 42 { return 1 }\n"
        "    }\n"
        "    return 0\n"
        "}\n";

    const char *spaths[2] = { OC_SOURCE_DIR, "." };
    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int ec = -1;
        OC_EXPECT(ctx, build_and_run_single("crossmod", main_code, spaths, 2u, levels[i], &ec));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)ec, 0u);
    }

    remove("oc_genmod/helper.oct");
    (void)OC_RMDIR("oc_genmod");
}

/* 5. Safety on generics: borrow checking, escape analysis, privacy, checked overflow,
 *    instantiation error traces, constraints error, recursion limit. */
static void test_generics_safety_and_diagnostics(OcTestCtx *ctx) {
    /* Borrow check: Vec[u8].as_slice() borrows v, blocking v.deinit() */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() -> i32 {\n"
        "    var v = vec.Vec[u8].new()\n"
        "    let _ = v.push(1)\n"
        "    let s = v.as_slice()\n"
        "    v.deinit()\n"
        "    return s.len as i32\n"
        "}\n",
        "cannot move 'v' while 's' holds a shared borrow of it", NULL));

    /* Escape check: returning slice from local Vec[i64] rejected */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn bad() -> []i64 {\n"
        "    var v = vec.Vec[i64].new()\n"
        "    return v.as_slice()\n"
        "}\n"
        "fn main() -> i32 { return 0 }\n",
        "returned value borrows local variable 'v'", NULL));

    /* Privacy: Vec[u8] private field and struct literal rejected outside std.vec */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() -> i32 {\n"
        "    var v = vec.Vec[u8].new()\n"
        "    v.len = 99\n"
        "    return 0\n"
        "}\n",
        "field 'len' of struct 'Vec[u8]' is private", NULL));

    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() -> i32 {\n"
        "    let v = vec.Vec[u8] { data: null, len: 0, cap: 0 }\n"
        "    return v.len() as i32\n"
        "}\n",
        "cannot construct 'Vec[u8]' outside its module", NULL));

    /* Instantiation stack note on error inside generic body */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct Point { pub x: i32, pub y: i32 }\n"
        "fn max_val[T](a: T, b: T) -> T {\n"
        "    if a > b { return a }\n"
        "    return b\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let p = max_val(Point { x: 1, y: 2 }, Point { x: 3, y: 4 })\n"
        "    return p.x\n"
        "}\n",
        "operator '>' is not defined for struct 'Point'",
        "in instantiation of 'max_val[Point]' requested here"));

    /* A bound must name an interface */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn max_val[T: Ordd](a: T, b: T) -> T {\n"
        "    if a > b { return a }\n"
        "    return b\n"
        "}\n"
        "fn main() -> i32 { return 0 }\n",
        "unknown type 'Ordd'; did you mean 'Ord'?", NULL));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct Point { x: i64 }\n"
        "fn max_val[T: Point](a: T) -> T { return a }\n"
        "fn main() -> i32 { return 0 }\n",
        "'Point' is not an interface", NULL));

    /* Generic extern fn rejected */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "extern \"C\" fn bad[T](x: T) -> T\n"
        "fn main() -> i32 { return 0 }\n",
        "generic 'extern' functions are not supported", NULL));

    /* Infinite generic recursion caught by depth limit */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "fn blow[T](x: T) -> i32 {\n"
        "    return blow[*T](&x)\n"
        "}\n"
        "fn main() -> i32 { return blow(1) }\n",
        "generic instantiation depth limit", NULL));

    /* Infinite recursive value generic struct rejected */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct Bad[T] { val: T, next: Bad[T] }\n"
        "fn main() -> i32 {\n"
        "    let _ = sizeof(Bad[i32])\n"
        "    return 0\n"
        "}\n",
        "recursive struct 'Bad[i32]' has infinite size", NULL));

    /* Checked integer overflow inside generic function panics with exit 101 */
    const char *ovf_code =
        "fn add_g[T](a: T, b: T) -> T { return a + b }\n"
        "fn main() -> i32 {\n"
        "    let x: u8 = 250\n"
        "    let y: u8 = 10\n"
        "    return add_g(x, y) as i32\n"
        "}\n";
    int ec = 0;
    OC_EXPECT(ctx, build_and_run_single("ovf", ovf_code, NULL, 0u, OC_OPT_O1, &ec));
    OC_EXPECT_EQ_U64(ctx, (uint64_t)ec, 101u);
}

void oc_register_generics_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "generics.parse_and_ambiguity", test_generics_parse_and_ambiguity);
    oc_run_test(ctx, "generics.core_e2e", test_generics_core_e2e);
    oc_run_test(ctx, "generics.std_vec_e2e", test_generics_std_vec_e2e);
    oc_run_test(ctx, "generics.cross_module_identity", test_generics_cross_module_identity);
    oc_run_test(ctx, "generics.safety_and_diagnostics", test_generics_safety_and_diagnostics);
}
