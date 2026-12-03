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
        "fn main() -> i32 {\n"
        "    var live: i64 = 0\n"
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

void oc_register_ownership_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "ownership.parse_and_receivers", test_ownership_parse_and_receivers);
    oc_run_test(ctx, "ownership.moves_and_control_flow_e2e", test_ownership_moves_and_control_flow_e2e);
    oc_run_test(ctx, "ownership.nested_vec_and_std_e2e", test_ownership_nested_vec_and_std_e2e);
    oc_run_test(ctx, "ownership.p50_p51_and_moves_rejected", test_ownership_p50_p51_and_moves_rejected);
    oc_run_test(ctx, "ownership.leaks_and_control_flow_rejected", test_ownership_leaks_and_control_flow_rejected);
    oc_run_test(ctx, "ownership.audit_unsafe_completeness", test_ownership_audit_unsafe_completeness);
}
