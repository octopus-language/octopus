#include "common/diag.h"
#include "common/fs.h"
#include "common/str.h"
#include "frontend/ast.h"
#include "frontend/lexer.h"
#include "frontend/parser.h"
#include "test_harness.h"

typedef struct {
    OcSourceFile src;
    OcDiagEngine diag;
    OcTokenList tokens;
    OcModule mod;
} ParsedFixture;

static bool parse_fixture(const char *code, ParsedFixture *out) {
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

    return oc_parse_module(&out->src, &out->tokens, &out->diag, &out->mod);
}

static void free_fixture(ParsedFixture *f) {
    oc_module_destroy(&f->mod);
    oc_token_list_free(&f->tokens);
    oc_diag_destroy(&f->diag);
    oc_source_free(&f->src);
}

static void test_parser_precedence(OcTestCtx *ctx) {
    const char *code =
        "fn check(flags: u32, MASK: u32, a: bool, b: bool, c: bool, x: i32) {\n"
        "    let e1 = 1 + 2 * 3\n"
        "    let e2 = flags & MASK == 0\n"
        "    let e3 = a or b and not c\n"
        "    let e4 = x as i64 *% 3 +% 1\n"
        "    let e5 = f(x)[0].ptr.*\n"
        "}\n";

    ParsedFixture pf;
    OC_EXPECT(ctx, parse_fixture(code, &pf));
    OC_EXPECT_EQ_U64(ctx, pf.diag.error_count, 0u);
    OC_EXPECT_EQ_U64(ctx, pf.mod.item_count, 1u);

    const OcStmt *body = pf.mod.items[0]->as.fn_decl.body;
    OC_EXPECT_EQ_U64(ctx, body->as.block.stmt_count, 5u);

    /* e1: 1 + (2 * 3) */
    const OcExpr *e1 = body->as.block.stmts[0]->as.binding.init;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e1->kind, (uint64_t)OC_EXPR_BINARY);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e1->as.binary.op, (uint64_t)OC_BIN_ADD);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e1->as.binary.rhs->kind, (uint64_t)OC_EXPR_BINARY);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e1->as.binary.rhs->as.binary.op, (uint64_t)OC_BIN_MUL);

    /* e2: (flags & MASK) == 0  (bitwise binds tighter than ==) */
    const OcExpr *e2 = body->as.block.stmts[1]->as.binding.init;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e2->kind, (uint64_t)OC_EXPR_BINARY);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e2->as.binary.op, (uint64_t)OC_BIN_EQ);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e2->as.binary.lhs->kind, (uint64_t)OC_EXPR_BINARY);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e2->as.binary.lhs->as.binary.op, (uint64_t)OC_BIN_BIT_AND);

    /* e3: a or (b and (not c)) */
    const OcExpr *e3 = body->as.block.stmts[2]->as.binding.init;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e3->as.binary.op, (uint64_t)OC_BIN_LOG_OR);
    const OcExpr *e3_rhs = e3->as.binary.rhs;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e3_rhs->as.binary.op, (uint64_t)OC_BIN_LOG_AND);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e3_rhs->as.binary.rhs->kind, (uint64_t)OC_EXPR_UNARY);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e3_rhs->as.binary.rhs->as.unary.op, (uint64_t)OC_UNARY_LOG_NOT);

    /* e4: ((x as i64) *% 3) +% 1 */
    const OcExpr *e4 = body->as.block.stmts[3]->as.binding.init;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e4->as.binary.op, (uint64_t)OC_BIN_WRAP_ADD);
    const OcExpr *e4_lhs = e4->as.binary.lhs;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e4_lhs->as.binary.op, (uint64_t)OC_BIN_WRAP_MUL);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e4_lhs->as.binary.lhs->kind, (uint64_t)OC_EXPR_CAST);

    /* e5: (((f(x))[0]).ptr).* */
    const OcExpr *e5 = body->as.block.stmts[4]->as.binding.init;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e5->kind, (uint64_t)OC_EXPR_DEREF);
    const OcExpr *e5_field = e5->as.deref.target;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e5_field->kind, (uint64_t)OC_EXPR_FIELD);
    OC_EXPECT(ctx, oc_str_eq_cstr(e5_field->as.field.field.name, "ptr"));
    const OcExpr *e5_idx = e5_field->as.field.target;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e5_idx->kind, (uint64_t)OC_EXPR_INDEX);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e5_idx->as.index.target->kind, (uint64_t)OC_EXPR_CALL);

    free_fixture(&pf);
}

static void test_parser_types(OcTestCtx *ctx) {
    const char *code =
        "type OptPtr = ?*mut i32\n"
        "type MutSlice = []mut u8\n"
        "type RawBuf = [*]u8\n"
        "type Fixed = [16]f32\n"
        "type ResultCfg = Config ! IoError\n"
        "type AnyErr = !void\n"
        "type Callback = fn(i32, math.Vec2) -> bool\n";

    ParsedFixture pf;
    OC_EXPECT(ctx, parse_fixture(code, &pf));
    OC_EXPECT_EQ_U64(ctx, pf.diag.error_count, 0u);
    OC_EXPECT_EQ_U64(ctx, pf.mod.item_count, 7u);

    /* ?*mut i32 */
    const OcTypeNode *t0 = pf.mod.items[0]->as.type_alias.target;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)t0->kind, (uint64_t)OC_TYPE_OPTIONAL);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)t0->as.optional.inner->kind, (uint64_t)OC_TYPE_PTR);
    OC_EXPECT(ctx, t0->as.optional.inner->as.ptr.is_mut);

    /* []mut u8 */
    const OcTypeNode *t1 = pf.mod.items[1]->as.type_alias.target;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)t1->kind, (uint64_t)OC_TYPE_SLICE);
    OC_EXPECT(ctx, t1->as.ptr.is_mut);

    /* [*]u8 */
    const OcTypeNode *t2 = pf.mod.items[2]->as.type_alias.target;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)t2->kind, (uint64_t)OC_TYPE_MANY_PTR);
    OC_EXPECT(ctx, !t2->as.ptr.is_mut);

    /* [16]f32 */
    const OcTypeNode *t3 = pf.mod.items[3]->as.type_alias.target;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)t3->kind, (uint64_t)OC_TYPE_ARRAY);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)t3->as.array.len_expr->kind, (uint64_t)OC_EXPR_INT_LIT);

    /* Config ! IoError */
    const OcTypeNode *t4 = pf.mod.items[4]->as.type_alias.target;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)t4->kind, (uint64_t)OC_TYPE_ERROR_UNION);
    OC_EXPECT(ctx, t4->as.error_union.err_type != NULL);

    /* !void */
    const OcTypeNode *t5 = pf.mod.items[5]->as.type_alias.target;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)t5->kind, (uint64_t)OC_TYPE_ERROR_UNION);
    OC_EXPECT(ctx, t5->as.error_union.err_type == NULL);

    /* fn(i32, math.Vec2) -> bool */
    const OcTypeNode *t6 = pf.mod.items[6]->as.type_alias.target;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)t6->kind, (uint64_t)OC_TYPE_FN);
    OC_EXPECT_EQ_U64(ctx, t6->as.fn_type.param_count, 2u);
    OC_EXPECT_EQ_U64(ctx, t6->as.fn_type.params[1]->as.named.segment_count, 2u);

    free_fixture(&pf);
}

static void test_parser_items_and_attrs(OcTestCtx *ctx) {
    const char *code =
        "import std.io\n"
        "import math.vec as vec\n"
        "pub const MAX_LEN: usize = 64\n"
        "extern \"C\" fn puts(s: [*]u8) -> i32\n"
        "/// 2D vector\n"
        "@align(16)\n"
        "@packed\n"
        "pub struct Vec2 {\n"
        "    x: f32\n"
        "    y: f32\n"
        "    fn scale(mut self, f: f32) {\n"
        "        self.x *= f\n"
        "        self.y *= f\n"
        "    }\n"
        "}\n"
        "enum Token {\n"
        "    Eof\n"
        "    Int(i64)\n"
        "    Ident(str)\n"
        "}\n"
        "error IoError {\n"
        "    NotFound\n"
        "    UnexpectedEof\n"
        "}\n";

    ParsedFixture pf;
    OC_EXPECT(ctx, parse_fixture(code, &pf));
    OC_EXPECT_EQ_U64(ctx, pf.diag.error_count, 0u);
    OC_EXPECT_EQ_U64(ctx, pf.mod.item_count, 7u);

    OC_EXPECT_EQ_U64(ctx, (uint64_t)pf.mod.items[0]->kind, (uint64_t)OC_ITEM_IMPORT);
    OC_EXPECT_EQ_U64(ctx, pf.mod.items[0]->as.import_decl.path_count, 2u);
    OC_EXPECT(ctx, !pf.mod.items[0]->as.import_decl.has_alias);

    OC_EXPECT(ctx, pf.mod.items[1]->as.import_decl.has_alias);
    OC_EXPECT(ctx, oc_str_eq_cstr(pf.mod.items[1]->as.import_decl.alias.name, "vec"));

    OC_EXPECT(ctx, pf.mod.items[2]->is_pub);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)pf.mod.items[3]->kind, (uint64_t)OC_ITEM_EXTERN_FN);
    OC_EXPECT(ctx, oc_str_eq_cstr(pf.mod.items[3]->as.fn_decl.abi, "\"C\""));

    const OcItem *st = pf.mod.items[4];
    OC_EXPECT_EQ_U64(ctx, (uint64_t)st->kind, (uint64_t)OC_ITEM_STRUCT);
    OC_EXPECT(ctx, st->is_pub);
    OC_EXPECT_EQ_U64(ctx, st->doc_count, 1u);
    OC_EXPECT_EQ_U64(ctx, st->attr_count, 2u);
    OC_EXPECT_EQ_U64(ctx, st->as.struct_decl.field_count, 2u);
    OC_EXPECT_EQ_U64(ctx, st->as.struct_decl.method_count, 1u);
    OC_EXPECT(ctx, st->as.struct_decl.methods[0]->as.fn_decl.params[0].is_self);
    OC_EXPECT(ctx, st->as.struct_decl.methods[0]->as.fn_decl.params[0].is_mut);

    const OcItem *en = pf.mod.items[5];
    OC_EXPECT_EQ_U64(ctx, (uint64_t)en->kind, (uint64_t)OC_ITEM_ENUM);
    OC_EXPECT_EQ_U64(ctx, en->as.enum_decl.variant_count, 3u);
    OC_EXPECT_EQ_U64(ctx, en->as.enum_decl.variants[0].payload_count, 0u);
    OC_EXPECT_EQ_U64(ctx, en->as.enum_decl.variants[1].payload_count, 1u);

    const OcItem *er = pf.mod.items[6];
    OC_EXPECT_EQ_U64(ctx, (uint64_t)er->kind, (uint64_t)OC_ITEM_ERROR);
    OC_EXPECT_EQ_U64(ctx, er->as.error_decl.variant_count, 2u);

    free_fixture(&pf);
}

static void test_parser_control_flow_and_errors(OcTestCtx *ctx) {
    const char *code =
        "fn run(items: []i32, tok: Token, done: bool) -> !i32 {\n"
        "    var total: i32 = 0\n"
        "    defer cleanup()\n"
        "    errdefer rollback()\n"
        "    if let idx = find(items, 42) {\n"
        "        total += idx as i32\n"
        "    } else if done {\n"
        "        return 0\n"
        "    } else {\n"
        "        total = parse(items) orelse 8080\n"
        "    }\n"
        "    for i in 0..=10 {\n"
        "        total += i\n"
        "    }\n"
        "    while total > 100 {\n"
        "        total -= 10\n"
        "    }\n"
        "    loop {\n"
        "        break\n"
        "    }\n"
        "    match tok {\n"
        "        Token.Eof => return 0\n"
        "        Token.Int(n) => total += n\n"
        "        _ => continue\n"
        "    }\n"
        "    unsafe {\n"
        "        puts(raw_ptr)\n"
        "    }\n"
        "    let bytes = try read_file(path)\n"
        "    let cfg = parse_cfg(bytes) catch |err| {\n"
        "        return 1\n"
        "    }\n"
        "    return total\n"
        "}\n";

    ParsedFixture pf;
    OC_EXPECT(ctx, parse_fixture(code, &pf));
    OC_EXPECT_EQ_U64(ctx, pf.diag.error_count, 0u);
    OC_EXPECT_EQ_U64(ctx, pf.mod.item_count, 1u);

    const OcStmt *body = pf.mod.items[0]->as.fn_decl.body;
    OC_EXPECT_EQ_U64(ctx, body->as.block.stmt_count, 12u);

    OC_EXPECT_EQ_U64(ctx, (uint64_t)body->as.block.stmts[1]->kind, (uint64_t)OC_STMT_DEFER);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)body->as.block.stmts[2]->kind, (uint64_t)OC_STMT_ERRDEFER);

    const OcStmt *if_st = body->as.block.stmts[3];
    OC_EXPECT_EQ_U64(ctx, (uint64_t)if_st->kind, (uint64_t)OC_STMT_IF);
    OC_EXPECT(ctx, if_st->as.if_stmt.is_if_let);
    OC_EXPECT(ctx, if_st->as.if_stmt.else_branch != NULL);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)if_st->as.if_stmt.else_branch->kind, (uint64_t)OC_STMT_IF);

    const OcStmt *for_st = body->as.block.stmts[4];
    OC_EXPECT_EQ_U64(ctx, (uint64_t)for_st->kind, (uint64_t)OC_STMT_FOR);
    OC_EXPECT(ctx, for_st->as.for_stmt.iterable->as.range.inclusive);

    const OcStmt *match_st = body->as.block.stmts[7];
    OC_EXPECT_EQ_U64(ctx, (uint64_t)match_st->kind, (uint64_t)OC_STMT_MATCH);
    OC_EXPECT_EQ_U64(ctx, match_st->as.match_stmt.arm_count, 3u);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)match_st->as.match_stmt.arms[2].pattern->kind,
                     (uint64_t)OC_PAT_WILDCARD);

    const OcExpr *catch_e = body->as.block.stmts[10]->as.binding.init;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)catch_e->kind, (uint64_t)OC_EXPR_CATCH);
    OC_EXPECT(ctx, catch_e->as.catch_expr.has_binding);
    OC_EXPECT(ctx, oc_str_eq_cstr(catch_e->as.catch_expr.err_binding.name, "err"));
    OC_EXPECT(ctx, catch_e->as.catch_expr.handler_block != NULL);

    free_fixture(&pf);
}

/* Control flow used as a value, loop labels and forms, panics, array conveniences */
static void test_parser_value_exprs_and_loops(OcTestCtx *ctx) {
    const char *code =
        "struct Cfg { retries: u32 = 3, name: str }\n"
        "fn run(xs: []i64, o: ?i64) -> i64 {\n"
        "    let a = if xs.len > 0 { xs[0] } else { 0 }\n"
        "    let b = match a { 0 => 1, _ => { let t = a; t * 2 } }\n"
        "    let c = { let q = 4; q + 1 }\n"
        "    let d = loop { break 7 }\n"
        "    outer: for i, x in xs {\n"
        "        inner: while let v = o {\n"
        "            if v > x { continue outer }\n"
        "            break inner\n"
        "        }\n"
        "    }\n"
        "    assert(a >= 0, \"negative\")\n"
        "    let buf = [0; 64]\n"
        "    let tail = xs[1..]\n"
        "    let head = xs[..2]\n"
        "    let all = xs[..]\n"
        "    if a < 0 { unreachable }\n"
        "    return @panic(\"done\")\n"
        "}\n";

    ParsedFixture pf;
    OC_EXPECT(ctx, parse_fixture(code, &pf));
    OC_EXPECT_EQ_U64(ctx, pf.diag.error_count, 0u);
    OC_EXPECT_EQ_U64(ctx, pf.mod.item_count, 2u);

    const OcStructField *f0 = &pf.mod.items[0]->as.struct_decl.fields[0];
    OC_EXPECT(ctx, f0->default_value != NULL);
    OC_EXPECT(ctx, pf.mod.items[0]->as.struct_decl.fields[1].default_value == NULL);

    const OcStmt *body = pf.mod.items[1]->as.fn_decl.body;
    OC_EXPECT_EQ_U64(ctx, body->as.block.stmt_count, 12u);
    const OcExpr *ife = body->as.block.stmts[0]->as.binding.init;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)ife->kind, (uint64_t)OC_EXPR_STMT);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)ife->as.stmt_expr.stmt->kind, (uint64_t)OC_STMT_IF);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)body->as.block.stmts[1]->as.binding.init->as.stmt_expr.stmt->kind,
                     (uint64_t)OC_STMT_MATCH);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)body->as.block.stmts[2]->as.binding.init->as.stmt_expr.stmt->kind,
                     (uint64_t)OC_STMT_BLOCK);
    const OcStmt *lp = body->as.block.stmts[3]->as.binding.init->as.stmt_expr.stmt;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)lp->kind, (uint64_t)OC_STMT_LOOP);
    const OcStmt *brk = lp->as.loop_stmt.body->as.block.stmts[0];
    OC_EXPECT_EQ_U64(ctx, (uint64_t)brk->kind, (uint64_t)OC_STMT_BREAK);
    OC_EXPECT(ctx, brk->as.jump.value != NULL);

    const OcStmt *outer = body->as.block.stmts[4];
    OC_EXPECT_EQ_U64(ctx, (uint64_t)outer->kind, (uint64_t)OC_STMT_FOR);
    OC_EXPECT(ctx, oc_str_eq_cstr(outer->label.name, "outer"));
    OC_EXPECT(ctx, outer->as.for_stmt.has_index);
    OC_EXPECT(ctx, oc_str_eq_cstr(outer->as.for_stmt.index_var.name, "i"));
    OC_EXPECT(ctx, oc_str_eq_cstr(outer->as.for_stmt.iter_var.name, "x"));
    const OcStmt *inner = outer->as.for_stmt.body->as.block.stmts[0];
    OC_EXPECT(ctx, inner->as.while_stmt.is_while_let);
    OC_EXPECT(ctx, oc_str_eq_cstr(inner->label.name, "inner"));
    const OcStmt *cont = inner->as.while_stmt.body->as.block.stmts[0]->as.if_stmt.then_block->as.block.stmts[0];
    OC_EXPECT_EQ_U64(ctx, (uint64_t)cont->kind, (uint64_t)OC_STMT_CONTINUE);
    OC_EXPECT(ctx, oc_str_eq_cstr(cont->as.jump.label.name, "outer"));
    const OcStmt *brk2 = inner->as.while_stmt.body->as.block.stmts[1];
    OC_EXPECT(ctx, oc_str_eq_cstr(brk2->as.jump.label.name, "inner"));
    OC_EXPECT(ctx, brk2->as.jump.value == NULL);

    OC_EXPECT_EQ_U64(ctx, (uint64_t)body->as.block.stmts[5]->kind, (uint64_t)OC_STMT_ASSERT);
    OC_EXPECT(ctx, body->as.block.stmts[5]->as.assert_stmt.msg != NULL);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)body->as.block.stmts[6]->as.binding.init->kind,
                     (uint64_t)OC_EXPR_ARRAY_REPEAT);
    const OcExpr *tail = body->as.block.stmts[7]->as.binding.init->as.index.index;
    OC_EXPECT(ctx, tail->as.range.start != NULL && tail->as.range.end == NULL);
    const OcExpr *head = body->as.block.stmts[8]->as.binding.init->as.index.index;
    OC_EXPECT(ctx, head->as.range.start == NULL && head->as.range.end != NULL);
    const OcExpr *all = body->as.block.stmts[9]->as.binding.init->as.index.index;
    OC_EXPECT(ctx, all->as.range.start == NULL && all->as.range.end == NULL);
    const OcStmt *unr = body->as.block.stmts[10]->as.if_stmt.then_block->as.block.stmts[0];
    OC_EXPECT_EQ_U64(ctx, (uint64_t)unr->as.expr_stmt.expr->kind, (uint64_t)OC_EXPR_UNREACHABLE);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)body->as.block.stmts[11]->as.ret.value->kind, (uint64_t)OC_EXPR_BUILTIN);
    free_fixture(&pf);

    /* `break name` with no such label is a value; `continue name` must name a loop */
    ParsedFixture bad;
    OC_EXPECT(ctx, !parse_fixture("fn f() { loop { continue nope } }\n", &bad) || bad.diag.error_count > 0u);
    free_fixture(&bad);
    /* A label only goes on a loop */
    ParsedFixture bad2;
    OC_EXPECT(ctx, !parse_fixture("fn f() { lbl: if true { } }\n", &bad2) || bad2.diag.error_count > 0u);
    free_fixture(&bad2);
}

static void test_parser_struct_lit_and_multiline(OcTestCtx *ctx) {
    const char *code =
        "fn make() {\n"
        "    let v = math.Vec2 { x: 1.0, y: 2.0 }\n"
        "    let e = Empty {}\n"
        "    let s = builder\n"
        "        .push(\"hello\")\n"
        "        .finish()\n"
        "    let sum = 10 +\n"
        "        20\n"
        "    foo()\n"
        "    (1 + 2)\n"
        "}\n";

    ParsedFixture pf;
    OC_EXPECT(ctx, parse_fixture(code, &pf));
    OC_EXPECT_EQ_U64(ctx, pf.diag.error_count, 0u);

    const OcStmt *body = pf.mod.items[0]->as.fn_decl.body;
    /* Expect 6 distinct statements: v, e, s, sum, foo(), (1 + 2) */
    OC_EXPECT_EQ_U64(ctx, body->as.block.stmt_count, 6u);

    const OcExpr *v_init = body->as.block.stmts[0]->as.binding.init;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)v_init->kind, (uint64_t)OC_EXPR_STRUCT_LIT);
    OC_EXPECT_EQ_U64(ctx, v_init->as.struct_lit.type_path->as.named.segment_count, 2u);
    OC_EXPECT_EQ_U64(ctx, v_init->as.struct_lit.field_count, 2u);

    const OcExpr *e_init = body->as.block.stmts[1]->as.binding.init;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)e_init->kind, (uint64_t)OC_EXPR_STRUCT_LIT);
    OC_EXPECT_EQ_U64(ctx, e_init->as.struct_lit.field_count, 0u);

    /* builder.push("hello").finish() */
    const OcExpr *s_init = body->as.block.stmts[2]->as.binding.init;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)s_init->kind, (uint64_t)OC_EXPR_CALL);
    OC_EXPECT(ctx, oc_str_eq_cstr(s_init->as.call.callee->as.field.field.name, "finish"));

    free_fixture(&pf);
}

static void test_parser_error_recovery(OcTestCtx *ctx) {
    const char *code =
        "fn broken() {\n"
        "    let missing_init\n"
        "    let bad_cmp = 1 < 2 < 3\n"
        "    let bad_rng = 0..5..10\n"
        "    let recovered = 42\n"
        "}\n"
        "\n"
        "fn healthy(x: i32) -> i32 {\n"
        "    return x + 1\n"
        "}\n";

    ParsedFixture pf;
    bool ok = parse_fixture(code, &pf);
    OC_EXPECT(ctx, !ok);
    OC_EXPECT(ctx, pf.diag.error_count >= 3u);

    /* Both functions should still be recovered into the module AST. */
    OC_EXPECT_EQ_U64(ctx, pf.mod.item_count, 2u);
    OC_EXPECT(ctx, oc_str_eq_cstr(pf.mod.items[1]->as.fn_decl.name.name, "healthy"));
    OC_EXPECT_EQ_U64(ctx, pf.mod.items[1]->as.fn_decl.body->as.block.stmt_count, 1u);

    free_fixture(&pf);

    /* `{ field: ... }` after something that is not a type path is not a struct literal:
     * an error, not a parser that loops forever */
    ok = parse_fixture("fn f() {\n    let x = g().h { a: 1 }\n    let y = v[0]() { b: 2 }\n}\n", &pf);
    OC_EXPECT(ctx, !ok);
    OC_EXPECT(ctx, pf.diag.error_count >= 2u);
    OC_EXPECT_EQ_U64(ctx, pf.mod.item_count, 1u);
    free_fixture(&pf);
}

void oc_register_parser_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "parser_precedence", test_parser_precedence);
    oc_run_test(ctx, "parser_types", test_parser_types);
    oc_run_test(ctx, "parser_items_and_attrs", test_parser_items_and_attrs);
    oc_run_test(ctx, "parser_control_flow_and_errors", test_parser_control_flow_and_errors);
    oc_run_test(ctx, "parser_value_exprs_and_loops", test_parser_value_exprs_and_loops);
    oc_run_test(ctx, "parser_struct_lit_and_multiline", test_parser_struct_lit_and_multiline);
    oc_run_test(ctx, "parser_error_recovery", test_parser_error_recovery);
}
