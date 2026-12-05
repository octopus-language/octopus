#include "common/diag.h"
#include "common/fs.h"
#include "common/str.h"
#include "test_harness.h"
#include "tools/fmt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef OC_SOURCE_DIR
#define OC_SOURCE_DIR "."
#endif

/* Formats `in`; on OC_FMT_OK `out` holds the result */
static OcFmtStatus fmt_text(const char *in, OcStrBuf *out) {
    OcSourceFile src;
    if (oc_source_from_memory("fmt_test.oct", oc_str_from_cstr(in), &src) != OC_FILE_OK) {
        return OC_FMT_INTERNAL_ERROR;
    }
    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcFmtStatus st = oc_fmt_source(&src, &diag, out);
    if (st == OC_FMT_INTERNAL_ERROR) oc_diag_print_all(&diag, stderr);
    oc_diag_destroy(&diag);
    oc_source_free(&src);
    return st;
}

/* `in` formats to `expected`, and `expected` is a fixed point */
static void expect_fmt(OcTestCtx *ctx, const char *in, const char *expected) {
    OcStrBuf out;
    oc_strbuf_init(&out);
    OcFmtStatus st = fmt_text(in, &out);
    if (st != OC_FMT_OK) oc_strbuf_free(&out);
    OC_EXPECT(ctx, st == OC_FMT_OK);
    bool same = strcmp(oc_strbuf_cstr(&out), expected) == 0;
    if (!same) {
        fprintf(stderr, "--- got:\n%s--- expected:\n%s---\n", oc_strbuf_cstr(&out), expected);
    }
    oc_strbuf_free(&out);
    OC_EXPECT(ctx, same);

    OcStrBuf again;
    oc_strbuf_init(&again);
    st = fmt_text(expected, &again);
    bool fixed = st == OC_FMT_OK && strcmp(oc_strbuf_cstr(&again), expected) == 0;
    oc_strbuf_free(&again);
    OC_EXPECT(ctx, fixed);
}

static void test_fmt_spacing_and_semicolons(OcTestCtx *ctx) {
    expect_fmt(ctx,
               "import std.io as io\n"
               "\n\n\n"
               "const A: i32 = 1;\n"
               "fn f(a: i32,b: i32)->i32{\n"
               "\n"
               "    let x=a*(b+1);  let y = -x\n"
               "    return x+y;\n"
               "}",
               "import std.io as io\n"
               "\n"
               "const A: i32 = 1\n"
               "fn f(a: i32, b: i32) -> i32 {\n"
               "    let x = a * (b + 1)\n"
               "    let y = -x\n"
               "    return x + y\n"
               "}\n");
}

static void test_fmt_logical_words(OcTestCtx *ctx) {
    expect_fmt(ctx,
               "fn f(a: i32, b: i32) -> bool {\n"
               "    return a > 0&&!(b<0)||a==b\n"
               "}\n",
               "fn f(a: i32, b: i32) -> bool {\n"
               "    return a > 0 and not (b < 0) or a == b\n"
               "}\n");
}

static void test_fmt_blocks(OcTestCtx *ctx) {
    expect_fmt(ctx,
               "fn f(a: i32) -> i32 {\n"
               "    if a == 1 { foo() } else if a == 2 { bar() } else { baz() }\n"
               "    outer: while true { break outer }\n"
               "    let m = if a < 0 { 0 } else { a }\n"
               "    let p = unsafe { q[0] }\n"
               "    let v = maybe() orelse { return 0 }\n"
               "    let w = maybe() orelse {\n"
               "        log(\"missing\")\n"
               "        return 1\n"
               "    }\n"
               "    for x in xs {}\n"
               "    return m\n"
               "}\n",
               "fn f(a: i32) -> i32 {\n"
               "    if a == 1 {\n"
               "        foo()\n"
               "    } else if a == 2 {\n"
               "        bar()\n"
               "    } else {\n"
               "        baz()\n"
               "    }\n"
               "    outer: while true {\n"
               "        break outer\n"
               "    }\n"
               "    let m = if a < 0 { 0 } else { a }\n"
               "    let p = unsafe { q[0] }\n"
               "    let v = maybe() orelse { return 0 }\n"
               "    let w = maybe() orelse {\n"
               "        log(\"missing\")\n"
               "        return 1\n"
               "    }\n"
               "    for x in xs {}\n"
               "    return m\n"
               "}\n");
}

static void test_fmt_comments(OcTestCtx *ctx) {
    expect_fmt(ctx,
               "// header\n"
               "fn f() {\n"
               "    let g = 1   // trailing\n"
               "    /* block */\n"
               "    let v = foo(a, // first\n"
               "        b)\n"
               "    call(1, 2) /* after */\n"
               "    // dangling at the end\n"
               "}\n"
               "/// Documented.\n"
               "fn h() {}\n",
               "// header\n"
               "fn f() {\n"
               "    let g = 1 // trailing\n"
               "    /* block */\n"
               "    let v = foo(\n"
               "        a, // first\n"
               "        b,\n"
               "    )\n"
               "    call(1, 2) /* after */\n"
               "    // dangling at the end\n"
               "}\n"
               "/// Documented.\n"
               "fn h() {}\n");
}

static void test_fmt_match(OcTestCtx *ctx) {
    expect_fmt(ctx,
               "fn f(a: i32) -> i32 {\n"
               "    match a {\n"
               "        0 => 1, // zero\n"
               "        _ => { return 2 },\n"
               "    }\n"
               "    return 0\n"
               "}\n",
               "fn f(a: i32) -> i32 {\n"
               "    match a {\n"
               "        0 => 1 // zero\n"
               "        _ => { return 2 }\n"
               "    }\n"
               "    return 0\n"
               "}\n");
}

static void test_fmt_long_lists(OcTestCtx *ctx) {
    expect_fmt(ctx,
               "fn f() {\n"
               "    let long_name_value = some_function_with_a_long_name(argument_number_one, "
               "argument_number_two, argument_three)\n"
               "    let arr = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, "
               "21, 22, 23, 24, 25, 26, 27, 28]\n"
               "    let s = S{a:1,b:2}\n"
               "}\n",
               "fn f() {\n"
               "    let long_name_value = some_function_with_a_long_name(\n"
               "        argument_number_one,\n"
               "        argument_number_two,\n"
               "        argument_three,\n"
               "    )\n"
               "    let arr = [\n"
               "        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, "
               "24, 25,\n"
               "        26, 27, 28,\n"
               "    ]\n"
               "    let s = S { a: 1, b: 2 }\n"
               "}\n");
}

static void test_fmt_long_expressions(OcTestCtx *ctx) {
    expect_fmt(ctx,
               "fn f() -> bool {\n"
               "    if alpha_value_one and beta_value_two and (gamma_value_three or delta_value_four) and "
               "epsilon_five { return true }\n"
               "    return first_operand_value + second_operand_value + third_operand_value + "
               "fourth_operand_value_xyz\n"
               "}\n",
               "fn f() -> bool {\n"
               "    if alpha_value_one and beta_value_two and (gamma_value_three or delta_value_four) and\n"
               "            epsilon_five {\n"
               "        return true\n"
               "    }\n"
               "    return first_operand_value + second_operand_value + third_operand_value +\n"
               "        fourth_operand_value_xyz\n"
               "}\n");
}

static void test_fmt_long_signature(OcTestCtx *ctx) {
    expect_fmt(ctx,
               "extern \"C\" fn wide(code_page: u32, flags: u32, wide: [*]u16, wide_len: i32, "
               "out: ?[*]mut u8, out_len: i32) -> i32\n"
               "extern \"C\" fn v(fmt: [*]u8, ...)\n",
               "extern \"C\" fn wide(\n"
               "    code_page: u32,\n"
               "    flags: u32,\n"
               "    wide: [*]u16,\n"
               "    wide_len: i32,\n"
               "    out: ?[*]mut u8,\n"
               "    out_len: i32,\n"
               ") -> i32\n"
               "extern \"C\" fn v(fmt: [*]u8, ...)\n");
}

static void test_fmt_desugared_forms(OcTestCtx *ctx) {
    expect_fmt(ctx,
               "fn f() -> i32 {\n"
               "    let (x, _, z) = (1, 2, 3)\n"
               "    var (p,) = (4,)\n"
               "    let g = fn(v: i32) -> i32 { return v * 2 }\n"
               "    return g(x) + z + p\n"
               "}\n",
               "fn f() -> i32 {\n"
               "    let (x, _, z) = (1, 2, 3)\n"
               "    var (p,) = (4,)\n"
               "    let g = fn(v: i32) -> i32 { return v * 2 }\n"
               "    return g(x) + z + p\n"
               "}\n");
}

/* Inside `(` the lexer drops newlines, so statements there need `;` and match arms `,` */
static void test_fmt_paren_context(OcTestCtx *ctx) {
    expect_fmt(ctx,
               "fn f() {\n"
               "    run(fn(x: i32) -> i32 {\n"
               "        let y = x + 1;\n"
               "        match y { 0 => 1, _ => 2 };\n"
               "        return y\n"
               "    })\n"
               "}\n",
               "fn f() {\n"
               "    run(\n"
               "        fn(x: i32) -> i32 {\n"
               "            let y = x + 1;\n"
               "            match y {\n"
               "                0 => 1,\n"
               "                _ => 2,\n"
               "            };\n"
               "            return y\n"
               "        },\n"
               "    )\n"
               "}\n");
}

static void test_fmt_declarations(OcTestCtx *ctx) {
    expect_fmt(ctx,
               "pub struct P[T] { x: T, fn get(self) -> T { return self.x }\n"
               "    y: i32 }\n"
               "enum E { A, B(i32) }\n"
               "error Err { Fail }\n",
               "pub struct P[T] {\n"
               "    x: T,\n"
               "    fn get(self) -> T {\n"
               "        return self.x\n"
               "    }\n"
               "    y: i32,\n"
               "}\n"
               "enum E {\n"
               "    A,\n"
               "    B(i32),\n"
               "}\n"
               "error Err {\n"
               "    Fail,\n"
               "}\n");
}

static void test_fmt_keeps_crlf(OcTestCtx *ctx) {
    expect_fmt(ctx,
               "fn f() {\r\n    let x=1;\r\n}\r\n",
               "fn f() {\r\n    let x = 1\r\n}\r\n");
}

static void test_fmt_rejects_parse_errors(OcTestCtx *ctx) {
    OcStrBuf out;
    oc_strbuf_init(&out);
    OcSourceFile src;
    OC_EXPECT(ctx, oc_source_from_memory("bad.oct", oc_str_from_cstr("fn f( {\n"), &src) == OC_FILE_OK);
    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcFmtStatus st = oc_fmt_source(&src, &diag, &out);
    bool has_errors = oc_diag_has_errors(&diag);
    size_t len = out.len;
    oc_diag_destroy(&diag);
    oc_source_free(&src);
    oc_strbuf_free(&out);
    OC_EXPECT(ctx, st == OC_FMT_PARSE_ERROR);
    OC_EXPECT(ctx, has_errors);
    OC_EXPECT_EQ_U64(ctx, len, 0u);
}

/* --- Every `.oct` file in the repository --- */

typedef struct {
    OcTestCtx *ctx;
    char dir[1024];
    size_t files;
    size_t bad;
    bool check_formatted; /* also require the file to be formatted already */
} RepoWalk;

static void repo_visit(const char *name, bool is_dir, void *user);

static void repo_walk_dir(RepoWalk *w, const char *dir) {
    char saved[1024];
    memcpy(saved, w->dir, sizeof saved);
    snprintf(w->dir, sizeof w->dir, "%s", dir);
    if (!oc_fs_list_dir(dir, repo_visit, w)) {
        fprintf(stderr, "  cannot list %s\n", dir);
        w->bad++;
    }
    memcpy(w->dir, saved, sizeof saved);
}

static void repo_check_file(RepoWalk *w, const char *path) {
    OcSourceFile src;
    if (oc_source_load(path, &src) != OC_FILE_OK) {
        fprintf(stderr, "  cannot read %s\n", path);
        w->bad++;
        return;
    }
    w->files++;
    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcStrBuf once;
    OcStrBuf twice;
    oc_strbuf_init(&once);
    oc_strbuf_init(&twice);
    /* oc_fmt_source itself reparses the result and compares the trees and the comments */
    OcFmtStatus st = oc_fmt_source(&src, &diag, &once);
    if (st != OC_FMT_OK) {
        oc_diag_print_all(&diag, stderr);
        fprintf(stderr, "  %s: does not format\n", path);
        w->bad++;
    } else {
        OcSourceFile again;
        if (oc_source_from_memory(path, oc_strbuf_as_str(&once), &again) == OC_FILE_OK) {
            if (oc_fmt_source(&again, &diag, &twice) != OC_FMT_OK ||
                twice.len != once.len || memcmp(twice.data, once.data, once.len) != 0) {
                fprintf(stderr, "  %s: formatting it twice gives a different result\n", path);
                w->bad++;
            }
            oc_source_free(&again);
        }
        if (w->check_formatted &&
            (once.len != src.len || memcmp(once.data, src.content, once.len) != 0)) {
            fprintf(stderr, "  %s: not formatted (run `oc fmt` on it)\n", path);
            w->bad++;
        }
    }
    oc_strbuf_free(&once);
    oc_strbuf_free(&twice);
    oc_diag_destroy(&diag);
    oc_source_free(&src);
}

static void repo_visit(const char *name, bool is_dir, void *user) {
    RepoWalk *w = (RepoWalk *)user;
    if (name[0] == '.') return;
    OcStrBuf path_buf;
    oc_strbuf_init(&path_buf);
    oc_strbuf_push_fmt(&path_buf, "%s/%s", w->dir, name);
    const char *path = oc_strbuf_cstr(&path_buf);
    if (is_dir) {
        repo_walk_dir(w, path);
    } else {
        size_t n = strlen(name);
        if (n > 4u && strcmp(name + n - 4u, ".oct") == 0) repo_check_file(w, path);
    }
    oc_strbuf_free(&path_buf);
}

static void walk_repo(OcTestCtx *ctx, bool check_formatted) {
    static const char *const dirs[] = { "std", "examples", "bench", "compiler" };
    RepoWalk w;
    memset(&w, 0, sizeof w);
    w.ctx = ctx;
    w.check_formatted = check_formatted;
    for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        char dir[1024];
        snprintf(dir, sizeof dir, "%s/%s", OC_SOURCE_DIR, dirs[i]);
        repo_walk_dir(&w, dir);
    }
    OC_EXPECT(ctx, w.files >= 10u);
    OC_EXPECT_EQ_U64(ctx, w.bad, 0u);
}

/* Formatting keeps the AST and every comment, and a second run changes nothing */
static void test_fmt_repo_round_trip(OcTestCtx *ctx) {
    walk_repo(ctx, false);
}

/* The repository's own sources are kept in canonical form */
static void test_fmt_repo_is_formatted(OcTestCtx *ctx) {
    walk_repo(ctx, true);
}

/* --- The command line --- */

static bool write_text(const char *path, const char *text) {
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) return false;
    size_t len = strlen(text);
    bool ok = fwrite(text, 1u, len, fp) == len;
    return fclose(fp) == 0 && ok;
}

static bool file_equals(const char *path, const char *text) {
    OcSourceFile f;
    if (oc_source_load(path, &f) != OC_FILE_OK) return false;
    bool same = f.len == strlen(text) && memcmp(f.content, text, f.len) == 0;
    oc_source_free(&f);
    return same;
}

static void test_fmt_cli(OcTestCtx *ctx) {
    const char *path = "oc_fmt_cli.oct";
    const char *messy = "fn main() -> i32 { return 0; }\n";
    const char *clean = "fn main() -> i32 {\n    return 0\n}\n";
    OC_EXPECT(ctx, write_text(path, messy));

    char arg_check[] = "--check";
    char arg_path[32];
    snprintf(arg_path, sizeof arg_path, "%s", path);
    char *check_args[] = { arg_check, arg_path };
    char *write_args[] = { arg_path };

    int check_dirty = oc_cmd_fmt(2, check_args);
    bool untouched = file_equals(path, messy);
    int write_rc = oc_cmd_fmt(1, write_args);
    bool rewritten = file_equals(path, clean);
    int check_clean = oc_cmd_fmt(2, check_args);
    char arg_bad[] = "--bogus";
    char *bad_args[] = { arg_bad };
    int usage_rc = oc_cmd_fmt(1, bad_args);
    remove(path);

    OC_EXPECT_EQ_U64(ctx, check_dirty, 1);
    OC_EXPECT(ctx, untouched);
    OC_EXPECT_EQ_U64(ctx, write_rc, 0);
    OC_EXPECT(ctx, rewritten);
    OC_EXPECT_EQ_U64(ctx, check_clean, 0);
    OC_EXPECT_EQ_U64(ctx, usage_rc, 2);
}

void oc_register_fmt_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "fmt_spacing_and_semicolons", test_fmt_spacing_and_semicolons);
    oc_run_test(ctx, "fmt_logical_words", test_fmt_logical_words);
    oc_run_test(ctx, "fmt_blocks", test_fmt_blocks);
    oc_run_test(ctx, "fmt_comments", test_fmt_comments);
    oc_run_test(ctx, "fmt_match", test_fmt_match);
    oc_run_test(ctx, "fmt_long_lists", test_fmt_long_lists);
    oc_run_test(ctx, "fmt_long_expressions", test_fmt_long_expressions);
    oc_run_test(ctx, "fmt_long_signature", test_fmt_long_signature);
    oc_run_test(ctx, "fmt_desugared_forms", test_fmt_desugared_forms);
    oc_run_test(ctx, "fmt_paren_context", test_fmt_paren_context);
    oc_run_test(ctx, "fmt_declarations", test_fmt_declarations);
    oc_run_test(ctx, "fmt_keeps_crlf", test_fmt_keeps_crlf);
    oc_run_test(ctx, "fmt_rejects_parse_errors", test_fmt_rejects_parse_errors);
    oc_run_test(ctx, "fmt_repo_round_trip", test_fmt_repo_round_trip);
    oc_run_test(ctx, "fmt_repo_is_formatted", test_fmt_repo_is_formatted);
    oc_run_test(ctx, "fmt_cli", test_fmt_cli);
}
