#include "common/diag.h"
#include "common/fs.h"
#include "common/str.h"
#include "frontend/ast.h"
#include "frontend/lexer.h"
#include "frontend/parser.h"
#include "sema/sema.h"
#include "test_harness.h"

#include <string.h>

typedef struct {
    OcSourceFile src;
    OcDiagEngine diag;
    OcTokenList tokens;
    OcModule mod;
    OcSemaResult sema;
} SemaFixture;

static bool analyze_fixture(const char *code, SemaFixture *out) {
    memset(out, 0, sizeof(*out));
    if (oc_source_from_memory("test.oct", oc_str_from_cstr(code), &out->src) != OC_FILE_OK) {
        return false;
    }
    oc_diag_init(&out->diag);
    oc_token_list_init(&out->tokens);

    OcLexer lex;
    oc_lexer_init(&lex, &out->src, &out->diag);
    if (!oc_lexer_tokenize_all(&lex, &out->tokens)) {
        return false;
    }
    if (!oc_parse_module(&out->src, &out->tokens, &out->diag, &out->mod)) {
        return false;
    }
    return oc_sema_analyze(&out->mod, &out->diag, &out->sema);
}

static void free_sema_fixture(SemaFixture *f) {
    oc_sema_result_destroy(&f->sema);
    oc_module_destroy(&f->mod);
    oc_token_list_free(&f->tokens);
    oc_diag_destroy(&f->diag);
    oc_source_free(&f->src);
}

static bool diag_contains(const OcDiagEngine *diag, OcDiagSeverity sev, const char *needle) {
    for (size_t i = 0; i < diag->count; i++) {
        if (diag->items[i].severity == sev &&
            strstr(diag->items[i].message, needle) != NULL) {
            return true;
        }
    }
    return false;
}

static void test_sema_spec_complete_example(OcTestCtx *ctx) {
    const char *code =
        "struct Counter {\n"
        "    value: i32\n"
        "    step: i32\n"
        "\n"
        "    fn tick(mut self) {\n"
        "        self.value += self.step\n"
        "    }\n"
        "}\n"
        "\n"
        "fn sum_positive(nums: []i32) -> i32 {\n"
        "    var total: i32 = 0\n"
        "    for n in nums {\n"
        "        if n > 0 and n < 1000 {\n"
        "            total += n\n"
        "        }\n"
        "    }\n"
        "    return total\n"
        "}\n"
        "\n"
        "fn find_first(nums: []i32, target: i32) -> ?usize {\n"
        "    for i in 0..nums.len {\n"
        "        if nums[i] == target {\n"
        "            return i\n"
        "        }\n"
        "    }\n"
        "    return null\n"
        "}\n"
        "\n"
        "fn main() -> i32 {\n"
        "    var c = Counter { value: 10, step: 5 }\n"
        "    c.tick()\n"
        "    c.tick()\n"
        "\n"
        "    let values = [10, -3, 25, 42]\n"
        "    let total = sum_positive(values)\n"
        "\n"
        "    if let idx = find_first(values, 25) {\n"
        "        if total > 0 and idx == 2 {\n"
        "            return c.value - 20\n"
        "        }\n"
        "    }\n"
        "\n"
        "    return 1\n"
        "}\n";

    SemaFixture f;
    bool ok = analyze_fixture(code, &f);
    OC_EXPECT(ctx, ok);
    OC_EXPECT_EQ_U64(ctx, f.diag.error_count, 0u);
    OC_EXPECT_EQ_U64(ctx, f.diag.warning_count, 0u);
    OC_EXPECT_EQ_U64(ctx, f.sema.unsafe_count, 0u);
    free_sema_fixture(&f);
}

static void test_sema_scoped_symbols_and_cycles(OcTestCtx *ctx) {
    /* Forward refs, inner block shadowing, recursive pointer struct */
    const char *valid =
        "struct Node {\n"
        "    val: i32\n"
        "    next: ?*Node\n"
        "}\n"
        "fn first(n: i32) -> i32 {\n"
        "    let x = second(n)\n"
        "    {\n"
        "        let x: f64 = 1.5\n"
        "        let _ = x\n"
        "    }\n"
        "    return x\n"
        "}\n"
        "fn second(n: i32) -> i32 {\n"
        "    return n + 1\n"
        "}\n";

    SemaFixture f;
    OC_EXPECT(ctx, analyze_fixture(valid, &f));
    OC_EXPECT_EQ_U64(ctx, f.diag.error_count, 0u);
    free_sema_fixture(&f);

    /* Duplicate declarations, cyclic alias, infinite-size recursive struct */
    const char *invalid =
        "type A = B\n"
        "type B = A\n"
        "struct Bad {\n"
        "    self_val: Bad\n"
        "}\n"
        "fn dup() {\n"
        "    let x = 1\n"
        "    let x = 2\n"
        "}\n";

    OC_EXPECT(ctx, !analyze_fixture(invalid, &f));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "cyclic type alias"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "infinite size"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "duplicate declaration of 'x'"));
    free_sema_fixture(&f);
}

static void test_sema_strict_typing_and_layout(OcTestCtx *ctx) {
    /* Valid casts, literal range adaptation, sizeof/alignof, @packed, @align */
    const char *valid =
        "const N: usize = 4\n"
        "@align(16)\n"
        "struct Aligned {\n"
        "    a: u8\n"
        "    b: i32\n"
        "}\n"
        "@packed\n"
        "struct Packed {\n"
        "    a: u8\n"
        "    b: i32\n"
        "}\n"
        "fn test() -> i32 {\n"
        "    let byte: u8 = 255\n"
        "    let min_i8: i8 = -128\n"
        "    let arr: [N]u8 = [1, 2, 3, 4]\n"
        "    let sz_a: usize = sizeof(Aligned)\n"
        "    let al_a: usize = alignof(Aligned)\n"
        "    let sz_p: usize = sizeof(Packed)\n"
        "    let wide: i64 = (byte as i64) + (min_i8 as i64) + (arr[0] as i64)\n"
        "    let _ = sz_a + al_a + sz_p\n"
        "    return wide as i32\n"
        "}\n";

    SemaFixture f;
    OC_EXPECT(ctx, analyze_fixture(valid, &f));
    OC_EXPECT_EQ_U64(ctx, f.diag.error_count, 0u);

    /* Verify computed struct layouts directly */
    OcSymbol *aligned_sym = oc_scope_lookup(f.sema.module_scope, OC_STR_LIT("Aligned"));
    OcSymbol *packed_sym = oc_scope_lookup(f.sema.module_scope, OC_STR_LIT("Packed"));
    OC_EXPECT(ctx, aligned_sym != NULL && aligned_sym->type->kind == OC_TY_STRUCT);
    OC_EXPECT(ctx, packed_sym != NULL && packed_sym->type->kind == OC_TY_STRUCT);
    OC_EXPECT_EQ_U64(ctx, aligned_sym->type->as.struct_info->align, 16u);
    OC_EXPECT_EQ_U64(ctx, aligned_sym->type->as.struct_info->size, 16u);
    OC_EXPECT_EQ_U64(ctx, packed_sym->type->as.struct_info->align, 1u);
    OC_EXPECT_EQ_U64(ctx, packed_sym->type->as.struct_info->size, 5u);
    free_sema_fixture(&f);

    /* Strict numeric mismatches & literal overflows */
    const char *invalid =
        "fn bad(a: i32, b: i64, u: u32) -> i32 {\n"
        "    let over: u8 = 256\n"
        "    let neg_u: u8 = -1\n"
        "    let too_big = 3000000000\n"
        "    let narrow: i32 = b\n"
        "    let mix = a + u\n"
        "    let _ = over\n"
        "    let _ = neg_u\n"
        "    let _ = too_big\n"
        "    let _ = narrow\n"
        "    let _ = mix\n"
        "    return a\n"
        "}\n";

    OC_EXPECT(ctx, !analyze_fixture(invalid, &f));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "overflows type 'u8'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "out of range for type 'u8'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "overflows default type 'i32'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "consider explicit cast 'as i32'"));
    free_sema_fixture(&f);
}

static void test_sema_flow_narrowing(OcTestCtx *ctx) {
    const char *valid =
        "struct Node {\n"
        "    value: i32\n"
        "    next: ?*Node\n"
        "}\n"
        "fn walk(head: ?*Node) -> i32 {\n"
        "    var cur: ?*Node = head\n"
        "    var sum: i32 = 0\n"
        "    while cur != null {\n"
        "        sum += cur.value\n"
        "        cur = cur.next\n"
        "    }\n"
        "    return sum\n"
        "}\n"
        "fn guard(p: ?*Node, q: ?*Node) -> i32 {\n"
        "    if p == null or q == null {\n"
        "        return 0\n"
        "    }\n"
        "    return p.value + q.value\n"
        "}\n"
        "fn short_circuit(p: ?*Node) -> bool {\n"
        "    return p != null and p.value > 0\n"
        "}\n"
        "fn negated(p: ?*Node) -> i32 {\n"
        "    if not (p == null) {\n"
        "        return p.value\n"
        "    }\n"
        "    return -1\n"
        "}\n"
        "fn match_opt(p: ?*Node) -> i32 {\n"
        "    match p {\n"
        "        null => return 0\n"
        "        _ => return p.value\n"
        "    }\n"
        "}\n";

    SemaFixture f;
    OC_EXPECT(ctx, analyze_fixture(valid, &f));
    OC_EXPECT_EQ_U64(ctx, f.diag.error_count, 0u);
    free_sema_fixture(&f);

    /* Un-narrowed optional access & invalidation after reassignment to null */
    const char *invalid =
        "struct Node {\n"
        "    value: i32\n"
        "}\n"
        "fn unnarrowed(p: ?*Node) -> i32 {\n"
        "    return p.value\n"
        "}\n"
        "fn reassigned(init: ?*Node) -> i32 {\n"
        "    var p: ?*Node = init\n"
        "    if p == null {\n"
        "        return 0\n"
        "    }\n"
        "    p = null\n"
        "    return p.value\n"
        "}\n";

    OC_EXPECT(ctx, !analyze_fixture(invalid, &f));
    OC_EXPECT_EQ_U64(ctx, f.diag.error_count, 2u);
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "unwrap with 'if let', 'orelse', or a null check"));
    free_sema_fixture(&f);
}

static void test_sema_match_exhaustiveness(OcTestCtx *ctx) {
    const char *valid =
        "enum Token {\n"
        "    Eof\n"
        "    Int(i64)\n"
        "    Ident(str)\n"
        "}\n"
        "fn score(tok: Token) -> i64 {\n"
        "    match tok {\n"
        "        Token.Eof => return 0\n"
        "        Token.Int(n) => return n\n"
        "        Token.Ident(s) => return s.len as i64\n"
        "    }\n"
        "}\n";

    SemaFixture f;
    OC_EXPECT(ctx, analyze_fixture(valid, &f));
    OC_EXPECT_EQ_U64(ctx, f.diag.error_count, 0u);
    free_sema_fixture(&f);

    /* Missing variant in match */
    const char *invalid =
        "enum Token {\n"
        "    Eof\n"
        "    Int(i64)\n"
        "    Ident(str)\n"
        "}\n"
        "fn bad(tok: Token) -> i64 {\n"
        "    match tok {\n"
        "        Token.Eof => return 0\n"
        "        Token.Int(n) => return n\n"
        "    }\n"
        "    return 1\n"
        "}\n";

    OC_EXPECT(ctx, !analyze_fixture(invalid, &f));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "non-exhaustive match on enum 'Token'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "Token.Ident"));
    free_sema_fixture(&f);
}

static void test_sema_error_unions_and_defer(OcTestCtx *ctx) {
    const char *valid =
        "error IoError {\n"
        "    NotFound\n"
        "    PermissionDenied\n"
        "}\n"
        "fn open(ok: bool) -> i32 ! IoError {\n"
        "    if not ok {\n"
        "        return IoError.NotFound\n"
        "    }\n"
        "    return 42\n"
        "}\n"
        "fn cleanup() {}\n"
        "fn process(ok: bool) -> !void {\n"
        "    defer cleanup()\n"
        "    errdefer cleanup()\n"
        "    let fd = try open(ok)\n"
        "    let _ = fd\n"
        "}\n"
        "fn load_or_default(ok: bool) -> i32 {\n"
        "    let v = open(ok) catch |err| {\n"
        "        let _ = err\n"
        "        return 0\n"
        "    }\n"
        "    return v\n"
        "}\n";

    SemaFixture f;
    OC_EXPECT(ctx, analyze_fixture(valid, &f));
    OC_EXPECT_EQ_U64(ctx, f.diag.error_count, 0u);
    free_sema_fixture(&f);

    /* Invalid try in non-error fn, return inside defer, errdefer in non-error fn */
    const char *invalid =
        "error IoError { NotFound }\n"
        "fn open() -> i32 ! IoError { return IoError.NotFound }\n"
        "fn bad() -> i32 {\n"
        "    errdefer return 0\n"
        "    let x = try open()\n"
        "    return x\n"
        "}\n";

    OC_EXPECT(ctx, !analyze_fixture(invalid, &f));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "'errdefer' can only be used"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "'return' is not allowed inside 'defer'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "'try' can only be used"));
    free_sema_fixture(&f);
}

static void test_sema_definite_initialization(OcTestCtx *ctx) {
    const char *valid =
        "fn init_branches(flag: bool) -> i32 {\n"
        "    var x: i32\n"
        "    if flag {\n"
        "        x = 10\n"
        "    } else {\n"
        "        x = 20\n"
        "    }\n"
        "    var y: i32\n"
        "    if flag {\n"
        "        return x\n"
        "    } else {\n"
        "        y = 30\n"
        "    }\n"
        "    var z: i32\n"
        "    loop {\n"
        "        z = 5\n"
        "        break\n"
        "    }\n"
        "    return x + y + z\n"
        "}\n";

    SemaFixture f;
    OC_EXPECT(ctx, analyze_fixture(valid, &f));
    OC_EXPECT_EQ_U64(ctx, f.diag.error_count, 0u);
    free_sema_fixture(&f);

    const char *invalid =
        "fn uninit_read() -> i32 {\n"
        "    var x: i32\n"
        "    return x\n"
        "}\n"
        "fn maybe_init(flag: bool) -> i32 {\n"
        "    var y: i32\n"
        "    if flag {\n"
        "        y = 1\n"
        "    }\n"
        "    return y\n"
        "}\n"
        "fn self_ref_init() -> i32 {\n"
        "    var z: i32\n"
        "    z = z + 1\n"
        "    return z\n"
        "}\n";

    OC_EXPECT(ctx, !analyze_fixture(invalid, &f));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "use of uninitialized variable 'x'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "use of possibly uninitialized variable 'y'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "use of uninitialized variable 'z'"));
    free_sema_fixture(&f);
}

static void test_sema_immutability_and_fixits(OcTestCtx *ctx) {
    const char *invalid =
        "struct Counter {\n"
        "    v: i32\n"
        "    fn bad_self(self) {\n"
        "        self.v = 1\n"
        "    }\n"
        "    fn inc(mut self) {\n"
        "        self.v += 1\n"
        "    }\n"
        "}\n"
        "fn bad_mut(p: *i32, s: []i32) {\n"
        "    let x: i32 = 10\n"
        "    x = 20\n"
        "    let c = Counter { v: 0 }\n"
        "    c.inc()\n"
        "    p.* = 5\n"
        "    s[0] = 5\n"
        "}\n";

    SemaFixture f;
    OC_EXPECT(ctx, !analyze_fixture(invalid, &f));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "use 'mut self'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "cannot assign to immutable variable 'x'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_NOTE, "declare 'x' as mutable with 'var x ...'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "cannot call mutable method 'inc' on immutable variable 'c'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_NOTE, "declare 'c' as mutable with 'var c ...'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "use '*mut T'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "use '[]mut T'"));
    free_sema_fixture(&f);
}

static void test_sema_scoped_aliasing(OcTestCtx *ctx) {
    /* Valid: shared immutable borrows, disjoint struct field borrows, sequential scopes */
    const char *valid =
        "struct Pair {\n"
        "    a: i32\n"
        "    b: i32\n"
        "}\n"
        "fn swap(x: *mut i32, y: *mut i32) {\n"
        "    let tmp = x.*\n"
        "    x.* = y.*\n"
        "    y.* = tmp\n"
        "}\n"
        "fn ok_aliasing() {\n"
        "    var x: i32 = 10\n"
        "    {\n"
        "        let r1 = &x\n"
        "        let r2 = &x\n"
        "        let _ = r1.* + r2.*\n"
        "    }\n"
        "    {\n"
        "        let m = &mut x\n"
        "        m.* = 20\n"
        "    }\n"
        "    var pair = Pair { a: 1, b: 2 }\n"
        "    let pa = &mut pair.a\n"
        "    let pb = &mut pair.b\n"
        "    pa.* = 3\n"
        "    pb.* = 4\n"
        "    var p2 = Pair { a: 5, b: 6 }\n"
        "    swap(&mut p2.a, &mut p2.b)\n"
        "}\n";

    SemaFixture f;
    OC_EXPECT(ctx, analyze_fixture(valid, &f));
    OC_EXPECT_EQ_U64(ctx, f.diag.error_count, 0u);
    free_sema_fixture(&f);

    /* Invalid: overlapping mutable borrows, mut+immut borrow, call-site aliasing */
    const char *invalid =
        "fn swap(x: *mut i32, y: *mut i32) {\n"
        "    x.* = y.*\n"
        "}\n"
        "fn bad_aliasing() {\n"
        "    var x: i32 = 10\n"
        "    let p = &mut x\n"
        "    let q = &mut x\n"
        "    let _ = p.* + q.*\n"
        "}\n"
        "fn bad_call_alias() {\n"
        "    var y: i32 = 5\n"
        "    swap(&mut y, &mut y)\n"
        "}\n"
        "fn bad_shared_mut() {\n"
        "    var z: i32 = 1\n"
        "    let r = &z\n"
        "    let m = &mut z\n"
        "    let _ = r.* + m.*\n"
        "}\n"
        "fn bad_modify_while_borrowed() {\n"
        "    var w: i32 = 1\n"
        "    let r = &w\n"
        "    w = 2\n"
        "    let _ = r.*\n"
        "}\n"
        "fn bad_copy_mut_ref() {\n"
        "    var v: i32 = 1\n"
        "    let p = &mut v\n"
        "    let q = p\n"
        "    let _ = p.* + q.*\n"
        "}\n";

    OC_EXPECT(ctx, !analyze_fixture(invalid, &f));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "overlapping mutable alias: 'x'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "overlapping mutable alias of 'y' in call arguments"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "cannot mutably borrow 'z' while immutably borrowed"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "cannot modify 'w' while borrowed by 'r'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "overlapping mutable alias: 'v'"));
    free_sema_fixture(&f);
}

static void test_sema_stack_escape_analysis(OcTestCtx *ctx) {
    /* Valid: returning pointer into caller-owned slice or pointer param */
    const char *valid =
        "fn first_elem(s: []i32) -> *i32 {\n"
        "    return &s[0]\n"
        "}\n"
        "fn identity_ptr(p: *i32) -> *i32 {\n"
        "    return p\n"
        "}\n";

    SemaFixture f;
    OC_EXPECT(ctx, analyze_fixture(valid, &f));
    OC_EXPECT_EQ_U64(ctx, f.diag.error_count, 0u);
    free_sema_fixture(&f);

    /* Invalid: direct return, transitive return, local array slice return, inner-scope escape, out-ptr escape */
    const char *invalid =
        "fn escape_direct() -> *i32 {\n"
        "    let x: i32 = 42\n"
        "    return &x\n"
        "}\n"
        "fn escape_transitive() -> *i32 {\n"
        "    let y: i32 = 10\n"
        "    let p = &y\n"
        "    return p\n"
        "}\n"
        "fn escape_slice() -> []i32 {\n"
        "    let arr = [1, 2, 3]\n"
        "    return arr\n"
        "}\n"
        "fn escape_inner() {\n"
        "    var outer: ?*i32 = null\n"
        "    {\n"
        "        let inner: i32 = 7\n"
        "        outer = &inner\n"
        "    }\n"
        "    let _ = outer\n"
        "}\n"
        "struct RefWrap { ptr: *i32 }\n"
        "fn escape_struct() -> RefWrap {\n"
        "    let s: i32 = 3\n"
        "    return RefWrap { ptr: &s }\n"
        "}\n"
        "fn escape_out_param(out: *mut *i32) {\n"
        "    let local_v: i32 = 9\n"
        "    out.* = &local_v\n"
        "}\n";

    OC_EXPECT(ctx, !analyze_fixture(invalid, &f));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "reference to local variable 'x' escapes function"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "reference to local variable 'y' escapes function"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "reference to local variable 'arr' escapes function"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "reference to local variable 'inner' escapes its enclosing scope into 'outer'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "reference to local variable 's' escapes function"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "reference to local variable 'local_v' escapes through pointer or slice assignment"));
    free_sema_fixture(&f);
}

static void test_sema_returns_unreachable_and_static_checks(OcTestCtx *ctx) {
    const char *code =
        "fn missing_ret(flag: bool) -> i32 {\n"
        "    if flag {\n"
        "        return 1\n"
        "    }\n"
        "}\n"
        "fn has_unreachable() -> i32 {\n"
        "    return 1\n"
        "    let dead = 2\n"
        "    return dead\n"
        "}\n"
        "fn static_bounds() -> i32 {\n"
        "    let arr = [10, 20, 30]\n"
        "    let bad = arr[5]\n"
        "    let div0 = 10 / 0\n"
        "    break\n"
        "    return bad + div0\n"
        "}\n";

    SemaFixture f;
    OC_EXPECT(ctx, !analyze_fixture(code, &f));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "may exit without returning a value of type 'i32'"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_WARNING, "unreachable statement"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "index 5 out of bounds for array of length 3"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "division by zero"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "'break' outside of loop"));
    free_sema_fixture(&f);
}

static void test_sema_smart_typo_suggestions(OcTestCtx *ctx) {
    const char *code =
        "struct Vec2 {\n"
        "    x: f32\n"
        "    y: f32\n"
        "    fn scale(mut self, k: f32) {\n"
        "        self.x *= k\n"
        "    }\n"
        "}\n"
        "enum Color { Red, Green, Blue }\n"
        "fn test(v: Vec2) {\n"
        "    let total: i32 = 1\n"
        "    let _ = totla\n"
        "    let _ = v.xx\n"
        "    var m = v\n"
        "    m.scal(2.0)\n"
        "    let _ = Color.Grene\n"
        "    let bad_ty: Vec3 = v\n"
        "    let _ = bad_ty\n"
        "}\n";

    SemaFixture f;
    OC_EXPECT(ctx, !analyze_fixture(code, &f));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "did you mean 'total'?"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "did you mean 'x'?"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "did you mean 'scale'?"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "did you mean 'Green'?"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "did you mean 'Vec2'?"));
    free_sema_fixture(&f);
}

static void test_sema_unsafe_enforcement_and_audit(OcTestCtx *ctx) {
    /* Unsafe ops rejected in safe code */
    const char *rejected =
        "extern \"C\" fn puts(s: [*]u8) -> i32\n"
        "fn bad(raw: [*]u8, p: *u8) -> i32 {\n"
        "    let b = raw[0]\n"
        "    let c = raw.*\n"
        "    let next = raw + 1\n"
        "    let addr = p as usize\n"
        "    let _ = (b as usize) + (c as usize) + addr\n"
        "    return puts(next)\n"
        "}\n";

    SemaFixture f;
    OC_EXPECT(ctx, !analyze_fixture(rejected, &f));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "indexing raw multi-item pointer requires an 'unsafe' block"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "dereferencing raw multi-item pointer requires an 'unsafe' block"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "pointer arithmetic requires an 'unsafe' block"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "unchecked pointer cast requires an 'unsafe' block"));
    OC_EXPECT(ctx, diag_contains(&f.diag, OC_DIAG_ERROR, "calling extern function 'puts' requires an 'unsafe' block"));
    free_sema_fixture(&f);

    /* Same ops accepted inside unsafe block and audited cleanly */
    const char *audited =
        "extern \"C\" fn puts(s: [*]u8) -> i32\n"
        "extern struct CHeader { magic: u32 }\n"
        "fn safe_wrapper(raw: [*]u8, p: *u8) -> i32 {\n"
        "    unsafe {\n"
        "        let b = raw[0]\n"
        "        let c = raw.*\n"
        "        let next = raw + 1\n"
        "        let addr = p as usize\n"
        "        let _ = (b as usize) + (c as usize) + addr\n"
        "        return puts(next)\n"
        "    }\n"
        "}\n";

    OC_EXPECT(ctx, analyze_fixture(audited, &f));
    OC_EXPECT_EQ_U64(ctx, f.diag.error_count, 0u);
    OC_EXPECT_EQ_U64(ctx, f.sema.unsafe_count, 3u);

    OcStrBuf report;
    oc_strbuf_init(&report);
    oc_sema_format_unsafe_audit(&f.sema, &report);
    const char *text = oc_strbuf_cstr(&report);
    OC_EXPECT(ctx, strstr(text, "1 unsafe block, 2 extern boundaries") != NULL);
    OC_EXPECT(ctx, strstr(text, "[extern fn] extern \"C\" fn puts") != NULL);
    OC_EXPECT(ctx, strstr(text, "[extern struct] CHeader") != NULL);
    OC_EXPECT(ctx, strstr(text, "[unsafe block] in fn 'safe_wrapper'") != NULL);
    OC_EXPECT(ctx, strstr(text, "extern-call") != NULL);
    OC_EXPECT(ctx, strstr(text, "raw-ptr-deref") != NULL);
    OC_EXPECT(ctx, strstr(text, "raw-ptr-index") != NULL);
    OC_EXPECT(ctx, strstr(text, "ptr-arith") != NULL);
    OC_EXPECT(ctx, strstr(text, "unchecked-cast") != NULL);
    oc_strbuf_free(&report);

    free_sema_fixture(&f);
}

void oc_register_sema_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "sema/spec_complete_example", test_sema_spec_complete_example);
    oc_run_test(ctx, "sema/scoped_symbols_and_cycles", test_sema_scoped_symbols_and_cycles);
    oc_run_test(ctx, "sema/strict_typing_and_layout", test_sema_strict_typing_and_layout);
    oc_run_test(ctx, "sema/flow_narrowing", test_sema_flow_narrowing);
    oc_run_test(ctx, "sema/match_exhaustiveness", test_sema_match_exhaustiveness);
    oc_run_test(ctx, "sema/error_unions_and_defer", test_sema_error_unions_and_defer);
    oc_run_test(ctx, "sema/definite_initialization", test_sema_definite_initialization);
    oc_run_test(ctx, "sema/immutability_and_fixits", test_sema_immutability_and_fixits);
    oc_run_test(ctx, "sema/scoped_aliasing", test_sema_scoped_aliasing);
    oc_run_test(ctx, "sema/stack_escape_analysis", test_sema_stack_escape_analysis);
    oc_run_test(ctx, "sema/returns_unreachable_and_static_checks", test_sema_returns_unreachable_and_static_checks);
    oc_run_test(ctx, "sema/smart_typo_suggestions", test_sema_smart_typo_suggestions);
    oc_run_test(ctx, "sema/unsafe_enforcement_and_audit", test_sema_unsafe_enforcement_and_audit);
}
