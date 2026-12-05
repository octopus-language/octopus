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

static bool write_temp_file(const char *path, const char *content) {
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) return false;
    size_t n = strlen(content);
    bool ok = (fwrite(content, 1u, n, fp) == n);
    fclose(fp);
    return ok;
}

static bool build_and_run_single(const char *name, const char *code,
                                 OcOptLevel opt, int *out_exit_code) {
    OcStrBuf path;
    oc_strbuf_init(&path);
    oc_strbuf_push_fmt(&path, "oc_own_%s.oct", name);
    if (!write_temp_file(oc_strbuf_cstr(&path), code)) {
        oc_strbuf_free(&path);
        return false;
    }

    const char *spaths[1] = { OC_SOURCE_DIR };
    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcProgram prog;
    OcSemaResult sema;
    OcIrModule ir;
    memset(&prog, 0, sizeof(prog));
    memset(&sema, 0, sizeof(sema));
    memset(&ir, 0, sizeof(ir));
    OcStrBuf asm_buf, exe_path, cmd;
    oc_strbuf_init(&asm_buf);
    oc_strbuf_init(&exe_path);
    oc_strbuf_init(&cmd);

    OcLoadOptions lopts = {
        .search_paths = spaths,
        .search_path_count = 1u
    };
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
        oc_strbuf_push_fmt(&exe_path, "oc_own_%s_O%d%s", name, (int)opt, tinfo->exe_ext);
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

static bool expect_sema_error_contains(const char *code, const char *needle) {
    const char *path = "oc_own_err_tmp.oct";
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

    bool found = false;
    for (size_t i = 0; i < diag.count; i++) {
        if (diag.items[i].severity == OC_DIAG_ERROR && diag.items[i].message != NULL &&
            strstr(diag.items[i].message, needle) != NULL) {
            found = true;
            break;
        }
    }

    bool pass = (!sema_ok || oc_diag_has_errors(&diag)) && found;
    if (!pass) {
        fprintf(stderr, "    expected error containing '%s'\n", needle);
        oc_diag_print_all(&diag, stderr);
    }

    if (loaded) {
        oc_sema_result_destroy(&sema);
        oc_program_destroy(&prog);
    }
    oc_diag_destroy(&diag);
    remove(path);
    return pass;
}

/* 1. Parsing `take self` (and keeping `take` usable as an identifier), `@needs_deinit(T)`,
 *    read-only `self` borrow vs `take self` builder pattern. */
static void test_ownership_parse_and_receivers(OcTestCtx *ctx) {
    const char *code =
        "import std.vec\n"
        "import std.mem\n"
        "error E { Fail }\n"
        "struct Plain { pub x: i64, pub y: i64 }\n"
        "enum PlainEnum { A, B(i64) }\n"
        "enum OwnEnum { Empty, Hold(vec.Vec[i64]) }\n"
        "struct Wrapper { v: vec.Vec[i64], pub fn unwrap(take self) -> vec.Vec[i64] { return self.v } }\n"
        "struct Builder {\n"
        "    x: i64,\n"
        "    y: i64,\n"
        "    pub fn new() -> Builder { return Builder { x: 0, y: 0 } }\n"
        "    pub fn with_x(take self, v: i64) -> Builder {\n"
        "        self.x = v\n"
        "        return self\n"
        "    }\n"
        "    pub fn with_y(take self, v: i64) -> Builder {\n"
        "        self.y = v\n"
        "        return self\n"
        "    }\n"
        "    pub fn x_ref(self) -> *i64 { return &self.x }\n"
        "    pub fn sum(self) -> i64 { return self.x + self.y }\n"
        "}\n"
        "fn take(n: i64) -> i64 { return n + 1 }\n"
        "fn main() -> i32 {\n"
        "    comptime assert(not @needs_deinit(i64))\n"
        "    comptime assert(not @needs_deinit(bool))\n"
        "    comptime assert(not @needs_deinit(str))\n"
        "    comptime assert(not @needs_deinit(Plain))\n"
        "    comptime assert(not @needs_deinit(PlainEnum))\n"
        "    comptime assert(not @needs_deinit(*vec.Vec[i64]))\n"
        "    comptime assert(not @needs_deinit(*mut vec.Vec[i64]))\n"
        "    comptime assert(not @needs_deinit([]vec.Vec[i64]))\n"
        "    comptime assert(@needs_deinit(vec.Vec[i64]))\n"
        "    comptime assert(@needs_deinit(vec.ByteBuf))\n"
        "    comptime assert(@needs_deinit(mem.Arena))\n"
        "    comptime assert(@needs_deinit(Wrapper))\n"
        "    comptime assert(@needs_deinit(OwnEnum))\n"
        "    comptime assert(@needs_deinit([3]vec.Vec[i64]))\n"
        "    comptime assert(@needs_deinit(?vec.Vec[i64]))\n"
        "    comptime assert(@needs_deinit(vec.Vec[i64] ! E))\n"
        "    let b = Builder.new().with_x(19).with_y(22)\n"
        "    let r = b.x_ref()\n"
        "    if r.* != 19 { return 1 }\n"
        "    if take(b.sum()) != 42 { return 2 }\n"
        "    let w = Wrapper { v: vec.Vec[i64].new() }\n"
        "    var v = w.unwrap()\n"
        "    let _ = v.push(7)\n"
        "    v.deinit()\n"
        "    return 0\n"
        "}\n";

    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int ec = -1;
        OC_EXPECT(ctx, build_and_run_single("parse_recv", code, levels[i], &ec));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)ec, 0u);
    }
}

/* 2. Moves, revival, defer, errdefer, with, optionals, enums, loops, orelse, catch,
 *    mem.replace / mem.take / mem.swap, and composite owning structs end-to-end. */
static void test_ownership_moves_and_control_flow_e2e(OcTestCtx *ctx) {
    const char *part1 =
        "import std.mem\n"
        "error Fail { Boom }\n"
        "struct Res {\n"
        "    live: [*]mut i64,\n"
        "    id: i64,\n"
        "    pub fn new(live: [*]mut i64, id: i64) -> Res {\n"
        "        unsafe { live[0] = live[0] + 1 }\n"
        "        return Res { live: live, id: id }\n"
        "    }\n"
        "    pub fn id(self) -> i64 { return self.id }\n"
        "    pub fn bump(mut self, d: i64) { self.id += d }\n"
        "    pub fn deinit(take self) {\n"
        "        unsafe { self.live[0] = self.live[0] - 1 }\n"
        "    }\n"
        "}\n"
        "struct Pair {\n"
        "    pub a: Res,\n"
        "    pub b: Res,\n"
        "    pub fn into_first(take self) -> Res {\n"
        "        self.b.deinit()\n"
        "        return self.a\n"
        "    }\n"
        "    pub fn deinit(take self) {\n"
        "        self.a.deinit()\n"
        "        self.b.deinit()\n"
        "    }\n"
        "}\n"
        "struct OptHolder {\n"
        "    pub slot: ?Res,\n"
        "    pub fn deinit(take self) {\n"
        "        if let r = self.slot {\n"
        "            r.deinit()\n"
        "        }\n"
        "    }\n"
        "}\n"
        "enum MaybeRes { None, One(Res) }\n"
        "fn fail_if(cond: bool) -> i64 ! Fail {\n"
        "    if cond { return Fail.Boom }\n"
        "    return 1\n"
        "}\n"
        "fn build_res(live: [*]mut i64, should_fail: bool) -> Res ! Fail {\n"
        "    var r = Res.new(live, 10)\n"
        "    errdefer r.deinit()\n"
        "    let _ = try fail_if(should_fail)\n"
        "    r.bump(5)\n"
        "    return r\n"
        "}\n"
        "fn maybe_res(live: [*]mut i64, make: bool, id: i64) -> ?Res {\n"
        "    if make { return Res.new(live, id) }\n"
        "    return null\n"
        "}\n"
        "fn transform(r: Res) -> Res {\n"
        "    var x = r\n"
        "    x.bump(100)\n"
        "    return x\n"
        "}\n"
        "fn consume_and_read(r: Res) -> i64 {\n"
        "    let v = r.id()\n"
        "    r.deinit()\n"
        "    return v\n"
        "}\n";
    const char *part2 =
        "fn main() -> i32 {\n"
        "    var live: i64 = 0\n"
        "    let cnt: [*]mut i64 = unsafe { (&mut live) as [*]mut i64 }\n"
        "    // 1. Move, transform, revival\n"
        "    var a = Res.new(cnt, 1)\n"
        "    a = transform(a)\n"
        "    let a_id = a.id()\n"
        "    a.deinit()\n"
        "    if a_id != 101 { return 1 }\n"
        "    if live != 0 { return 2 }\n"
        "    a = Res.new(cnt, 2)\n"
        "    if consume_and_read(a) != 2 or live != 0 { return 3 }\n"
        "    // 2. defer across inner block\n"
        "    {\n"
        "        var d = Res.new(cnt, 3)\n"
        "        defer d.deinit()\n"
        "        d.bump(4)\n"
        "        if d.id() != 7 or live != 1 { return 4 }\n"
        "    }\n"
        "    if live != 0 { return 5 }\n"
        "    // 3. errdefer on failure AND on success\n"
        "    let bad = build_res(cnt, true)\n"
        "    let got_bad = bad catch |_| { Res.new(cnt, 99) }\n"
        "    let bad_ok = got_bad.id() == 99 and live == 1\n"
        "    got_bad.deinit()\n"
        "    if not bad_ok { return 6 }\n"
        "    if live != 0 { return 7 }\n"
        "    let good = build_res(cnt, false) catch |_| { return 8 }\n"
        "    let good_ok = good.id() == 15 and live == 1\n"
        "    good.deinit()\n"
        "    if not good_ok { return 9 }\n"
        "    if live != 0 { return 10 }\n"
        "    // 4. Optional ?Res: null init, if opt != null, if let, orelse\n"
        "    var opt: ?Res = null\n"
        "    opt = maybe_res(cnt, true, 20)\n"
        "    var opt_id: i64 = 0\n"
        "    if opt != null {\n"
        "        opt_id = opt.id()\n"
        "        opt.deinit()\n"
        "    }\n"
        "    if opt_id != 20 { return 11 }\n"
        "    if live != 0 { return 12 }\n"
        "    let opt2: ?Res = maybe_res(cnt, false, 0)\n"
        "    let fell = opt2 orelse Res.new(cnt, 30)\n"
        "    let fell_id = fell.id()\n"
        "    fell.deinit()\n"
        "    if fell_id != 30 { return 13 }\n"
        "    if live != 0 { return 14 }\n"
        "    // 5. Enum with owning payload + match\n"
        "    let mr = MaybeRes.One(Res.new(cnt, 40))\n"
        "    let mv: i64 = match mr {\n"
        "        MaybeRes.None => 0\n"
        "        MaybeRes.One(r) => {\n"
        "            let x = r.id()\n"
        "            r.deinit()\n"
        "            x\n"
        "        }\n"
        "    }\n"
        "    if mv != 40 or live != 0 { return 15 }\n"
        "    // 6. Composite Pair: deinit + into_first + mem.replace + mem.swap + mem.take\n"
        "    var p = Pair { a: Res.new(cnt, 50), b: Res.new(cnt, 60) }\n"
        "    let old_a = mem.replace(&mut p.a, Res.new(cnt, 55))\n"
        "    let old_a_id = old_a.id()\n"
        "    old_a.deinit()\n"
        "    mem.swap(&mut p.a, &mut p.b)\n"
        "    let kept = p.into_first()\n"
        "    let kept_ok = kept.id() == 60 and live == 1\n"
        "    kept.deinit()\n"
        "    if old_a_id != 50 { return 16 }\n"
        "    if not kept_ok { return 17 }\n"
        "    if live != 0 { return 18 }\n"
        "    var h = OptHolder { slot: Res.new(cnt, 70) }\n"
        "    var taken_id: i64 = 0\n"
        "    if let taken = mem.take(&mut h.slot) {\n"
        "        taken_id = taken.id()\n"
        "        taken.deinit()\n"
        "    }\n"
        "    h.deinit()\n"
        "    if taken_id != 70 { return 19 }\n"
        "    if live != 0 { return 20 }\n"
        "    // 7. Loop consuming outer resource on break\n"
        "    var lv = Res.new(cnt, 80)\n"
        "    var step: i64 = 0\n"
        "    let out_id: i64 = loop {\n"
        "        if step == 2 {\n"
        "            let res = lv.id()\n"
        "            lv.deinit()\n"
        "            break res\n"
        "        }\n"
        "        lv.bump(1)\n"
        "        step += 1\n"
        "    }\n"
        "    if out_id != 82 or live != 0 { return 21 }\n"
        "    return 0\n"
        "}\n";

    OcStrBuf src;
    oc_strbuf_init(&src);
    oc_strbuf_push_cstr(&src, part1);
    oc_strbuf_push_cstr(&src, part2);

    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int ec = -1;
        OC_EXPECT(ctx, build_and_run_single("moves_cf", oc_strbuf_cstr(&src), levels[i], &ec));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)ec, 0u);
    }
    oc_strbuf_free(&src);
}

/* 3. Nested Vec[Vec[i64]] and Vec[Track] verifying element deinit on deinit/clear/set/pop. */
static void test_ownership_nested_vec_and_std_e2e(OcTestCtx *ctx) {
    const char *code =
        "import std.vec\n"
        "import std.mem\n"
        "struct Track {\n"
        "    live: *mut i64,\n"
        "    val: i64,\n"
        "    pub fn new(live: *mut i64, val: i64) -> Track {\n"
        "        live.* = live.* + 1\n"
        "        return Track { live: live, val: val }\n"
        "    }\n"
        "    pub fn val(self) -> i64 { return self.val }\n"
        "    pub fn deinit(take self) { self.live.* = self.live.* - 1 }\n"
        "}\n"
        "// A global: every Track keeps a `*mut` to it, which a local could not allow\n"
        "var live: i64 = 0\n"
        "fn main() -> i32 {\n"
        "    with items = vec.Vec[Track].new() {\n"
        "        let _ = items.push(Track.new(&mut live, 10))\n"
        "        let _ = items.push(Track.new(&mut live, 20))\n"
        "        let _ = items.push(Track.new(&mut live, 30))\n"
        "        if live != 3 { return 1 }\n"
        "        // set replaces and deinits old element\n"
        "        let _ = items.set(1, Track.new(&mut live, 25))\n"
        "        if live != 3 { return 2 }\n"
        "        // OOB set deinits the rejected element\n"
        "        let _ = items.set(99, Track.new(&mut live, 999))\n"
        "        if live != 3 { return 3 }\n"
        "        // pop moves out without deiniting until caller calls deinit\n"
        "        if let last = items.pop() {\n"
        "            let ok = last.val() == 30 and live == 3\n"
        "            last.deinit()\n"
        "            if not ok { return 4 }\n"
        "        }\n"
        "        if live != 2 { return 5 }\n"
        "        // clear deinits remaining elements\n"
        "        items.clear()\n"
        "        if live != 0 or items.len() != 0 { return 6 }\n"
        "        let _ = items.push(Track.new(&mut live, 42))\n"
        "        if live != 1 { return 7 }\n"
        "    }\n"
        "    // `with` called Vec[Track].deinit(), which deinited its element!\n"
        "    if live != 0 { return 8 }\n"
        "    // Nested Vec[Vec[i64]] with get -> ?*Vec[i64] and get_mut -> ?*mut Vec[i64]\n"
        "    with grid = vec.Vec[vec.Vec[i64]].new() {\n"
        "        var r0 = vec.Vec[i64].new()\n"
        "        let _ = r0.push(1)\n"
        "        let _ = r0.push(2)\n"
        "        let _ = grid.push(r0)\n"
        "        var r1 = vec.Vec[i64].new()\n"
        "        let _ = r1.push(3)\n"
        "        let _ = grid.push(r1)\n"
        "        if let m = grid.get_mut(1) {\n"
        "            let _ = m.push(4)\n"
        "        }\n"
        "        var total: i64 = 0\n"
        "        for i in 0..grid.len() {\n"
        "            if let row = grid.get(i) {\n"
        "                let s = row.as_slice()\n"
        "                for x in s { total += x }\n"
        "            }\n"
        "        }\n"
        "        if total != 10 { return 9 }\n"
        "        // while let draining owning elements via pop\n"
        "        var drained: usize = 0\n"
        "        while let row = grid.pop() {\n"
        "            drained += row.len()\n"
        "            row.deinit()\n"
        "        }\n"
        "        if drained != 4 { return 10 }\n"
        "    }\n"
        "    return 0\n"
        "}\n";

    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int ec = -1;
        OC_EXPECT(ctx, build_and_run_single("nested_vec", code, levels[i], &ec));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)ec, 0u);
    }
}

/* 4. p50 (double free), p51 (use after free via by-value call), partial moves,
 *    borrow/move conflicts, bad deinit signatures, and invalid owning contexts. */
static void test_ownership_p50_p51_and_moves_rejected(OcTestCtx *ctx) {
    /* p50: double free (direct and via alias move) */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() -> i32 {\n"
        "    let v = vec.Vec[i64].new()\n"
        "    v.deinit()\n"
        "    v.deinit()\n"
        "    return 0\n"
        "}\n",
        "use of moved value 'v'"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() -> i32 {\n"
        "    let a = vec.Vec[i64].new()\n"
        "    let b = a\n"
        "    a.deinit()\n"
        "    b.deinit()\n"
        "    return 0\n"
        "}\n",
        "use of moved value 'a'"));

    /* p51: use after free through a by-value call */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn consume(v: vec.Vec[i64]) { v.deinit() }\n"
        "fn main() -> i32 {\n"
        "    var v = vec.Vec[i64].new()\n"
        "    consume(v)\n"
        "    let _ = v.push(42)\n"
        "    return 0\n"
        "}\n",
        "use of moved value 'v'"));

    /* Use after conditional move */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn f(c: bool) {\n"
        "    let v = vec.Vec[i64].new()\n"
        "    if c { v.deinit() }\n"
        "    let _ = v.len()\n"
        "}\n"
        "fn main() {}\n",
        "use of possibly moved value 'v'"));

    /* Move while borrowed (through slice and through Vec.get pointer) */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn consume(v: vec.Vec[i64]) { v.deinit() }\n"
        "fn main() {\n"
        "    var v = vec.Vec[i64].new()\n"
        "    let _ = v.push(1)\n"
        "    let p = v.get(0)\n"
        "    consume(v)\n"
        "    if let x = p { let _ = x.* }\n"
        "}\n",
        "cannot move 'v' while 'p' holds a shared borrow"));

    /* Move scoped `with` resource or `defer`-consumed variable */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() {\n"
        "    with v = vec.Vec[i64].new() {\n"
        "        v.deinit()\n"
        "    }\n"
        "}\n",
        "cannot move scoped resource 'v'"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() {\n"
        "    let v = vec.Vec[i64].new()\n"
        "    defer v.deinit()\n"
        "    v.deinit()\n"
        "}\n",
        "consumed by 'defer'"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() {\n"
        "    let v = vec.Vec[i64].new()\n"
        "    defer v.deinit()\n"
        "    defer v.deinit()\n"
        "}\n",
        "consumed by 'defer'"));

    /* Move before `try` while `errdefer` still covers it */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "error E { Fail }\n"
        "fn step() -> i64 ! E { return E.Fail }\n"
        "fn bad() -> vec.Vec[i64] ! E {\n"
        "    let v = vec.Vec[i64].new()\n"
        "    errdefer v.deinit()\n"
        "    let w = v\n"
        "    let _ = try step()\n"
        "    return w\n"
        "}\n"
        "fn main() {}\n",
        "was moved before this error path, but 'errdefer' still consumes it"));

    /* Calling `take self` through pointer */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn bad(p: *mut vec.Vec[i64]) { p.deinit() }\n"
        "fn main() {}\n",
        "cannot call consuming method 'deinit' through pointer"));

    /* Partial moves out of struct field, array element, slice element, deref */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "struct Pair { pub a: vec.Vec[i64], pub b: vec.Vec[i64], pub fn deinit(take self) { self.a.deinit(); self.b.deinit() } }\n"
        "fn main() {\n"
        "    let p = Pair { a: vec.Vec[i64].new(), b: vec.Vec[i64].new() }\n"
        "    let x = p.a\n"
        "    x.deinit()\n"
        "    p.deinit()\n"
        "}\n",
        "cannot partially move owning value"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn bad(p: *vec.Vec[i64]) {\n"
        "    let x = p.*\n"
        "    x.deinit()\n"
        "}\n"
        "fn main() {}\n",
        "cannot move owning value of type 'Vec[i64]' out of a borrowed reference"));

    /* Overwriting live owning var or field */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() {\n"
        "    var v = vec.Vec[i64].new()\n"
        "    v = vec.Vec[i64].new()\n"
        "    v.deinit()\n"
        "}\n",
        "cannot overwrite unconsumed owning variable 'v'"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "struct Box { pub v: vec.Vec[i64], pub fn deinit(take self) { self.v.deinit() } }\n"
        "fn main() {\n"
        "    var b = Box { v: vec.Vec[i64].new() }\n"
        "    b.v = vec.Vec[i64].new()\n"
        "    b.deinit()\n"
        "}\n",
        "cannot overwrite owning value"));

    /* Bad `deinit` signatures */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct S { fn deinit(mut self) {} }\nfn main() {}\n",
        "method 'deinit' must take 'take self'"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct S { fn deinit(self) {} }\nfn main() {}\n",
        "method 'deinit' must take 'take self'"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct S { fn deinit(take self, x: i64) {} }\nfn main() {}\n",
        "method 'deinit' cannot take extra parameters"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct S { fn deinit(take self) -> i64 { return 0 } }\nfn main() {}\n",
        "method 'deinit' must return 'void'"));

    /* Owning types rejected in const, field defaults, array repeat, and value `for` */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct Tok { pub id: i64, pub fn deinit(take self) {} }\n"
        "const C: Tok = Tok { id: 1 }\n"
        "fn main() {}\n",
        "cannot have owning type"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct Tok { pub id: i64, pub fn deinit(take self) {} }\n"
        "struct Hold { t: Tok = Tok { id: 1 } }\n"
        "fn main() {}\n",
        "cannot have a default value"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() {\n"
        "    let a = [vec.Vec[i64].new(); 2]\n"
        "}\n",
        "cannot repeat owning type"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn bad(xs: []vec.Vec[i64]) {\n"
        "    for x in xs { x.deinit() }\n"
        "}\n"
        "fn main() {}\n",
        "cannot iterate by value over owning element type"));
}

/* 5. Must-consume leak detection across every exit path, loop back-edges,
 *    temporaries, match/if-let/orelse, and composite `take self` methods. */
static void test_ownership_leaks_and_control_flow_rejected(OcTestCtx *ctx) {
    /* Leak at function exit and inner block exit */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() {\n"
        "    let v = vec.Vec[i64].new()\n"
        "}\n",
        "owning variable 'v' is not consumed before leaving this scope"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() {\n"
        "    { let v = vec.Vec[i64].new() }\n"
        "}\n",
        "owning variable 'v' is not consumed before leaving this scope"));

    /* Conditional leak and early return leak */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn f(c: bool) {\n"
        "    let v = vec.Vec[i64].new()\n"
        "    if c { v.deinit() }\n"
        "}\n"
        "fn main() {}\n",
        "owning variable 'v' may not be consumed before leaving this scope"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn f(c: bool) -> i64 {\n"
        "    let v = vec.Vec[i64].new()\n"
        "    if c { return 1 }\n"
        "    v.deinit()\n"
        "    return 0\n"
        "}\n"
        "fn main() {}\n",
        "owning variable 'v' is not consumed before 'return'"));

    /* Leak on `try` propagation and `errdefer` not covering normal return */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "error E { Fail }\n"
        "fn step() -> i64 ! E { return E.Fail }\n"
        "fn f() -> i64 ! E {\n"
        "    let v = vec.Vec[i64].new()\n"
        "    let _ = try step()\n"
        "    v.deinit()\n"
        "    return 0\n"
        "}\n"
        "fn main() {}\n",
        "may be leaked if 'try' propagates an error"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "error E { Fail }\n"
        "fn step() -> i64 ! E { return 1 }\n"
        "fn f() -> i64 ! E {\n"
        "    let v = vec.Vec[i64].new()\n"
        "    errdefer v.deinit()\n"
        "    let _ = try step()\n"
        "    return 0\n"
        "}\n"
        "fn main() {}\n",
        "owning variable 'v' is not consumed before 'return'"));

    /* Leak on `break` and `continue` (including labeled outer break) */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() {\n"
        "    for i in 0..3 {\n"
        "        let v = vec.Vec[i64].new()\n"
        "        if i == 1 { continue }\n"
        "        v.deinit()\n"
        "    }\n"
        "}\n",
        "owning variable 'v' is not consumed before 'continue'"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() {\n"
        "    outer: for i in 0..3 {\n"
        "        let a = vec.Vec[i64].new()\n"
        "        for j in 0..3 {\n"
        "            if j == 1 { break outer }\n"
        "        }\n"
        "        a.deinit()\n"
        "    }\n"
        "}\n",
        "owning variable 'a' is not consumed before 'break'"));

    /* Loop back-edge move and unconsumed loop init */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() {\n"
        "    let v = vec.Vec[i64].new()\n"
        "    for i in 0..3 {\n"
        "        v.deinit()\n"
        "    }\n"
        "}\n",
        "moved inside loop and cannot be used on subsequent iterations"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() {\n"
        "    var v: vec.Vec[i64]\n"
        "    for i in 0..3 {\n"
        "        v = vec.Vec[i64].new()\n"
        "    }\n"
        "}\n",
        "initialized inside loop without being consumed before the next iteration"));

    /* Discarded rvalues, wildcards, and temporary owning values */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() { vec.Vec[i64].new() }\n",
        "discarded without being consumed"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() { let _ = vec.Vec[i64].new() }\n",
        "cannot discard owning value"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn leak(_: vec.Vec[i64]) {}\n"
        "fn main() {}\n",
        "cannot discard owning parameter"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn main() { let _ = vec.Vec[i64].new().len() }\n",
        "cannot borrow temporary owning value"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn maybe() -> ?vec.Vec[i64] { return null }\n"
        "fn main() { if maybe() == null {} }\n",
        "comparing temporary owning optional"));

    /* Short-circuit `orelse` conditional leak */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "fn f(opt: ?vec.Vec[i64]) {\n"
        "    let fb = vec.Vec[i64].new()\n"
        "    let v = opt orelse fb\n"
        "    v.deinit()\n"
        "}\n"
        "fn main() {}\n",
        "owning variable 'fb' may not be consumed"));

    /* `match` / `if let` discarding owning payloads */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "enum E { A, B(vec.Vec[i64]) }\n"
        "fn f(e: E) {\n"
        "    match e {\n"
        "        E.A => {}\n"
        "        E.B(_) => {}\n"
        "    }\n"
        "}\n"
        "fn main() {}\n",
        "cannot discard owning payload"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "enum E { A, B(vec.Vec[i64]) }\n"
        "fn f(e: E) {\n"
        "    match e {\n"
        "        E.A => {}\n"
        "        _ => {}\n"
        "    }\n"
        "}\n"
        "fn main() {}\n",
        "wildcard '_' cannot discard owning variant 'E.B'"));

    /* Composite `take self` leaks & double-field-move & use-self-after-field-move */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "struct Two {\n"
        "    a: vec.Vec[i64],\n"
        "    b: vec.Vec[i64],\n"
        "    pub fn deinit(take self) { self.a.deinit() }\n"
        "}\n"
        "fn main() {}\n",
        "owning field 'self.b' is not consumed"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "struct Two {\n"
        "    a: vec.Vec[i64],\n"
        "    b: vec.Vec[i64],\n"
        "    pub fn deinit(take self) { self.a.deinit(); self.a.deinit(); self.b.deinit() }\n"
        "}\n"
        "fn main() {}\n",
        "use of moved field 'self.a'"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "struct Two {\n"
        "    a: vec.Vec[i64],\n"
        "    b: vec.Vec[i64],\n"
        "    pub fn count(self) -> usize { return self.a.len() + self.b.len() }\n"
        "    pub fn deinit(take self) {\n"
        "        self.a.deinit()\n"
        "        let _ = self.count()\n"
        "        self.b.deinit()\n"
        "    }\n"
        "}\n"
        "fn main() {}\n",
        "cannot use 'self' after moving field 'self.a'"));
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct Base {\n"
        "    x: i64,\n"
        "    pub fn deinit(take self) {}\n"
        "    pub fn leak(take self) {}\n"
        "}\n"
        "fn main() {}\n",
        "owning variable 'self' is not consumed"));

    /* `with` on owning struct without `deinit` */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec\n"
        "struct Wrap { v: vec.Vec[i64] }\n"
        "fn main() {\n"
        "    let init_w = Wrap { v: vec.Vec[i64].new() }\n"
        "    with w = init_w {}\n"
        "}\n",
        "'with' requires a struct with 'fn deinit(take self)'"));
}

/* 6. Audit-unsafe completeness: safe user code has zero unsafe entries, while std raw-memory
 *    operations in Vec and mem.replace/swap are recorded in the unsafe audit report. */
static void test_ownership_audit_unsafe_completeness(OcTestCtx *ctx) {
    const char *path = "oc_own_audit.oct";
    const char *code =
        "import std.vec\n"
        "import std.mem\n"
        "fn main() -> i32 {\n"
        "    with a = vec.Vec[i64].new() {\n"
        "        var b = vec.Vec[i64].new()\n"
        "        let _ = a.push(1)\n"
        "        let _ = b.push(2)\n"
        "        mem.swap(&mut a, &mut b)\n"
        "        let old = mem.replace(&mut b, vec.Vec[i64].new())\n"
        "        old.deinit()\n"
        "        b.deinit()\n"
        "    }\n"
        "    return 0\n"
        "}\n";
    OC_EXPECT(ctx, write_temp_file(path, code));

    const char *spaths[1] = { OC_SOURCE_DIR };
    OcLoadOptions lopts = { .search_paths = spaths, .search_path_count = 1u };
    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcProgram prog;
    memset(&prog, 0, sizeof(prog));
    OcSemaResult sema;
    memset(&sema, 0, sizeof(sema));

    bool ok = oc_program_load(path, &lopts, &diag, &prog);
    OC_EXPECT(ctx, ok);
    ok = oc_sema_analyze_program(&prog, &diag, &sema);
    if (!ok) oc_diag_print_all(&diag, stderr);
    OC_EXPECT(ctx, ok && !oc_diag_has_errors(&diag));

    size_t user_unsafe = 0;
    size_t std_unsafe = 0;
    for (size_t i = 0; i < sema.unsafe_count; i++) {
        const OcUnsafeEntry *e = &sema.unsafe_entries[i];
        if (e->kind == OC_UNSAFE_BLOCK) {
            if (e->source != NULL && strstr(e->source->path, "oc_own_audit.oct") != NULL) {
                user_unsafe++;
            } else {
                std_unsafe++;
            }
        }
    }
    OC_EXPECT_EQ_U64(ctx, (uint64_t)user_unsafe, 0u);
    OC_EXPECT(ctx, std_unsafe > 0u);

    oc_sema_result_destroy(&sema);
    oc_program_destroy(&prog);
    oc_diag_destroy(&diag);
    remove(path);
}

/* Calls that may store references (a `mut self` receiver or `*mut` argument keeping another
 * argument): the stored-into value borrows what it keeps, or must not outlive it */
static void test_ownership_stored_references_rejected(OcTestCtx *ctx) {
    /* Vec[*i64] filled with a pointer to a local, then returned */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "fn f() -> vec.Vec[*i64] {\n"
        "    let x: i64 = 5\n"
        "    var v = vec.Vec[*i64].new()\n"
        "    let _ = v.push(&x)\n"
        "    return v\n"
        "}\n"
        "fn main() -> i32 { var v = f(); v.deinit(); return 0 }\n",
        "returned value borrows local variable 'x'"));
    /* Pointer to an inner-scope local pushed into an outer Vec */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    var v = vec.Vec[*i32].new()\n"
        "    defer v.deinit()\n"
        "    {\n"
        "        let x: i32 = 3\n"
        "        let _ = v.push(&x)\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "this call may store a reference to 'x' in 'v', which outlives it"));
    /* Same through `set` */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    let z: i32 = 0\n"
        "    var v = vec.Vec[*i32].new()\n"
        "    defer v.deinit()\n"
        "    let _ = v.push(&z)\n"
        "    {\n"
        "        let x: i32 = 1\n"
        "        let _ = v.set(0, &x)\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "this call may store a reference to 'x' in 'v', which outlives it"));
    /* Pushed through a pointer parameter into the caller's Vec */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "struct Reg { items: vec.Vec[*i32],\n"
        "    pub fn deinit(take self) { self.items.deinit() } }\n"
        "fn add(r: *mut Reg) {\n"
        "    let x: i32 = 8\n"
        "    let _ = r.items.push(&x)\n"
        "}\n"
        "fn main() -> i32 { var r = Reg { items: vec.Vec[*i32].new() }; add(&mut r); r.deinit(); return 0 }\n",
        "this call may store a reference to local variable 'x' in memory that outlives function 'add'"));
    /* A function storing one parameter through another */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct Holder { p: ?*i32 }\n"
        "fn set(h: *mut Holder, p: *i32) { h.p = p }\n"
        "fn main() -> i32 {\n"
        "    var h = Holder { p: null }\n"
        "    {\n"
        "        let x: i32 = 5\n"
        "        set(&mut h, &x)\n"
        "    }\n"
        "    if let p = h.p { return p.* }\n"
        "    return 0\n"
        "}\n",
        "this call may store a reference to 'x' in 'h', which outlives it"));
    /* A `mut self` method keeping its argument */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "struct Holder {\n"
        "    p: ?*i32,\n"
        "    pub fn keep(mut self, p: *i32) { self.p = p }\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    var h = Holder { p: null }\n"
        "    {\n"
        "        let x: i32 = 5\n"
        "        h.keep(&x)\n"
        "    }\n"
        "    if let p = h.p { return p.* }\n"
        "    return 0\n"
        "}\n",
        "this call may store a reference to 'x' in 'h', which outlives it"));
    /* Through `*mut dyn` with an unknown target: every implementer counts */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "interface Sink { fn put(mut self, p: *i32) }\n"
        "struct Keeper { p: ?*i32 }\n"
        "impl Sink for Keeper { fn put(mut self, p: *i32) { self.p = p } }\n"
        "fn feed(s: *mut dyn Sink) {\n"
        "    let x: i32 = 7\n"
        "    s.put(&x)\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    var k = Keeper { p: null }\n"
        "    feed(&mut k)\n"
        "    if let p = k.p { return p.* }\n"
        "    return 0\n"
        "}\n",
        "this call may store a reference to local variable 'x' in memory that outlives function 'feed'"));
    /* Through `*mut dyn` pointing at a local */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "interface Sink { fn put(mut self, p: *i32) }\n"
        "struct Keeper { p: ?*i32 }\n"
        "impl Sink for Keeper { fn put(mut self, p: *i32) { self.p = p } }\n"
        "fn main() -> i32 {\n"
        "    var k = Keeper { p: null }\n"
        "    {\n"
        "        let s: *mut dyn Sink = &mut k\n"
        "        let x: i32 = 7\n"
        "        s.put(&x)\n"
        "    }\n"
        "    if let p = k.p { return p.* }\n"
        "    return 0\n"
        "}\n",
        "this call may store a reference to 'x' in 'k', which outlives it"));
    /* Through a struct argument holding a `*mut` */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "struct Ctx { out: *mut vec.Vec[*i32] }\n"
        "fn record(c: Ctx, p: *i32) { let _ = c.out.push(p) }\n"
        "fn main() -> i32 {\n"
        "    var v = vec.Vec[*i32].new()\n"
        "    defer v.deinit()\n"
        "    {\n"
        "        let x: i32 = 1\n"
        "        record(Ctx { out: &mut v }, &x)\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "this call may store a reference to 'x' in 'v', which outlives it"));
    /* A slice of a temporary array stored in the caller's memory */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "fn fill(v: *mut vec.Vec[[]i32]) { let _ = v.push([1, 2, 3][0..]) }\n"
        "fn main() -> i32 { var v = vec.Vec[[]i32].new(); defer v.deinit(); fill(&mut v); return 0 }\n",
        "this call may store a reference to a temporary array in memory that outlives function 'fill'"));
    /* Arena memory stored in a Vec that outlives the `with` block */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.mem as mem\n"
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    var outer = vec.Vec[[]mut i64].new()\n"
        "    defer outer.deinit()\n"
        "    with arena = mem.Arena.new(4096) {\n"
        "        if let nums = arena.alloc_i64(2) {\n"
        "            let _ = outer.push(nums)\n"
        "        }\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "this call may store a reference allocated from scoped resource 'arena' in 'outer'"));
    /* mem.swap moving an inner-scope pointer outward */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.mem as mem\n"
        "fn main() -> i32 {\n"
        "    let z: i32 = 0\n"
        "    var p: *i32 = &z\n"
        "    {\n"
        "        let y: i32 = 1\n"
        "        var q: *i32 = &y\n"
        "        mem.swap(&mut p, &mut q)\n"
        "    }\n"
        "    return p.*\n"
        "}\n",
        "this call may store a reference to 'y' in 'p', which outlives it"));
    /* A Vec[str] keeps borrowing the buffer its strings point into */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    var buf = vec.ByteBuf.new()\n"
        "    defer buf.deinit()\n"
        "    let _ = buf.push_str(\"hello\")\n"
        "    var names = vec.Vec[str].new()\n"
        "    defer names.deinit()\n"
        "    let _ = names.push(buf.as_str())\n"
        "    buf.clear()\n"
        "    return 0\n"
        "}\n",
        "cannot mutably borrow 'buf' while 'names' holds a shared borrow of it"));
    /* Same for HashMap keys */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.map as map\n"
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    var buf = vec.ByteBuf.new()\n"
        "    defer buf.deinit()\n"
        "    let _ = buf.push_str(\"key\")\n"
        "    var m = map.HashMap[str, i64].new()\n"
        "    defer m.deinit()\n"
        "    let _ = m.insert(buf.as_str(), 1)\n"
        "    buf.clear()\n"
        "    return 0\n"
        "}\n",
        "cannot mutably borrow 'buf' while 'm' holds a shared borrow of it"));
}

/* Mutating through a pointer while a value derived through it (and possibly pointing into
 * memory its target owns) is alive */
static void test_ownership_reborrows_through_pointers_rejected(OcTestCtx *ctx) {
    /* Slice through a pointer, then push through it (use after free) */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    var v = vec.Vec[i64].new()\n"
        "    defer v.deinit()\n"
        "    let _ = v.push(11)\n"
        "    let pv = &mut v\n"
        "    let s = pv.as_slice()\n"
        "    let _ = pv.push(2)\n"
        "    return s[0] as i32\n"
        "}\n",
        "cannot mutate through 'pv' while 's' holds a borrow derived from it"));
    /* Same through a field of the pointer's target */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "struct Box { items: vec.Vec[i64], pub fn deinit(take self) { self.items.deinit() } }\n"
        "fn main() -> i32 {\n"
        "    var b = Box { items: vec.Vec[i64].new() }\n"
        "    defer b.deinit()\n"
        "    let _ = b.items.push(1)\n"
        "    let pb = &mut b\n"
        "    let s = pb.items.as_slice()\n"
        "    let _ = pb.items.push(2)\n"
        "    return s[0] as i32\n"
        "}\n",
        "cannot mutate through 'pb' while 's' holds a borrow derived from it"));
    /* Passing the pointer to a `*mut` parameter */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "fn grow(v: *mut vec.Vec[i64]) { for i in 0..1000 { let _ = v.push(i as i64) } }\n"
        "fn main() -> i32 {\n"
        "    var v = vec.Vec[i64].new()\n"
        "    defer v.deinit()\n"
        "    let _ = v.push(1)\n"
        "    let pv = &mut v\n"
        "    let s = pv.as_slice()\n"
        "    grow(pv)\n"
        "    return s[0] as i32\n"
        "}\n",
        "cannot mutate through 'pv' while 's' holds a borrow derived from it"));
    /* Shared and mutable slices through one pointer */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    var v = vec.Vec[i64].new()\n"
        "    defer v.deinit()\n"
        "    let _ = v.push(1)\n"
        "    let pv = &mut v\n"
        "    let s = pv.as_slice()\n"
        "    let m = pv.as_mut_slice()\n"
        "    m[0] = 42\n"
        "    return s[0] as i32\n"
        "}\n",
        "cannot mutate through 'pv' while 's' holds a borrow derived from it"));
    /* Pointer and a slice through it in the same call */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "fn append_all(dst: *mut vec.Vec[i64], src: []i64) { for x in src { let _ = dst.push(x) } }\n"
        "fn main() -> i32 {\n"
        "    var v = vec.Vec[i64].new()\n"
        "    defer v.deinit()\n"
        "    let _ = v.push(1)\n"
        "    let pv = &mut v\n"
        "    append_all(pv, pv.as_slice())\n"
        "    return 0\n"
        "}\n",
        "overlapping mutable alias of 'v' in call arguments"));
    /* Element pointer through `get_mut`, then push through the parent */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    var v = vec.Vec[i64].new()\n"
        "    defer v.deinit()\n"
        "    let _ = v.push(1)\n"
        "    let pv = &mut v\n"
        "    if let e = pv.get_mut(0) {\n"
        "        let _ = pv.push(5)\n"
        "        e.* = 3\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "cannot mutate through 'pv' while 'e' holds a borrow derived from it"));
    /* Inside a function taking `*mut Vec` */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "fn f(v: *mut vec.Vec[i64]) -> i64 {\n"
        "    let s = v.as_slice()\n"
        "    let _ = v.push(1)\n"
        "    return s[0]\n"
        "}\n"
        "fn main() -> i32 { var v = vec.Vec[i64].new(); defer v.deinit(); let _ = v.push(3); return f(&mut v) as i32 }\n",
        "cannot mutate through 'v' while 's' holds a borrow derived from it"));
    /* Inside a `mut self` method */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "struct Bag {\n"
        "    items: vec.Vec[i64],\n"
        "    pub fn first_after_push(mut self) -> i64 {\n"
        "        let s = self.items.as_slice()\n"
        "        let _ = self.items.push(1)\n"
        "        return s[0]\n"
        "    }\n"
        "    pub fn deinit(take self) { self.items.deinit() }\n"
        "}\n"
        "fn main() -> i32 { var b = Bag { items: vec.Vec[i64].new() }; defer b.deinit(); return b.first_after_push() as i32 }\n",
        "cannot mutate through 'self' while 's' holds a borrow derived from it"));
    /* A slice returned by a function given the pointer */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "fn view(v: *vec.Vec[i64]) -> []i64 { return v.as_slice() }\n"
        "fn main() -> i32 {\n"
        "    var v = vec.Vec[i64].new()\n"
        "    defer v.deinit()\n"
        "    let _ = v.push(1)\n"
        "    let pv = &mut v\n"
        "    let s = view(pv)\n"
        "    let _ = pv.push(2)\n"
        "    return s[0] as i32\n"
        "}\n",
        "cannot mutate through 'pv' while 's' holds a borrow derived from it"));
    /* A view of one parameter stored in another, then freed */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "fn link(buf: *mut vec.ByteBuf, names: *mut vec.Vec[str]) {\n"
        "    let _ = names.push(buf.as_str())\n"
        "    buf.clear()\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    var b = vec.ByteBuf.new()\n"
        "    defer b.deinit()\n"
        "    var n = vec.Vec[str].new()\n"
        "    defer n.deinit()\n"
        "    link(&mut b, &mut n)\n"
        "    return 0\n"
        "}\n",
        "cannot mutate through 'buf' while 'names' holds a borrow derived from it"));
    /* A struct holding a slice through the pointer */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "struct View { s: []i64 }\n"
        "fn main() -> i32 {\n"
        "    var v = vec.Vec[i64].new()\n"
        "    defer v.deinit()\n"
        "    let _ = v.push(1)\n"
        "    let pv = &mut v\n"
        "    let w = View { s: pv.as_slice() }\n"
        "    let _ = pv.push(2)\n"
        "    return w.s[0] as i32\n"
        "}\n",
        "cannot mutate through 'pv' while 'w' holds a borrow derived from it"));
    /* An argument pointing into memory the receiver owns, in the same call */
    OC_EXPECT(ctx, expect_sema_error_contains(
        "import std.vec as vec\n"
        "struct Doc {\n"
        "    buf: vec.ByteBuf,\n"
        "    pub fn dup(mut self) -> bool { return self.buf.push_bytes(self.buf.as_slice()) }\n"
        "    pub fn deinit(take self) { self.buf.deinit() }\n"
        "}\n"
        "fn main() -> i32 { var d = Doc { buf: vec.ByteBuf.new() }; defer d.deinit(); let _ = d.dup(); return 0 }\n",
        "cannot mutate through 'self' while this argument borrows from it"));
}

/* Programs near those rules that stay valid */
static void test_ownership_stores_and_reborrows_allowed_e2e(OcTestCtx *ctx) {
    static const struct { const char *name; const char *code; int exit_code; } cases[] = {
        /* push_str copies bytes: the source buffer stays free to change */
        { "allowed_ok01",
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    var line = vec.ByteBuf.new()\n"
        "    defer line.deinit()\n"
        "    var out = vec.ByteBuf.new()\n"
        "    defer out.deinit()\n"
        "    let _ = line.push_str(\"abc\")\n"
        "    let _ = out.push_str(line.as_str())\n"
        "    line.clear()\n"
        "    return out.len() as i32\n"
        "}\n",
          3 },
        /* A reborrow used before mutating through the parent */
        { "allowed_ok02",
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    var v = vec.Vec[i64].new()\n"
        "    defer v.deinit()\n"
        "    let _ = v.push(1)\n"
        "    let pv = &mut v\n"
        "    if let e = pv.get_mut(0) {\n"
        "        e.* = 7\n"
        "    }\n"
        "    let _ = pv.push(2)\n"
        "    return pv.as_slice()[0] as i32\n"
        "}\n",
          7 },
        /* A slice of a mutable slice, written through both */
        { "allowed_ok03",
        "fn main() -> i32 {\n"
        "    var a: [4]i32 = [1, 2, 3, 4]\n"
        "    let m: []mut i32 = &mut a\n"
        "    let part = m[1..3]\n"
        "    part[0] = 9\n"
        "    m[3] = 1\n"
        "    return a[1]\n"
        "}\n",
          9 },
        /* Vec[*i32] of locals that outlive it */
        { "allowed_ok04",
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    let x: i32 = 4\n"
        "    let y: i32 = 5\n"
        "    var v = vec.Vec[*i32].new()\n"
        "    defer v.deinit()\n"
        "    let _ = v.push(&x)\n"
        "    let _ = v.push(&y)\n"
        "    var t: i32 = 0\n"
        "    for p in v.iter() { t += p.*.* }\n"
        "    return t\n"
        "}\n",
          9 },
        /* Storing through a parameter a reference that outlives the target */
        { "allowed_ok05",
        "struct Holder { p: ?*i32 }\n"
        "fn set(h: *mut Holder, p: *i32) { h.p = p }\n"
        "fn main() -> i32 {\n"
        "    let x: i32 = 5\n"
        "    var h = Holder { p: null }\n"
        "    set(&mut h, &x)\n"
        "    if let p = h.p { return p.* }\n"
        "    return 0\n"
        "}\n",
          5 },
        /* Writing a local buffer through `*mut dyn Writer` */
        { "allowed_ok06",
        "import std.io as io\n"
        "import std.vec as vec\n"
        "fn emit(w: *mut dyn io.Writer) {\n"
        "    var tmp: [3]u8 = [65, 66, 10]\n"
        "    let _ = w.write(tmp[0..3]) catch 0\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    var b = vec.ByteBuf.new()\n"
        "    defer b.deinit()\n"
        "    emit(&mut b)\n"
        "    return b.len() as i32\n"
        "}\n",
          3 },
        /* mem.swap of two Vecs */
        { "allowed_ok07",
        "import std.mem as mem\n"
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    var a = vec.Vec[i32].new()\n"
        "    defer a.deinit()\n"
        "    var b = vec.Vec[i32].new()\n"
        "    defer b.deinit()\n"
        "    let _ = b.push(3)\n"
        "    mem.swap(&mut a, &mut b)\n"
        "    let _ = a.push(4)\n"
        "    let _ = b.push(1)\n"
        "    return a.len() as i32\n"
        "}\n",
          2 },
        /* Methods through a `*mut Vec` parameter */
        { "allowed_ok08",
        "import std.vec as vec\n"
        "fn total(v: *mut vec.Vec[i64]) -> i64 {\n"
        "    let _ = v.push(10)\n"
        "    var t: i64 = 0\n"
        "    for x in v.as_slice() { t += x }\n"
        "    let _ = v.push(1)\n"
        "    return t\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    var v = vec.Vec[i64].new()\n"
        "    defer v.deinit()\n"
        "    let _ = v.push(5)\n"
        "    return total(&mut v) as i32\n"
        "}\n",
          15 },
        /* HashMap[str, i64] with static keys */
        { "allowed_ok09",
        "import std.map as map\n"
        "fn main() -> i32 {\n"
        "    var m = map.HashMap[str, i64].new()\n"
        "    defer m.deinit()\n"
        "    let _ = m.insert(\"a\", 1)\n"
        "    let _ = m.insert(\"b\", 2)\n"
        "    return m.len() as i32\n"
        "}\n",
          2 },
        /* HashMap.remove with a local key */
        { "allowed_ok10",
        "import std.map as map\n"
        "fn main() -> i32 {\n"
        "    var m = map.HashMap[str, i64].new()\n"
        "    defer m.deinit()\n"
        "    let _ = m.insert(\"a\", 1)\n"
        "    var k: str = \"a\"\n"
        "    if let old = m.remove(&k) { k = \"b\" }\n"
        "    return m.len() as i32\n"
        "}\n",
          0 },
        /* fmt.print with a tuple of borrowed values */
        { "allowed_ok11",
        "import std.fmt as fmt\n"
        "fn main() -> i32 {\n"
        "    let name: str = \"x\"\n"
        "    var n: i64 = 3\n"
        "    fmt.print(\"{} = {}\\n\", (name, n))\n"
        "    n += 1\n"
        "    return n as i32\n"
        "}\n",
          4 },
        /* Reading one field of self while pushing to another */
        { "allowed_ok12",
        "import std.vec as vec\n"
        "struct Rec {\n"
        "    items: vec.Vec[i64],\n"
        "    name: vec.ByteBuf,\n"
        "    pub fn add_name_len(mut self) {\n"
        "        let n = self.name.as_str()\n"
        "        let _ = self.items.push(n.len as i64)\n"
        "    }\n"
        "    pub fn deinit(take self) { self.items.deinit(); self.name.deinit() }\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    var r = Rec { items: vec.Vec[i64].new(), name: vec.ByteBuf.new() }\n"
        "    defer r.deinit()\n"
        "    let _ = r.name.push_str(\"abcd\")\n"
        "    r.add_name_len()\n"
        "    if let x = r.items.get(0) { return x.* as i32 }\n"
        "    return 0\n"
        "}\n",
          4 },
        /* fmt.write copying a borrowed string */
        { "allowed_ok13",
        "import std.fmt as fmt\n"
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    var out = vec.ByteBuf.new()\n"
        "    defer out.deinit()\n"
        "    var label = vec.ByteBuf.new()\n"
        "    defer label.deinit()\n"
        "    let _ = label.push_str(\"n\")\n"
        "    let _ = fmt.write(&mut out, \"{}={}\", (label.as_str(), 42))\n"
        "    label.clear()\n"
        "    return out.len() as i32\n"
        "}\n",
          4 },
        /* Vec[Vec[i64]] with get_mut and moves */
        { "allowed_ok14",
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    var grid = vec.Vec[vec.Vec[i64]].new()\n"
        "    defer grid.deinit()\n"
        "    var r0 = vec.Vec[i64].new()\n"
        "    let _ = r0.push(5)\n"
        "    let _ = grid.push(r0)\n"
        "    if let m = grid.get_mut(0) { let _ = m.push(6) }\n"
        "    var t: i64 = 0\n"
        "    if let row = grid.get(0) { for x in row.as_slice() { t += x } }\n"
        "    let _ = grid.push(vec.Vec[i64].new())\n"
        "    return t as i32\n"
        "}\n",
          11 },
        /* Copies of a pointer parameter */
        { "allowed_ok15",
        "fn bump(c: *mut i64) {\n"
        "    let a = c\n"
        "    let b = c\n"
        "    a.* = a.* + 1\n"
        "    b.* = b.* + 1\n"
        "}\n"
        "fn main() -> i32 { var n: i64 = 0; bump(&mut n); bump(&mut n); return n as i32 }\n",
          4 },
        /* A value copied out through `self` passed back to a `mut self` method */
        { "allowed_ok16",
        "struct P {\n"
        "    words: []str,\n"
        "    pos: usize,\n"
        "    fn peek(self) -> str { return self.words[self.pos] }\n"
        "    fn eat(mut self, w: str) -> usize {\n"
        "        self.pos += 1\n"
        "        return w.len\n"
        "    }\n"
        "    fn step(mut self) -> usize {\n"
        "        let w = self.peek()\n"
        "        return self.eat(w)\n"
        "    }\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    var ws: [2]str = [\"ab\", \"cde\"]\n"
        "    var p = P { words: ws[0..2], pos: 0 }\n"
        "    let a = p.step()\n"
        "    let b = p.step()\n"
        "    return (a + b) as i32\n"
        "}\n",
          5 },
        /* A loop-body borrow ends when `break` leaves the body */
        { "allowed_break_borrow",
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    var b = vec.ByteBuf.new()\n"
        "    let _ = b.push_str(\"hi\")\n"
        "    var n: usize = 0\n"
        "    for i in 0..4 {\n"
        "        let s = b.as_str()\n"
        "        if i == 2 { break }\n"
        "        n += s.len\n"
        "    }\n"
        "    b.deinit()\n"
        "    return n as i32\n"
        "}\n",
          4 },
        /* ... and when `continue` does: the next iteration may change the buffer */
        { "allowed_continue_borrow",
        "import std.vec as vec\n"
        "fn main() -> i32 {\n"
        "    var b = vec.ByteBuf.new()\n"
        "    defer b.deinit()\n"
        "    var i: i32 = 0\n"
        "    while i < 3 {\n"
        "        let _ = b.push('x')\n"
        "        i += 1\n"
        "        let s = b.as_str()\n"
        "        if s.len == 1 { continue }\n"
        "    }\n"
        "    return b.len() as i32\n"
        "}\n",
          3 },
        /* A container holding many distinct POD struct types does not overflow the store-leaf
         * set and falsely claim it can store an unrelated `str` borrow */
        { "allowed_large_struct_store_leaves",
        "import std.vec as vec\n"
        "struct P0 { v: u32 }\nstruct P1 { v: u32 }\nstruct P2 { v: u32 }\nstruct P3 { v: u32 }\n"
        "struct P4 { v: u32 }\nstruct P5 { v: u32 }\nstruct P6 { v: u32 }\nstruct P7 { v: u32 }\n"
        "struct P8 { v: u32 }\nstruct P9 { v: u32 }\nstruct P10 { v: u32 }\nstruct P11 { v: u32 }\n"
        "struct P12 { v: u32 }\nstruct P13 { v: u32 }\nstruct P14 { v: u32 }\nstruct P15 { v: u32 }\n"
        "struct P16 { v: u32 }\nstruct P17 { v: u32 }\nstruct P18 { v: u32 }\nstruct P19 { v: u32 }\n"
        "struct P20 { v: u32 }\nstruct P21 { v: u32 }\nstruct P22 { v: u32 }\nstruct P23 { v: u32 }\n"
        "struct P24 { v: u32 }\nstruct P25 { v: u32 }\nstruct P26 { v: u32 }\nstruct P27 { v: u32 }\n"
        "struct P28 { v: u32 }\nstruct P29 { v: u32 }\nstruct P30 { v: u32 }\nstruct P31 { v: u32 }\n"
        "struct P32 { v: u32 }\nstruct P33 { v: u32 }\nstruct P34 { v: u32 }\nstruct P35 { v: u32 }\n"
        "struct P36 { v: u32 }\nstruct P37 { v: u32 }\nstruct P38 { v: u32 }\nstruct P39 { v: u32 }\n"
        "struct P40 { v: u32 }\nstruct P41 { v: u32 }\nstruct P42 { v: u32 }\nstruct P43 { v: u32 }\n"
        "struct P44 { v: u32 }\nstruct P45 { v: u32 }\nstruct P46 { v: u32 }\nstruct P47 { v: u32 }\n"
        "struct P48 { v: u32 }\nstruct P49 { v: u32 }\n"
        "struct Big {\n"
        "    f0: P0, f1: P1, f2: P2, f3: P3, f4: P4, f5: P5, f6: P6, f7: P7, f8: P8, f9: P9,\n"
        "    f10: P10, f11: P11, f12: P12, f13: P13, f14: P14, f15: P15, f16: P16, f17: P17, f18: P18, f19: P19,\n"
        "    f20: P20, f21: P21, f22: P22, f23: P23, f24: P24, f25: P25, f26: P26, f27: P27, f28: P28, f29: P29,\n"
        "    f30: P30, f31: P31, f32: P32, f33: P33, f34: P34, f35: P35, f36: P36, f37: P37, f38: P38, f39: P39,\n"
        "    f40: P40, f41: P41, f42: P42, f43: P43, f44: P44, f45: P45, f46: P46, f47: P47, f48: P48, f49: P49,\n"
        "    text: vec.ByteBuf,\n"
        "    fn push_s(mut self, s: str) { let _ = self.text.push_str(s) }\n"
        "    fn deinit(take self) { self.text.deinit() }\n"
        "}\n"
        "fn add_local(b: *mut Big) {\n"
        "    var tmp = vec.ByteBuf.new()\n"
        "    let _ = tmp.push_str(\"ok\")\n"
        "    b.push_s(tmp.as_str())\n"
        "    tmp.deinit()\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    var b = Big {\n"
        "        f0: P0 { v: 0 }, f1: P1 { v: 0 }, f2: P2 { v: 0 }, f3: P3 { v: 0 }, f4: P4 { v: 0 },\n"
        "        f5: P5 { v: 0 }, f6: P6 { v: 0 }, f7: P7 { v: 0 }, f8: P8 { v: 0 }, f9: P9 { v: 0 },\n"
        "        f10: P10 { v: 0 }, f11: P11 { v: 0 }, f12: P12 { v: 0 }, f13: P13 { v: 0 }, f14: P14 { v: 0 },\n"
        "        f15: P15 { v: 0 }, f16: P16 { v: 0 }, f17: P17 { v: 0 }, f18: P18 { v: 0 }, f19: P19 { v: 0 },\n"
        "        f20: P20 { v: 0 }, f21: P21 { v: 0 }, f22: P22 { v: 0 }, f23: P23 { v: 0 }, f24: P24 { v: 0 },\n"
        "        f25: P25 { v: 0 }, f26: P26 { v: 0 }, f27: P27 { v: 0 }, f28: P28 { v: 0 }, f29: P29 { v: 0 },\n"
        "        f30: P30 { v: 0 }, f31: P31 { v: 0 }, f32: P32 { v: 0 }, f33: P33 { v: 0 }, f34: P34 { v: 0 },\n"
        "        f35: P35 { v: 0 }, f36: P36 { v: 0 }, f37: P37 { v: 0 }, f38: P38 { v: 0 }, f39: P39 { v: 0 },\n"
        "        f40: P40 { v: 0 }, f41: P41 { v: 0 }, f42: P42 { v: 0 }, f43: P43 { v: 0 }, f44: P44 { v: 0 },\n"
        "        f45: P45 { v: 0 }, f46: P46 { v: 0 }, f47: P47 { v: 0 }, f48: P48 { v: 0 }, f49: P49 { v: 0 },\n"
        "        text: vec.ByteBuf.new(),\n"
        "    }\n"
        "    add_local(&mut b)\n"
        "    let n = b.text.len() as i32\n"
        "    b.deinit()\n"
        "    return n\n"
        "}\n",
          2 },
    };
    for (size_t i = 0; i < OC_ARRAY_LEN(cases); i++) {
        int ec = -1;
        OC_EXPECT(ctx, build_and_run_single(cases[i].name, cases[i].code, OC_OPT_O0, &ec));
        OC_EXPECT_EQ_U64(ctx, (uint64_t)ec, (uint64_t)cases[i].exit_code);
    }
}

void oc_register_ownership_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "ownership.parse_and_receivers", test_ownership_parse_and_receivers);
    oc_run_test(ctx, "ownership.moves_and_control_flow_e2e", test_ownership_moves_and_control_flow_e2e);
    oc_run_test(ctx, "ownership.nested_vec_and_std_e2e", test_ownership_nested_vec_and_std_e2e);
    oc_run_test(ctx, "ownership.p50_p51_and_moves_rejected", test_ownership_p50_p51_and_moves_rejected);
    oc_run_test(ctx, "ownership.leaks_and_control_flow_rejected", test_ownership_leaks_and_control_flow_rejected);
    oc_run_test(ctx, "ownership.audit_unsafe_completeness", test_ownership_audit_unsafe_completeness);
    oc_run_test(ctx, "ownership.stored_references_rejected", test_ownership_stored_references_rejected);
    oc_run_test(ctx, "ownership.reborrows_through_pointers_rejected", test_ownership_reborrows_through_pointers_rejected);
    oc_run_test(ctx, "ownership.stores_and_reborrows_allowed_e2e", test_ownership_stores_and_reborrows_allowed_e2e);
}
