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

/* Compiles `code` (with the repository root and the working directory on the import path),
 * runs it, and stores its exit code. Prints diagnostics on a compile failure. */
static bool build_and_run(const char *name, const char *code, OcOptLevel opt, int *out_exit_code) {
    OcStrBuf path;
    oc_strbuf_init(&path);
    oc_strbuf_push_fmt(&path, "oc_iface_%s.oct", name);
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
    OcStrBuf asm_buf, exe_path, cmd;
    oc_strbuf_init(&asm_buf);
    oc_strbuf_init(&exe_path);
    oc_strbuf_init(&cmd);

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
        oc_strbuf_push_fmt(&exe_path, "oc_iface_%s_O%d%s", name, (int)opt, tinfo->exe_ext);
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

static bool run_expect_zero(OcTestCtx *ctx, const char *name, const char *code) {
    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        int ec = -1;
        if (!build_and_run(name, code, levels[i], &ec)) return false;
        if (ec != 0) {
            fprintf(stderr, "  [%s] '%s' at -O%d exited with %d\n", ctx->current_test, name,
                    (int)levels[i], ec);
            return false;
        }
    }
    return true;
}

/* True if analyzing `code` fails with an error containing `needle` (and, when given, a note
 * containing `note_needle`). */
static bool expect_sema_error(const char *code, const char *needle, const char *note_needle) {
    const char *path = "oc_iface_err_tmp.oct";
    if (!write_temp_file(path, code)) return false;
    const char *spaths[2] = { OC_SOURCE_DIR, "." };
    OcLoadOptions lopts = { .search_paths = spaths, .search_path_count = 2u };
    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcProgram prog;
    OcSemaResult sema;
    memset(&prog, 0, sizeof(prog));
    memset(&sema, 0, sizeof(sema));

    bool loaded = oc_program_load(path, &lopts, &diag, &prog);
    bool sema_ok = false;
    if (loaded && !oc_diag_has_errors(&diag)) {
        sema_ok = oc_sema_analyze_program(&prog, &diag, &sema);
    }
    bool found_err = false;
    bool found_note = (note_needle == NULL);
    for (size_t i = 0; i < diag.count; i++) {
        if (diag.items[i].severity == OC_DIAG_ERROR && strstr(diag.items[i].message, needle) != NULL) {
            found_err = true;
        }
        if (note_needle != NULL && diag.items[i].severity == OC_DIAG_NOTE &&
            strstr(diag.items[i].message, note_needle) != NULL) {
            found_note = true;
        }
    }
    bool pass = !sema_ok && found_err && found_note;
    if (!pass) {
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
    return pass;
}

/* 1. Parsing: interface and impl items, bounds, `dyn` types; `interface`, `impl` and `dyn`
 *    stay usable as ordinary identifiers. */
static void test_interfaces_parse(OcTestCtx *ctx) {
    const char *code =
        "pub interface Iter[T] {\n"
        "    fn next(mut self) -> ?T\n"
        "    fn size(self) -> usize\n"
        "}\n"
        "impl[T] Iter[*T] for Walk[T] {\n"
        "    fn next(mut self) -> ?*T { return null }\n"
        "    fn size(self) -> usize { return 0 }\n"
        "}\n"
        "fn sort[T: Ord + Eq, U](xs: []mut T, w: *mut dyn Writer) {}\n"
        "fn interface(impl: i32, dyn: i32) -> i32 { return impl + dyn }\n";

    OcSourceFile src;
    OC_EXPECT(ctx, oc_source_from_memory("iface.oct", oc_str_from_cstr(code), &src) == OC_FILE_OK);
    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcTokenList toks;
    oc_token_list_init(&toks);
    OcLexer lex;
    oc_lexer_init(&lex, &src, &diag);
    bool lexed = oc_lexer_tokenize_all(&lex, &toks);
    OcModule mod;
    oc_module_init(&mod, &src);
    bool parsed = lexed && oc_parse_module(&src, &toks, &diag, &mod);
    if (!parsed) oc_diag_print_all(&diag, stderr);

    bool shape_ok = parsed && mod.item_count == 4u;
    if (shape_ok) {
        const OcItem *iface = mod.items[0];
        const OcItem *impl = mod.items[1];
        const OcItem *sort = mod.items[2];
        const OcItem *plain = mod.items[3];
        shape_ok = iface->kind == OC_ITEM_INTERFACE && iface->is_pub &&
                   iface->as.interface_decl.generic_param_count == 1u &&
                   iface->as.interface_decl.method_count == 2u &&
                   iface->as.interface_decl.methods[0]->as.fn_decl.body == NULL &&
                   impl->kind == OC_ITEM_IMPL && impl->as.impl_decl.generic_param_count == 1u &&
                   impl->as.impl_decl.method_count == 2u &&
                   impl->as.impl_decl.iface != NULL && impl->as.impl_decl.target != NULL &&
                   sort->kind == OC_ITEM_FN && sort->as.fn_decl.generic_param_count == 2u &&
                   sort->as.fn_decl.generic_params[0].bound_count == 2u &&
                   sort->as.fn_decl.generic_params[1].bound_count == 0u &&
                   sort->as.fn_decl.param_count == 2u &&
                   sort->as.fn_decl.params[1].type->kind == OC_TYPE_PTR &&
                   sort->as.fn_decl.params[1].type->as.ptr.elem->kind == OC_TYPE_DYN &&
                   plain->kind == OC_ITEM_FN;
    }

    oc_module_destroy(&mod);
    oc_token_list_free(&toks);
    oc_diag_destroy(&diag);
    oc_source_free(&src);
    OC_EXPECT(ctx, parsed);
    OC_EXPECT(ctx, shape_ok);
}

/* 2. Declarations, impls, static and generic dispatch, impls on primitives and enums,
 *    generic interfaces, bounds on functions and structs, static interface functions. */
static void test_interfaces_static_dispatch_e2e(OcTestCtx *ctx) {
    const char *code =
        "interface Shape {\n"
        "    fn area(self) -> i64\n"
        "    fn scale(mut self, k: i64)\n"
        "}\n"
        "interface Default {\n"
        "    fn default() -> Self\n"
        "}\n"
        "interface Box[T] {\n"
        "    fn get(self) -> T\n"
        "}\n"
        "struct Rect { w: i64, h: i64 }\n"
        "impl Shape for Rect {\n"
        "    fn area(self) -> i64 { return self.w * self.h }\n"
        "    fn scale(mut self, k: i64) { self.w *= k; self.h *= k }\n"
        "}\n"
        "impl Default for Rect {\n"
        "    fn default() -> Self { return Rect { w: 1, h: 1 } }\n"
        "}\n"
        "impl Default for i64 {\n"
        "    fn default() -> Self { return 42 }\n"
        "}\n"
        "impl Shape for i64 {\n"
        "    fn area(self) -> i64 { return self * self }\n"
        "    fn scale(mut self, k: i64) { self = self * k }\n"
        "}\n"
        "enum Tok { Num(i64), Neg(i64), Zero }\n"
        "impl Box[i64] for Tok {\n"
        "    fn get(self) -> i64 {\n"
        "        match self {\n"
        "            Tok.Num(n) => { return n }\n"
        "            Tok.Neg(n) => { return -n }\n"
        "            Tok.Zero => { return 0 }\n"
        "        }\n"
        "    }\n"
        "}\n"
        "struct Cell[T] { v: T }\n"
        "impl[T] Box[T] for Cell[T] {\n"
        "    fn get(self) -> T { return self.v }\n"
        "}\n"
        "fn total_area[T: Shape](xs: []T) -> i64 {\n"
        "    var t: i64 = 0\n"
        "    for x in xs { t += x.area() }\n"
        "    return t\n"
        "}\n"
        "fn make[T: Default]() -> T { return T.default() }\n"
        "fn unbox[B: Box[i64]](b: B) -> i64 { return b.get() }\n"
        "struct Pair[K: Shape, V] { k: K, v: V }\n"
        "fn main() -> i32 {\n"
        "    var r = Rect { w: 2, h: 3 }\n"
        "    if r.area() != 6 { return 1 }\n"
        "    r.scale(2)\n"
        "    if r.area() != 24 { return 2 }\n"
        "    let rs: [2]Rect = [Rect { w: 1, h: 2 }, Rect { w: 3, h: 3 }]\n"
        "    if total_area(rs[..]) != 11 { return 3 }\n"
        "    if make[Rect]().area() != 1 or make[i64]() != 42 { return 4 }\n"
        "    if Rect.default().w != 1 { return 5 }\n"
        "    var n: i64 = 5\n"
        "    if n.area() != 25 { return 6 }\n"
        "    n.scale(3)\n"
        "    if n != 15 { return 7 }\n"
        "    if Tok.Neg(4).get() != -4 or unbox(Tok.Num(9)) != 9 { return 8 }\n"
        "    let c = Cell[i64] { v: 11 }\n"
        "    if c.get() != 11 or unbox(c) != 11 { return 9 }\n"
        "    let cs = Cell[str] { v: \"hi\" }\n"
        "    if cs.get().len != 2 { return 10 }\n"
        "    let p = Pair[i64, bool] { k: 3, v: true }\n"
        "    if p.k.area() != 9 or not p.v { return 11 }\n"
        "    return 0\n"
        "}\n";
    OC_EXPECT(ctx, run_expect_zero(ctx, "static", code));
}

/* 3. `*dyn` fat pointers: coercion, vtable calls, mutable calls, optional dyn pointers,
 *    dyn pointers in arrays, struct fields and parameters. */
static void test_interfaces_dyn_dispatch_e2e(OcTestCtx *ctx) {
    const char *code =
        "interface Shape {\n"
        "    fn area(self) -> i64\n"
        "    fn scale(mut self, k: i64)\n"
        "    fn sides(self) -> i64\n"
        "}\n"
        "struct Rect { w: i64, h: i64 }\n"
        "struct Square { s: i64 }\n"
        "impl Shape for Rect {\n"
        "    fn area(self) -> i64 { return self.w * self.h }\n"
        "    fn scale(mut self, k: i64) { self.w *= k; self.h *= k }\n"
        "    fn sides(self) -> i64 { return 4 }\n"
        "}\n"
        "impl Shape for Square {\n"
        "    fn area(self) -> i64 { return self.s * self.s }\n"
        "    fn scale(mut self, k: i64) { self.s *= k }\n"
        "    fn sides(self) -> i64 { return 4 }\n"
        "}\n"
        "impl Shape for i64 {\n"
        "    fn area(self) -> i64 { return 0 }\n"
        "    fn scale(mut self, k: i64) { self = self + k }\n"
        "    fn sides(self) -> i64 { return self }\n"
        "}\n"
        "fn total(shapes: []*dyn Shape) -> i64 {\n"
        "    var t: i64 = 0\n"
        "    for s in shapes { t += s.area() + s.sides() }\n"
        "    return t\n"
        "}\n"
        "fn grow(s: *mut dyn Shape) { s.scale(2) }\n"
        "fn area_or(s: ?*dyn Shape, fallback: i64) -> i64 {\n"
        "    if let x = s { return x.area() }\n"
        "    return fallback\n"
        "}\n"
        "struct Holder {\n"
        "    target: *mut dyn Shape,\n"
        "    fn bump(mut self) { self.target.scale(10) }\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    var r = Rect { w: 2, h: 3 }\n"
        "    var q = Square { s: 4 }\n"
        "    var n: i64 = 7\n"
        "    {\n"
        "        let all: [3]*dyn Shape = [&r, &q, &n]\n"
        "        if total(all[..]) != 6 + 4 + 16 + 4 + 0 + 7 { return 1 }\n"
        "    }\n"
        "    grow(&mut r)\n"
        "    grow(&mut q)\n"
        "    grow(&mut n)\n"
        "    if r.area() != 24 or q.area() != 64 or n != 9 { return 2 }\n"
        "    if area_or(null, -1) != -1 or area_or(&q, 0) != 64 { return 3 }\n"
        "    {\n"
        "        var h = Holder { target: &mut q }\n"
        "        h.bump()\n"
        "    }\n"
        "    if q.s != 80 { return 4 }\n"
        "    let d: *mut dyn Shape = &mut r\n"
        "    let ro: *dyn Shape = d\n"
        "    if ro.area() != 24 { return 5 }\n"
        "    return 0\n"
        "}\n";
    OC_EXPECT(ctx, run_expect_zero(ctx, "dyn", code));
}

/* 4. Built-in `Eq` / `Ord` / `Hash`: operators on user types, `@derive`, hand-written impls,
 *    the prelude impls for primitives (including content comparison of `str`). */
static void test_interfaces_builtins_e2e(OcTestCtx *ctx) {
    const char *code =
        "@derive(Eq, Ord, Hash)\n"
        "struct Ver { major: i32, minor: i32, tag: str }\n"
        "@derive(Eq, Hash)\n"
        "enum Shape { Dot, Circle(i64), Box(i64, i64) }\n"
        "@derive(Eq, Ord)\n"
        "enum Level { Low, Mid, High }\n"
        "struct Money { cents: i64 }\n"
        "impl Eq for Money {\n"
        "    fn eq(self, other: *Self) -> bool { return self.cents / 100 == other.cents / 100 }\n"
        "}\n"
        "impl Ord for Money {\n"
        "    fn cmp(self, other: *Self) -> Ordering {\n"
        "        let mine: i64 = self.cents / 100\n"
        "        let theirs: i64 = other.cents / 100\n"
        "        return mine.cmp(&theirs)\n"
        "    }\n"
        "}\n"
        "fn max_of[T: Ord](a: T, b: T) -> T {\n"
        "    if a < b { return b }\n"
        "    return a\n"
        "}\n"
        "fn same[T: Eq](a: *T, b: *T) -> bool { return a.* == b.* }\n"
        "fn main() -> i32 {\n"
        "    let a = Ver { major: 1, minor: 2, tag: \"a\" }\n"
        "    let b = Ver { major: 1, minor: 10, tag: \"a\" }\n"
        "    let c = Ver { major: 1, minor: 2, tag: \"b\" }\n"
        "    if a == b or not (a != b) { return 1 }\n"
        "    if not (a < b) or a >= b or not (b > a) or not (a <= a) { return 2 }\n"
        "    if not (a < c) or a.hash() == c.hash() { return 3 }\n"
        "    if a.hash() != (Ver { major: 1, minor: 2, tag: \"a\" }).hash() { return 4 }\n"
        "    let s1 = Shape.Box(3, 4)\n"
        "    let s2 = Shape.Box(3, 4)\n"
        "    if s1 != s2 or s1 == Shape.Box(4, 3) or s1 == Shape.Dot { return 5 }\n"
        "    if s1.hash() != s2.hash() { return 6 }\n"
        "    if not (Level.Low < Level.High) or Level.Mid > Level.High { return 7 }\n"
        "    if (Money { cents: 150 }) != (Money { cents: 199 }) { return 8 }\n"
        "    if not ((Money { cents: 99 }) < (Money { cents: 100 })) { return 9 }\n"
        "    if max_of(3, 9) != 9 or max_of(b, a).minor != 10 { return 10 }\n"
        "    let dot = Shape.Dot\n"
        "    if not same(&a, &a) or same(&s1, &dot) { return 11 }\n"
        "    let x: str = \"apple\"\n"
        "    let y: str = \"apples\"\n"
        "    if not (x < y) or x == y or not (\"pear\" > x) or x != \"apple\" { return 12 }\n"
        "    if x.hash() == y.hash() or x.hash() != \"apple\".hash() { return 13 }\n"
        "    let i: i64 = 4\n"
        "    let j: i64 = 9\n"
        "    if i.cmp(&j) != Ordering.Less or j.cmp(&i) != Ordering.Greater { return 14 }\n"
        "    let yes = true\n"
        "    let no = false\n"
        "    if yes.cmp(&no) != Ordering.Greater or 2.5 == 2.0 { return 15 }\n"
        "    match x {\n"
        "        \"apple\" => {}\n"
        "        _ => { return 16 }\n"
        "    }\n"
        "    return 0\n"
        "}\n";
    OC_EXPECT(ctx, run_expect_zero(ctx, "builtins", code));
}

/* 5. `Iterator[T]` driving `for x in it`: by value, through `*mut`, from a temporary,
 *    with an index, with `break` / `continue`, and over `Vec.iter()`. */
static void test_interfaces_iterator_e2e(OcTestCtx *ctx) {
    const char *code =
        "import std.vec as vec\n"
        "struct Countdown { n: i32 }\n"
        "impl Iterator[i32] for Countdown {\n"
        "    fn next(mut self) -> ?i32 {\n"
        "        if self.n == 0 { return null }\n"
        "        self.n -= 1\n"
        "        return self.n + 1\n"
        "    }\n"
        "}\n"
        "fn drain(it: *mut Countdown) -> i32 {\n"
        "    var s: i32 = 0\n"
        "    for x in it { s += x }\n"
        "    return s\n"
        "}\n"
        "fn sum_all[I: Iterator[i32]](it: I) -> i32 {\n"
        "    var t: i32 = 0\n"
        "    var own = it\n"
        "    for x in own { t += x }\n"
        "    return t\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    var c = Countdown { n: 4 }\n"
        "    var sum: i32 = 0\n"
        "    for x in c { sum += x }\n"
        "    if sum != 10 or c.n != 0 { return 1 }\n"
        "    var d = Countdown { n: 3 }\n"
        "    if drain(&mut d) != 6 { return 2 }\n"
        "    var seen: usize = 0\n"
        "    for i, x in (Countdown { n: 5 }) {\n"
        "        if x == 4 { continue }\n"
        "        if x == 2 { break }\n"
        "        seen += i\n"
        "    }\n"
        "    if seen != 0 + 2 { return 3 }\n"
        "    if sum_all(Countdown { n: 3 }) != 6 { return 4 }\n"
        "    with v = vec.Vec[i64].new() {\n"
        "        let _ = v.push(5)\n"
        "        let _ = v.push(7)\n"
        "        var t: i64 = 0\n"
        "        for p in v.iter() { t += p.* }\n"
        "        if t != 12 { return 5 }\n"
        "    }\n"
        "    return 0\n"
        "}\n";
    OC_EXPECT(ctx, run_expect_zero(ctx, "iter", code));
}

/* 6. The standard-library users: `std.io.Writer` behind `std.fmt`, `std.mem.Allocator`,
 *    `std.sort.sort[T: Ord]`. */
static void test_interfaces_std_users_e2e(OcTestCtx *ctx) {
    const char *code =
        "import std.io as io\n"
        "import std.vec as vec\n"
        "import std.fmt as fmt\n"
        "import std.mem as mem\n"
        "import std.sort as sort\n"
        "import std.str as strings\n"
        "@derive(Eq, Ord)\n"
        "struct Pair { a: i32, b: i32 }\n"
        "struct Counter { bytes: usize }\n"
        "impl io.Writer for Counter {\n"
        "    fn write(mut self, bytes: []u8) -> usize ! io.IoError {\n"
        "        self.bytes += bytes.len\n"
        "        return bytes.len\n"
        "    }\n"
        "}\n"
        "struct Broken { calls: i32 }\n"
        "impl io.Writer for Broken {\n"
        "    fn write(mut self, bytes: []u8) -> usize ! io.IoError {\n"
        "        self.calls += 1\n"
        "        return io.IoError.WriteFailed\n"
        "    }\n"
        "}\n"
        "struct Res {\n"
        "    id: i64,\n"
        "    pub fn deinit(take self) {}\n"
        "}\n"
        "impl Eq for Res { fn eq(self, other: *Self) -> bool { return self.id == other.id } }\n"
        "impl Ord for Res { fn cmp(self, other: *Self) -> Ordering { return self.id.cmp(&other.id) } }\n"
        "fn grab(al: *dyn mem.Allocator, n: usize) -> usize {\n"
        "    if let blk = al.alloc(n) { return blk.len }\n"
        "    return 0\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    var xs: [7]i64 = [5, -1, 9, 3, 3, 0, 12]\n"
        "    sort.sort(xs[..])\n"
        "    if not sort.is_sorted(xs[..]) or xs[0] != -1 or xs[6] != 12 { return 1 }\n"
        "    var ps: [3]Pair = [Pair { a: 2, b: 1 }, Pair { a: 1, b: 5 }, Pair { a: 1, b: 2 }]\n"
        "    sort.sort(ps[..])\n"
        "    if ps[0].b != 2 or ps[1].b != 5 or ps[2].a != 2 { return 2 }\n"
        "    var words: [4]str = [\"pear\", \"apple\", \"fig\", \"app\"]\n"
        "    sort.sort(words[..])\n"
        "    if not strings.eq(words[0], \"app\") or not strings.eq(words[3], \"pear\") { return 3 }\n"
        "    var none: [0]i32 = []\n"
        "    sort.sort(none[..])\n"
        "    with buf = vec.ByteBuf.new() {\n"
        "        if not fmt.write_str(&mut buf, \"n=\") { return 4 }\n"
        "        if not fmt.write_i64(&mut buf, -42) { return 4 }\n"
        "        if not fmt.write_byte(&mut buf, ' ') { return 4 }\n"
        "        if not fmt.write_hex(&mut buf, 255) { return 4 }\n"
        "        if not fmt.write_u64(&mut buf, 0) { return 4 }\n"
        "        if not fmt.write_bool(&mut buf, true) { return 4 }\n"
        "        if not strings.eq(buf.as_str(), \"n=-42 0xff0true\") { return 5 }\n"
        "    }\n"
        "    var cnt = Counter { bytes: 0 }\n"
        "    let _ = fmt.write_u64(&mut cnt, 12345)\n"
        "    if cnt.bytes != 5 { return 6 }\n"
        "    var bad = Broken { calls: 0 }\n"
        "    if fmt.write_str(&mut bad, \"x\") or bad.calls != 1 { return 7 }\n"
        "    var out = io.Stdout.new()\n"
        "    if not fmt.write_str(&mut out, \"interfaces\\n\") { return 8 }\n"
        "    with ar = mem.Arena.new(64) {\n"
        "        if grab(&ar, 16) != 16 or grab(&ar, 100) != 0 { return 9 }\n"
        "    }\n"
        "    with rs = vec.Vec[Res].new() {\n"
        "        let _ = rs.push(Res { id: 5 })\n"
        "        let _ = rs.push(Res { id: 1 })\n"
        "        let _ = rs.push(Res { id: 3 })\n"
        "        sort.sort(rs.as_mut_slice())\n"
        "        if not sort.is_sorted(rs.as_slice()) { return 10 }\n"
        "        let first = Res { id: 1 }\n"
        "        var ok = false\n"
        "        if let p = rs.get(0) { ok = p.* == first }\n"
        "        first.deinit()\n"
        "        if not ok { return 11 }\n"
        "    }\n"
        "    return 0\n"
        "}\n";
    OC_EXPECT(ctx, run_expect_zero(ctx, "std", code));
}

/* 7. Interfaces, impls and dyn coercions across modules, and the orphan rule. */
static void test_interfaces_cross_module(OcTestCtx *ctx) {
    (void)OC_MKDIR("oc_ifmod");
    OC_EXPECT(ctx, write_temp_file("oc_ifmod/shapes.oct",
        "pub interface Shape {\n"
        "    fn area(self) -> i64\n"
        "}\n"
        "interface Hidden {\n"
        "    fn secret(self) -> i64\n"
        "}\n"
        "pub fn total(xs: []*dyn Shape) -> i64 {\n"
        "    var t: i64 = 0\n"
        "    for s in xs { t += s.area() }\n"
        "    return t\n"
        "}\n"
        "pub fn biggest[T: Shape](xs: []T) -> i64 {\n"
        "    var best: i64 = 0\n"
        "    for x in xs { if x.area() > best { best = x.area() } }\n"
        "    return best\n"
        "}\n"));
    OC_EXPECT(ctx, write_temp_file("oc_ifmod/rects.oct",
        "import oc_ifmod.shapes as shapes\n"
        "pub struct Rect {\n"
        "    pub w: i64,\n"
        "    pub h: i64,\n"
        "}\n"
        "impl shapes.Shape for Rect {\n"
        "    fn area(self) -> i64 { return self.w * self.h }\n"
        "}\n"));

    const char *main_code =
        "import oc_ifmod.shapes as shapes\n"
        "import oc_ifmod.rects as rects\n"
        "struct Circle { r: i64 }\n"
        "impl shapes.Shape for Circle {\n"
        "    fn area(self) -> i64 { return 3 * self.r * self.r }\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let a = rects.Rect { w: 2, h: 5 }\n"
        "    let c = Circle { r: 2 }\n"
        "    let all: [2]*dyn shapes.Shape = [&a, &c]\n"
        "    if shapes.total(all[..]) != 22 { return 1 }\n"
        "    let rs: [2]rects.Rect = [rects.Rect { w: 1, h: 1 }, rects.Rect { w: 3, h: 4 }]\n"
        "    if shapes.biggest(rs[..]) != 12 { return 2 }\n"
        "    if a.area() != 10 { return 3 }\n"
        "    return 0\n"
        "}\n";
    OC_EXPECT(ctx, run_expect_zero(ctx, "crossmod", main_code));

    OC_EXPECT(ctx, expect_sema_error(
        "import oc_ifmod.shapes as shapes\n"
        "import oc_ifmod.rects as rects\n"
        "impl shapes.Shape for i64 {\n"
        "    fn area(self) -> i64 { return 0 }\n"
        "}\n"
        "fn main() -> i32 { return 0 }\n",
        "must be in the module that declares the interface or the type", NULL));
    OC_EXPECT(ctx, expect_sema_error(
        "import oc_ifmod.shapes as shapes\n"
        "struct S { x: i64 }\n"
        "impl shapes.Hidden for S {\n"
        "    fn secret(self) -> i64 { return 0 }\n"
        "}\n"
        "fn main() -> i32 { return 0 }\n",
        "private", NULL));

    remove("oc_ifmod/shapes.oct");
    remove("oc_ifmod/rects.oct");
    (void)OC_RMDIR("oc_ifmod");
}

/* 8. Declaration and impl errors: coherence, signatures, membership, object safety. */
static void test_interfaces_declaration_errors(OcTestCtx *ctx) {
    static const char *const shape =
        "interface Sh {\n"
        "    fn area(self) -> i64\n"
        "    fn name(self) -> str\n"
        "}\n"
        "struct R { w: i64 }\n";
    char buf[1024];

    snprintf(buf, sizeof(buf), "%s"
        "impl Sh for R { fn area(self) -> i64 { return self.w } }\n"
        "fn main() -> i32 { return 0 }\n", shape);
    OC_EXPECT(ctx, expect_sema_error(buf, "impl of 'Sh' for 'R' is missing method 'name'", NULL));

    snprintf(buf, sizeof(buf), "%s"
        "impl Sh for R {\n"
        "    fn area(self) -> i64 { return self.w }\n"
        "    fn name(self) -> str { return \"r\" }\n"
        "    fn extra(self) -> i64 { return 1 }\n"
        "}\n"
        "fn main() -> i32 { return 0 }\n", shape);
    OC_EXPECT(ctx, expect_sema_error(buf, "method 'extra' is not a member of interface 'Sh'",
                                     "helper methods belong in the type's own declaration"));

    snprintf(buf, sizeof(buf), "%s"
        "impl Sh for R {\n"
        "    fn area(mut self) -> i64 { return self.w }\n"
        "    fn name(self) -> str { return \"r\" }\n"
        "}\n"
        "fn main() -> i32 { return 0 }\n", shape);
    OC_EXPECT(ctx, expect_sema_error(buf,
        "method 'area' does not match interface 'Sh': expected 'fn(self) -> i64', found 'fn(mut self) -> i64'",
        NULL));

    snprintf(buf, sizeof(buf), "%s"
        "impl Sh for R {\n"
        "    fn area(self) -> i64 { return self.w }\n"
        "    fn name(self) -> str { return \"r\" }\n"
        "}\n"
        "impl Sh for R {\n"
        "    fn area(self) -> i64 { return 1 }\n"
        "    fn name(self) -> str { return \"r\" }\n"
        "}\n"
        "fn main() -> i32 { return 0 }\n", shape);
    OC_EXPECT(ctx, expect_sema_error(buf, "conflicting implementations of 'Sh' for 'R'",
                                     "the other implementation is here"));

    OC_EXPECT(ctx, expect_sema_error(
        "interface Sh { fn area(self) -> i64 }\n"
        "impl[T] Sh for T { fn area(self) -> i64 { return 0 } }\n"
        "fn main() -> i32 { return 0 }\n",
        "blanket impls are not supported", NULL));
    OC_EXPECT(ctx, expect_sema_error(
        "interface Sh { fn area(self) -> i64 }\n"
        "struct R { w: i64 }\n"
        "pub impl Sh for R { fn area(self) -> i64 { return 0 } }\n"
        "fn main() -> i32 { return 0 }\n",
        "'impl' blocks cannot be 'pub'", NULL));
    OC_EXPECT(ctx, expect_sema_error(
        "interface C { fn m(self) -> i64 { return 1 } }\n"
        "fn main() -> i32 { return 0 }\n",
        "interface methods cannot have a body", NULL));
    OC_EXPECT(ctx, expect_sema_error(
        "interface C { fn m[T](self, x: T) }\n"
        "fn main() -> i32 { return 0 }\n",
        "interface methods cannot be generic", NULL));
    OC_EXPECT(ctx, expect_sema_error(
        "interface D { fn deinit(take self) }\n"
        "fn main() -> i32 { return 0 }\n",
        "an interface cannot declare 'deinit'", NULL));
    OC_EXPECT(ctx, expect_sema_error(
        "interface C { fn a(self) -> i64\n fn a(self) -> i64 }\n"
        "fn main() -> i32 { return 0 }\n",
        "duplicate", NULL));
    OC_EXPECT(ctx, expect_sema_error(
        "interface C { fn a(self) -> i64 }\n"
        "fn f(c: C) {}\n"
        "fn main() -> i32 { return 0 }\n",
        "interface 'C' is not a type; use '*dyn C' or a generic bound", NULL));
    OC_EXPECT(ctx, expect_sema_error(
        "interface C { fn a(self) -> i64 }\n"
        "fn f(c: dyn C) {}\n"
        "fn main() -> i32 { return 0 }\n",
        "only valid behind a pointer", NULL));
    OC_EXPECT(ctx, expect_sema_error(
        "struct P { x: i64 }\n"
        "fn f(c: *dyn P) {}\n"
        "fn main() -> i32 { return 0 }\n",
        "'P' is not an interface", NULL));

    /* Object safety */
    OC_EXPECT(ctx, expect_sema_error(
        "interface C { fn done(take self) -> i64 }\n"
        "fn f(c: *dyn C) {}\n"
        "fn main() -> i32 { return 0 }\n",
        "method 'done' consumes its receiver ('take self')", NULL));
    OC_EXPECT(ctx, expect_sema_error(
        "interface C { fn make() -> i64 }\n"
        "fn f(c: *dyn C) {}\n"
        "fn main() -> i32 { return 0 }\n",
        "method 'make' has no receiver", NULL));
    OC_EXPECT(ctx, expect_sema_error(
        "interface C { fn same(self, o: *Self) -> bool }\n"
        "fn f(c: *dyn C) {}\n"
        "fn main() -> i32 { return 0 }\n",
        "method 'same' mentions 'Self' outside its receiver", NULL));
    OC_EXPECT(ctx, expect_sema_error(
        "fn f(c: *dyn Ord) {}\n"
        "fn main() -> i32 { return 0 }\n",
        "interface 'Ord' cannot be used with 'dyn'", NULL));
}

/* 9. Use-site errors: bounds, missing impls, dyn coercions and calls, iteration, derive,
 *    ambiguity, and borrow / escape checking through dyn pointers. */
static void test_interfaces_use_errors(OcTestCtx *ctx) {
    static const char *const shape =
        "interface Sh {\n"
        "    fn area(self) -> i64\n"
        "    fn grow(mut self)\n"
        "}\n"
        "struct R { w: i64 }\n"
        "impl Sh for R {\n"
        "    fn area(self) -> i64 { return self.w }\n"
        "    fn grow(mut self) { self.w += 1 }\n"
        "}\n"
        "struct Plain { w: i64 }\n";
    char buf[1536];

    OC_EXPECT(ctx, expect_sema_error(
        "struct P { x: i64 }\n"
        "fn big[T: Ord](a: T, b: T) -> T {\n"
        "    if a > b { return a }\n"
        "    return b\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let p = big(P { x: 1 }, P { x: 2 })\n"
        "    return 0\n"
        "}\n",
        "type 'P' does not implement interface 'Ord'", "required by the bound 'T: Ord'"));
    OC_EXPECT(ctx, expect_sema_error(
        "struct P { x: i64 }\n"
        "struct Map[K: Eq + Hash, V] { k: K, v: V }\n"
        "fn main() -> i32 {\n"
        "    let m = Map[P, i64] { k: P { x: 1 }, v: 2 }\n"
        "    return 0\n"
        "}\n",
        "type 'P' does not implement interface 'Eq'", "required by the bound 'K: Eq'"));
    OC_EXPECT(ctx, expect_sema_error(
        "struct P { x: i64 }\n"
        "fn main() -> i32 {\n"
        "    let a = P { x: 1 }\n"
        "    let b = P { x: 1 }\n"
        "    if a == b { return 1 }\n"
        "    return 0\n"
        "}\n",
        "operator '==' is not defined for struct 'P'", "@derive(Eq)"));

    snprintf(buf, sizeof(buf), "%s"
        "fn main() -> i32 {\n"
        "    let p = Plain { w: 1 }\n"
        "    let s: *dyn Sh = &p\n"
        "    return 0\n"
        "}\n", shape);
    OC_EXPECT(ctx, expect_sema_error(buf, "type 'Plain' does not implement interface 'Sh'", NULL));

    snprintf(buf, sizeof(buf), "%s"
        "fn main() -> i32 {\n"
        "    var r = R { w: 1 }\n"
        "    let s: *mut dyn Sh = &r\n"
        "    return 0\n"
        "}\n", shape);
    OC_EXPECT(ctx, expect_sema_error(buf, "cannot use immutable '*R' as '*mut dyn Sh'", NULL));

    snprintf(buf, sizeof(buf), "%s"
        "fn main() -> i32 {\n"
        "    var r = R { w: 1 }\n"
        "    let s: *dyn Sh = &r\n"
        "    s.grow()\n"
        "    return 0\n"
        "}\n", shape);
    OC_EXPECT(ctx, expect_sema_error(buf, "through immutable pointer '*dyn Sh'; use '*mut dyn Sh'", NULL));

    snprintf(buf, sizeof(buf), "%s"
        "fn main() -> i32 {\n"
        "    let r = R { w: 1 }\n"
        "    let s: *dyn Sh = &r\n"
        "    let _ = s.perimeter()\n"
        "    return 0\n"
        "}\n", shape);
    OC_EXPECT(ctx, expect_sema_error(buf, "interface 'Sh' has no method 'perimeter'", NULL));

    snprintf(buf, sizeof(buf), "%s"
        "fn main() -> i32 {\n"
        "    var r = R { w: 1 }\n"
        "    let s: *mut dyn Sh = &mut r\n"
        "    r.w = 3\n"
        "    s.grow()\n"
        "    return 0\n"
        "}\n", shape);
    OC_EXPECT(ctx, expect_sema_error(buf, "cannot modify 'r' while borrowed by 's'", NULL));

    snprintf(buf, sizeof(buf), "%s"
        "fn mk() -> *dyn Sh {\n"
        "    let r = R { w: 1 }\n"
        "    return &r\n"
        "}\n"
        "fn main() -> i32 { return 0 }\n", shape);
    OC_EXPECT(ctx, expect_sema_error(buf, "reference to local variable 'r' escapes function 'mk'", NULL));

    OC_EXPECT(ctx, expect_sema_error(
        "interface A { fn go(self) -> i64 }\n"
        "interface B { fn go(self) -> i64 }\n"
        "struct R { w: i64 }\n"
        "impl A for R { fn go(self) -> i64 { return 1 } }\n"
        "impl B for R { fn go(self) -> i64 { return 2 } }\n"
        "fn main() -> i32 {\n"
        "    let r = R { w: 1 }\n"
        "    let _ = r.go()\n"
        "    return 0\n"
        "}\n",
        "method 'go' of type 'R' is ambiguous: both 'A' and 'B' provide it", NULL));

    OC_EXPECT(ctx, expect_sema_error(
        "struct C { n: i32 }\n"
        "impl Iterator[i32] for C { fn next(mut self) -> ?i32 { return null } }\n"
        "fn main() -> i32 {\n"
        "    let c = C { n: 0 }\n"
        "    for x in c { }\n"
        "    return 0\n"
        "}\n",
        "cannot iterate over immutable iterator of type 'C'", "declare 'c' as mutable"));
    OC_EXPECT(ctx, expect_sema_error(
        "struct C { n: i32 }\n"
        "fn main() -> i32 {\n"
        "    var c = C { n: 0 }\n"
        "    for x in c { }\n"
        "    return 0\n"
        "}\n",
        "or a type that implements 'Iterator'", NULL));

    OC_EXPECT(ctx, expect_sema_error(
        "struct Res {\n"
        "    id: i64,\n"
        "    pub fn deinit(take self) {}\n"
        "}\n"
        "impl Eq for Res { fn eq(self, other: *Self) -> bool { return self.id == other.id } }\n"
        "fn mk() -> Res { return Res { id: 1 } }\n"
        "fn main() -> i32 {\n"
        "    let a = Res { id: 1 }\n"
        "    if a == mk() { }\n"
        "    a.deinit()\n"
        "    return 0\n"
        "}\n",
        "cannot compare a temporary owning value of type 'Res'", NULL));
    OC_EXPECT(ctx, expect_sema_error(
        "struct Res {\n"
        "    id: i64,\n"
        "    pub fn deinit(take self) {}\n"
        "}\n"
        "impl Eq for Res { fn eq(self, other: *Self) -> bool { return self.id == other.id } }\n"
        "fn main() -> i32 {\n"
        "    let a = Res { id: 1 }\n"
        "    let b = Res { id: 1 }\n"
        "    a.deinit()\n"
        "    if a == b { }\n"
        "    b.deinit()\n"
        "    return 0\n"
        "}\n",
        "moved", NULL));
    OC_EXPECT(ctx, expect_sema_error(
        "struct Q { f: f64 }\n"
        "@derive(Ord)\n"
        "struct P { q: Q }\n"
        "fn main() -> i32 { return 0 }\n",
        "cannot derive 'Ord' for 'P': field 'q' of type 'Q' does not implement 'Ord'", NULL));
    OC_EXPECT(ctx, expect_sema_error(
        "@derive(Hash)\n"
        "struct P { f: f64 }\n"
        "fn main() -> i32 { return 0 }\n",
        "field 'f' of type 'f64' does not implement 'Hash'", NULL));
    OC_EXPECT(ctx, expect_sema_error(
        "@derive(Clone)\n"
        "struct P { x: i64 }\n"
        "fn main() -> i32 { return 0 }\n",
        "'@derive' supports 'Eq', 'Ord' and 'Hash'", NULL));
}

static void test_interfaces_return_type_inference_e2e(OcTestCtx *ctx) {
    /* Generic arguments the call's arguments leave open come from the expected result type:
       bindings, returns, arguments, fields, assignments, static methods and nested calls. */
    const char *code =
        "interface Default { fn default() -> Self }\n"
        "struct Pt { x: i64, y: i64 }\n"
        "impl Default for Pt { fn default() -> Self { return Pt { x: 1, y: 2 } } }\n"
        "impl Default for i64 { fn default() -> Self { return 7 } }\n"
        "struct Box[T] {\n"
        "    v: T,\n"
        "    pub fn of[U: Default]() -> Box[U] { return Box[U] { v: U.default() } }\n"
        "}\n"
        "struct Holder { p: Pt }\n"
        "fn make[T: Default]() -> T { return T.default() }\n"
        "fn id[T](x: T) -> T { return x }\n"
        "fn pair_sum(a: Pt, b: i64) -> i64 { return a.x + a.y + b }\n"
        "fn opt[T: Default]() -> ?T { return T.default() }\n"
        "fn give() -> Pt { return make() }\n"
        "fn main() -> i32 {\n"
        "    let p: Pt = make()\n"
        "    if p.x != 1 or p.y != 2 { return 1 }\n"
        "    if give().y != 2 { return 2 }\n"
        "    if pair_sum(make(), make()) != 10 { return 3 }\n"
        "    let h = Holder { p: make() }\n"
        "    if h.p.x != 1 { return 4 }\n"
        "    let b: Box[i64] = Box[i64].of()\n"
        "    if b.v != 7 { return 5 }\n"
        "    let q: Pt = id(make())\n"
        "    if q.y != 2 { return 6 }\n"
        "    var n: i64 = 0\n"
        "    n = make()\n"
        "    if n != 7 { return 7 }\n"
        "    let o: ?Pt = opt()\n"
        "    if let v = o { if v.x != 1 { return 8 } } else { return 9 }\n"
        "    return 0\n"
        "}\n";
    OC_EXPECT(ctx, run_expect_zero(ctx, "retinfer", code));

    /* A bound on a struct field's or a signature's generic arguments is met by an impl
       declared in the same module, wherever the impl appears */
    OC_EXPECT(ctx, run_expect_zero(ctx, "bound_in_field",
        "interface Key { fn of(i: u32) -> Self\n fn raw(self) -> u32 }\n"
        "struct Table[K: Key] {\n"
        "    n: u32,\n"
        "    pub fn next(self) -> K { return K.of(self.n) }\n"
        "}\n"
        "struct Holder { t: Table[NodeKey] }\n"
        "fn first(t: Table[NodeKey]) -> u32 { return t.next().raw() }\n"
        "struct NodeKey { v: u32 }\n"
        "impl Key for NodeKey {\n"
        "    fn of(i: u32) -> NodeKey { return NodeKey { v: i } }\n"
        "    fn raw(self) -> u32 { return self.v }\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let h = Holder { t: Table[NodeKey] { n: 5 } }\n"
        "    if first(h.t) != 5 { return 1 }\n"
        "    return 0\n"
        "}\n"));

    OC_EXPECT(ctx, expect_sema_error(
        "interface Default { fn default() -> Self }\n"
        "fn make[T: Default]() -> T { return T.default() }\n"
        "fn main() -> i32 {\n"
        "    let a = make()\n"
        "    return 0\n"
        "}\n",
        "cannot infer generic argument 'T' for 'make'",
        "help: the type the result is used as also counts"));
    OC_EXPECT(ctx, expect_sema_error(
        "interface Default { fn default() -> Self }\n"
        "fn make[T: Default]() -> T { return T.default() }\n"
        "struct NoDef { a: i64 }\n"
        "fn main() -> i32 {\n"
        "    let b: NoDef = make()\n"
        "    return 0\n"
        "}\n",
        "type 'NoDef' does not implement interface 'Default'",
        "required by the bound 'T: Default'"));
}

void oc_register_interface_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "interfaces.parse", test_interfaces_parse);
    oc_run_test(ctx, "interfaces.static_dispatch_e2e", test_interfaces_static_dispatch_e2e);
    oc_run_test(ctx, "interfaces.dyn_dispatch_e2e", test_interfaces_dyn_dispatch_e2e);
    oc_run_test(ctx, "interfaces.builtins_e2e", test_interfaces_builtins_e2e);
    oc_run_test(ctx, "interfaces.iterator_e2e", test_interfaces_iterator_e2e);
    oc_run_test(ctx, "interfaces.std_users_e2e", test_interfaces_std_users_e2e);
    oc_run_test(ctx, "interfaces.cross_module", test_interfaces_cross_module);
    oc_run_test(ctx, "interfaces.declaration_errors", test_interfaces_declaration_errors);
    oc_run_test(ctx, "interfaces.use_errors", test_interfaces_use_errors);
    oc_run_test(ctx, "interfaces.return_type_inference_e2e", test_interfaces_return_type_inference_e2e);
}
