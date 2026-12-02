#include "common/diag.h"
#include "common/fs.h"
#include "common/str.h"
#include "frontend/ast.h"
#include "frontend/lexer.h"
#include "frontend/parser.h"
#include "ir/ir.h"
#include "ir/ir_lower.h"
#include "ir/ir_opt.h"
#include "sema/sema.h"
#include "test_harness.h"

#include <string.h>

typedef struct {
    OcSourceFile src;
    OcDiagEngine diag;
    OcTokenList tokens;
    OcModule mod;
    OcSemaResult sema;
    OcIrModule ir;
} IrFixture;

static bool compile_to_ir(const char *code, OcOptLevel level, OcIrOptStats *stats, IrFixture *out) {
    memset(out, 0, sizeof(*out));
    if (oc_source_from_memory("test.oct", oc_str_from_cstr(code), &out->src) != OC_FILE_OK) {
        return false;
    }
    oc_diag_init(&out->diag);
    oc_token_list_init(&out->tokens);

    OcLexer lex;
    oc_lexer_init(&lex, &out->src, &out->diag);
    if (!oc_lexer_tokenize_all(&lex, &out->tokens)) return false;
    if (!oc_parse_module(&out->src, &out->tokens, &out->diag, &out->mod)) return false;
    if (!oc_sema_analyze(&out->mod, &out->diag, &out->sema)) return false;
    if (!oc_ir_lower_module(&out->mod, &out->sema, &out->diag, &out->ir)) return false;
    if (!oc_ir_optimize_module(&out->ir, level, stats, &out->diag)) return false;
    return oc_ir_verify_module(&out->ir, &out->diag);
}

static void free_ir_fixture(IrFixture *f) {
    oc_ir_module_destroy(&f->ir);
    oc_sema_result_destroy(&f->sema);
    oc_module_destroy(&f->mod);
    oc_token_list_free(&f->tokens);
    oc_diag_destroy(&f->diag);
    oc_source_free(&f->src);
}

static size_t count_ir_op(const OcIrFn *fn, OcIrOp op) {
    size_t n = 0;
    for (size_t b = 0; b < fn->block_count; b++) {
        const OcIrBlock *blk = &fn->blocks[b];
        if (blk->removed) continue;
        for (size_t i = 0; i < blk->inst_count; i++) {
            if (!blk->insts[i].is_dead && blk->insts[i].op == op) {
                n++;
            }
        }
    }
    return n;
}

static size_t count_live_blocks(const OcIrFn *fn) {
    size_t n = 0;
    for (size_t b = 0; b < fn->block_count; b++) {
        if (!fn->blocks[b].removed) n++;
    }
    return n;
}

static const OcIrFn *find_ir_fn(const OcIrModule *mod, const char *name) {
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (oc_str_eq_cstr(mod->fns[i]->name, name)) {
            return mod->fns[i];
        }
    }
    return NULL;
}

static void test_ir_spec_program_all_levels(OcTestCtx *ctx) {
    const char *code =
        "struct Counter {\n"
        "    value: i32\n"
        "    step: i32\n"
        "    fn tick(mut self) {\n"
        "        self.value += self.step\n"
        "    }\n"
        "}\n"
        "fn sum_positive(nums: []i32) -> i32 {\n"
        "    var total: i32 = 0\n"
        "    for n in nums {\n"
        "        if n > 0 and n < 1000 {\n"
        "            total += n\n"
        "        }\n"
        "    }\n"
        "    return total\n"
        "}\n"
        "fn find_first(nums: []i32, target: i32) -> ?usize {\n"
        "    for i in 0..nums.len {\n"
        "        if nums[i] == target {\n"
        "            return i\n"
        "        }\n"
        "    }\n"
        "    return null\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    var c = Counter { value: 10, step: 5 }\n"
        "    c.tick()\n"
        "    let values = [10, -3, 25, 42]\n"
        "    let total = sum_positive(values)\n"
        "    if let idx = find_first(values, 25) {\n"
        "        if total > 0 and idx == 2 {\n"
        "            return c.value - 20\n"
        "        }\n"
        "    }\n"
        "    return 1\n"
        "}\n";

    OcOptLevel levels[] = { OC_OPT_O0, OC_OPT_O1, OC_OPT_O2 };
    for (size_t i = 0; i < OC_ARRAY_LEN(levels); i++) {
        IrFixture f;
        OcIrOptStats stats = { 0 };
        OC_EXPECT(ctx, compile_to_ir(code, levels[i], &stats, &f));
        OC_EXPECT_EQ_U64(ctx, f.diag.error_count, 0u);
        OC_EXPECT_EQ_U64(ctx, f.ir.fn_count, 4u);

        if (levels[i] == OC_OPT_O2) {
            const OcIrFn *sum_fn = find_ir_fn(&f.ir, "sum_positive");
            const OcIrFn *find_fn = find_ir_fn(&f.ir, "find_first");
            OC_EXPECT(ctx, sum_fn != NULL && find_fn != NULL);
            /* Both loops' bounds checks are statically proven safe and elided at -O2! */
            OC_EXPECT_EQ_U64(ctx, count_ir_op(sum_fn, OC_IR_BOUNDS_CHECK), 0u);
            OC_EXPECT_EQ_U64(ctx, count_ir_op(find_fn, OC_IR_BOUNDS_CHECK), 0u);
        }

        OcStrBuf dump;
        oc_strbuf_init(&dump);
        oc_ir_format_module(&f.ir, &dump);
        OC_EXPECT(ctx, strstr(oc_strbuf_cstr(&dump), "fn @Counter.tick") != NULL);
        OC_EXPECT(ctx, strstr(oc_strbuf_cstr(&dump), "fn @find_first") != NULL);
        oc_strbuf_free(&dump);

        free_ir_fixture(&f);
    }
}

static void test_ir_verifier_rejects_malformed(OcTestCtx *ctx) {
    OcArena arena;
    oc_arena_init(&arena, 4096u);
    OcTypeTable tt;
    oc_type_table_init(&tt, &arena);

    OcDiagEngine diag;
    oc_diag_init(&diag);

    /* 1. Missing terminator */
    {
        OcIrModule m;
        oc_ir_module_init(&m, NULL, &tt);
        OcIrFn *fn = oc_ir_fn_new(&m, OC_STR_LIT("bad_term"), NULL, 0, tt.ty_void, false, OC_STR_LIT(""));
        OcBlockId b0 = oc_ir_block_new(fn, OC_STR_LIT("entry"));
        oc_ir_emit_const_int(fn, b0, tt.ty_i32, 1u);
        OC_EXPECT(ctx, !oc_ir_verify_fn(fn, &diag));
        oc_ir_module_destroy(&m);
    }

    /* 2. Branch argument count mismatch */
    {
        oc_diag_clear(&diag);
        OcIrModule m;
        oc_ir_module_init(&m, NULL, &tt);
        OcIrFn *fn = oc_ir_fn_new(&m, OC_STR_LIT("bad_args"), NULL, 0, tt.ty_void, false, OC_STR_LIT(""));
        OcBlockId b0 = oc_ir_block_new(fn, OC_STR_LIT("entry"));
        OcBlockId b1 = oc_ir_block_new(fn, OC_STR_LIT("next"));
        oc_ir_block_add_param(fn, b1, tt.ty_i32);
        oc_ir_emit_br(fn, b0, b1, NULL, 0); /* Missing 1 arg */
        oc_ir_emit_ret(fn, b1, OC_VAL_INVALID);
        OC_EXPECT(ctx, !oc_ir_verify_fn(fn, &diag));
        oc_ir_module_destroy(&m);
    }

    /* 3. SSA dominance violation (using value defined in non-dominating sibling branch) */
    {
        oc_diag_clear(&diag);
        OcIrModule m;
        oc_ir_module_init(&m, NULL, &tt);
        const OcType *pt = tt.ty_bool;
        OcIrFn *fn = oc_ir_fn_new(&m, OC_STR_LIT("bad_dom"), &pt, 1u, tt.ty_i32, false, OC_STR_LIT(""));
        OcBlockId b0 = oc_ir_block_new(fn, OC_STR_LIT("entry"));
        OcValId cond = oc_ir_block_add_param(fn, b0, tt.ty_bool);
        OcBlockId b1 = oc_ir_block_new(fn, OC_STR_LIT("then"));
        OcBlockId b2 = oc_ir_block_new(fn, OC_STR_LIT("else"));
        OcBlockId b3 = oc_ir_block_new(fn, OC_STR_LIT("merge"));

        oc_ir_emit_br_cond(fn, b0, cond, b1, NULL, 0, b2, NULL, 0);
        OcValId only_in_b1 = oc_ir_emit_const_int(fn, b1, tt.ty_i32, 7u);
        oc_ir_emit_br(fn, b1, b3, NULL, 0);
        oc_ir_emit_br(fn, b2, b3, NULL, 0);
        oc_ir_emit_ret(fn, b3, only_in_b1); /* b1 does NOT dominate b3! */

        OC_EXPECT(ctx, !oc_ir_verify_fn(fn, &diag));
        oc_ir_module_destroy(&m);
    }

    oc_diag_destroy(&diag);
    oc_arena_destroy(&arena);
}

static void test_ir_mem2reg_ssa_promotion(OcTestCtx *ctx) {
    const char *code =
        "fn count_up(n: i32) -> i32 {\n"
        "    var acc: i32 = 0\n"
        "    var i: i32 = 0\n"
        "    while i < n {\n"
        "        acc += i\n"
        "        i += 1\n"
        "    }\n"
        "    return acc\n"
        "}\n"
        "fn addr_taken_stays(x: i32) -> i32 {\n"
        "    var local: i32 = x\n"
        "    let p = &mut local\n"
        "    p.* = 99\n"
        "    return local\n"
        "}\n";

    IrFixture f;
    OcIrOptStats stats = { 0 };
    OC_EXPECT(ctx, compile_to_ir(code, OC_OPT_O1, &stats, &f));
    OC_EXPECT(ctx, stats.slots_promoted >= 3u);

    const OcIrFn *cu = find_ir_fn(&f.ir, "count_up");
    OC_EXPECT(ctx, cu != NULL);
    /* All scalar slots in count_up promoted to SSA block parameters! */
    OC_EXPECT_EQ_U64(ctx, count_ir_op(cu, OC_IR_SLOT_LOAD), 0u);
    OC_EXPECT_EQ_U64(ctx, count_ir_op(cu, OC_IR_SLOT_STORE), 0u);

    /* Address-taken slot in addr_taken_stays must remain a stack slot */
    const OcIrFn *at = find_ir_fn(&f.ir, "addr_taken_stays");
    OC_EXPECT(ctx, at != NULL);
    OC_EXPECT(ctx, count_ir_op(at, OC_IR_SLOT_ADDR) == 1u);

    free_ir_fixture(&f);
}

static void test_ir_const_fold_and_algebraic_simplify(OcTestCtx *ctx) {
    const char *code =
        "fn arithmetic(x: i32, u: u32) -> i32 {\n"
        "    let c = 2 + 3 * 4\n"
        "    let a = (x + 0) * 1\n"
        "    let b = a * 8\n"
        "    let z = x - x\n"
        "    let w = x ^ x\n"
        "    let q = u / 4\n"
        "    let r = u % 8\n"
        "    let dead = x * 123\n"
        "    let _ = dead\n"
        "    return c + b + z + w + (q as i32) + (r as i32)\n"
        "}\n";

    IrFixture f;
    OcIrOptStats stats = { 0 };
    OC_EXPECT(ctx, compile_to_ir(code, OC_OPT_O1, &stats, &f));
    OC_EXPECT(ctx, stats.constants_folded >= 2u);
    OC_EXPECT(ctx, stats.algebraic_simplified >= 5u);
    OC_EXPECT(ctx, stats.dead_insts_removed >= 1u);

    const OcIrFn *fn = find_ir_fn(&f.ir, "arithmetic");
    OC_EXPECT(ctx, fn != NULL);
    /* No MUL, DIV, or MOD should remain (x*8->shl, u/4->shr, u%8->and, dead x*123 removed!) */
    OC_EXPECT_EQ_U64(ctx, count_ir_op(fn, OC_IR_MUL), 0u);
    OC_EXPECT_EQ_U64(ctx, count_ir_op(fn, OC_IR_DIV), 0u);
    OC_EXPECT_EQ_U64(ctx, count_ir_op(fn, OC_IR_MOD), 0u);
    OC_EXPECT(ctx, count_ir_op(fn, OC_IR_SHL) >= 1u);
    OC_EXPECT(ctx, count_ir_op(fn, OC_IR_SHR) >= 1u);
    OC_EXPECT(ctx, count_ir_op(fn, OC_IR_BIT_AND) >= 1u);

    free_ir_fixture(&f);
}

static void test_ir_cfg_simplification_and_sccp(OcTestCtx *ctx) {
    const char *code =
        "fn fold_branch() -> i32 {\n"
        "    var x: i32 = 10\n"
        "    if x == 10 {\n"
        "        x = 42\n"
        "    } else {\n"
        "        x = 99\n"
        "    }\n"
        "    return x\n"
        "}\n"
        "fn sccp_loop_invariant(flag: bool) -> i32 {\n"
        "    var k: i32 = 7\n"
        "    if flag {\n"
        "        k = 7\n"
        "    }\n"
        "    return k + 3\n"
        "}\n";

    IrFixture f;
    OcIrOptStats stats = { 0 };
    OC_EXPECT(ctx, compile_to_ir(code, OC_OPT_O2, &stats, &f));

    const OcIrFn *fb = find_ir_fn(&f.ir, "fold_branch");
    OC_EXPECT(ctx, fb != NULL);
    /* Entire branch collapses to a single block returning constant 42! */
    OC_EXPECT_EQ_U64(ctx, count_live_blocks(fb), 1u);
    OC_EXPECT_EQ_U64(ctx, count_ir_op(fb, OC_IR_BR_COND), 0u);

    /* Verify sccp_loop_invariant folds k + 3 -> 10 across identical branch params! */
    const OcIrFn *sl = find_ir_fn(&f.ir, "sccp_loop_invariant");
    OC_EXPECT(ctx, sl != NULL);
    OC_EXPECT_EQ_U64(ctx, count_ir_op(sl, OC_IR_ADD), 0u);
    OC_EXPECT_EQ_U64(ctx, count_live_blocks(sl), 1u);

    free_ir_fixture(&f);
}

static void test_ir_value_range_bounds_check_elision(OcTestCtx *ctx) {
    const char *code =
        "fn loop_slice(nums: []i32) -> i32 {\n"
        "    var sum: i32 = 0\n"
        "    for i in 0..nums.len {\n"
        "        sum += nums[i]\n"
        "    }\n"
        "    return sum\n"
        "}\n"
        "fn bitmask_array(arr: [4]i32, raw: u32) -> i32 {\n"
        "    let idx: usize = (raw & 3) as usize\n"
        "    return arr[idx]\n"
        "}\n"
        "fn guarded_slice(nums: []i32, i: usize) -> i32 {\n"
        "    if i < nums.len {\n"
        "        return nums[i]\n"
        "    }\n"
        "    return 0\n"
        "}\n"
        "fn unguarded_slice(nums: []i32, i: usize) -> i32 {\n"
        "    return nums[i]\n"
        "}\n"
        "fn oob_loop(arr: [4]i32) -> i32 {\n"
        "    var sum: i32 = 0\n"
        "    for i in 0..10 {\n"
        "        sum += arr[i]\n"
        "    }\n"
        "    return sum\n"
        "}\n";

    /* At -O0, all 5 functions retain their runtime bounds_check */
    IrFixture f0;
    OC_EXPECT(ctx, compile_to_ir(code, OC_OPT_O0, NULL, &f0));
    OC_EXPECT_EQ_U64(ctx, count_ir_op(find_ir_fn(&f0.ir, "loop_slice"), OC_IR_BOUNDS_CHECK), 1u);
    OC_EXPECT_EQ_U64(ctx, count_ir_op(find_ir_fn(&f0.ir, "bitmask_array"), OC_IR_BOUNDS_CHECK), 1u);
    OC_EXPECT_EQ_U64(ctx, count_ir_op(find_ir_fn(&f0.ir, "guarded_slice"), OC_IR_BOUNDS_CHECK), 1u);
    OC_EXPECT_EQ_U64(ctx, count_ir_op(find_ir_fn(&f0.ir, "unguarded_slice"), OC_IR_BOUNDS_CHECK), 1u);
    OC_EXPECT_EQ_U64(ctx, count_ir_op(find_ir_fn(&f0.ir, "oob_loop"), OC_IR_BOUNDS_CHECK), 1u);
    free_ir_fixture(&f0);

    /* At -O2, the 3 statically safe accesses are elided, while the 2 unsafe ones are preserved! */
    IrFixture f2;
    OcIrOptStats stats = { 0 };
    OC_EXPECT(ctx, compile_to_ir(code, OC_OPT_O2, &stats, &f2));
    OC_EXPECT_EQ_U64(ctx, stats.bounds_checks_elided, 3u);
    OC_EXPECT_EQ_U64(ctx, count_ir_op(find_ir_fn(&f2.ir, "loop_slice"), OC_IR_BOUNDS_CHECK), 0u);
    OC_EXPECT_EQ_U64(ctx, count_ir_op(find_ir_fn(&f2.ir, "bitmask_array"), OC_IR_BOUNDS_CHECK), 0u);
    OC_EXPECT_EQ_U64(ctx, count_ir_op(find_ir_fn(&f2.ir, "guarded_slice"), OC_IR_BOUNDS_CHECK), 0u);
    OC_EXPECT_EQ_U64(ctx, count_ir_op(find_ir_fn(&f2.ir, "unguarded_slice"), OC_IR_BOUNDS_CHECK), 1u);
    OC_EXPECT_EQ_U64(ctx, count_ir_op(find_ir_fn(&f2.ir, "oob_loop"), OC_IR_BOUNDS_CHECK), 1u);
    free_ir_fixture(&f2);
}

static void test_ir_value_range_null_and_div_elision(OcTestCtx *ctx) {
    const char *code =
        "struct Node { value: i32 }\n"
        "fn safe_null_guard(p: ?*Node) -> i32 {\n"
        "    if p == null {\n"
        "        return 0\n"
        "    }\n"
        "    return p.value\n"
        "}\n"
        "fn safe_div_pos(a: i32, d: i32) -> i32 {\n"
        "    if d > 0 {\n"
        "        return a / d\n"
        "    }\n"
        "    return 0\n"
        "}\n"
        "fn safe_div_const(a: i32) -> i32 {\n"
        "    return a / 3\n"
        "}\n"
        "fn unchecked_div(a: i32, d: i32) -> i32 {\n"
        "    return a / d\n"
        "}\n";

    IrFixture f2;
    OcIrOptStats stats = { 0 };
    OC_EXPECT(ctx, compile_to_ir(code, OC_OPT_O2, &stats, &f2));

    OC_EXPECT_EQ_U64(ctx, count_ir_op(find_ir_fn(&f2.ir, "safe_null_guard"), OC_IR_NULL_CHECK), 0u);
    OC_EXPECT(ctx, stats.null_checks_elided >= 1u);

    OC_EXPECT_EQ_U64(ctx, count_ir_op(find_ir_fn(&f2.ir, "safe_div_pos"), OC_IR_DIV_ZERO_CHECK), 0u);
    OC_EXPECT_EQ_U64(ctx, count_ir_op(find_ir_fn(&f2.ir, "safe_div_const"), OC_IR_DIV_ZERO_CHECK), 0u);
    OC_EXPECT_EQ_U64(ctx, count_ir_op(find_ir_fn(&f2.ir, "unchecked_div"), OC_IR_DIV_ZERO_CHECK), 1u);
    OC_EXPECT(ctx, stats.div_checks_elided >= 2u);

    free_ir_fixture(&f2);
}

static void test_ir_errors_match_and_defer(OcTestCtx *ctx) {
    const char *code =
        "extern \"C\" fn puts(s: [*]u8) -> i32\n"
        "error IoError { NotFound }\n"
        "enum Token {\n"
        "    Eof\n"
        "    Int(i32)\n"
        "}\n"
        "fn cleanup() {}\n"
        "fn fail_or_ok(ok: bool) -> i32 ! IoError {\n"
        "    defer cleanup()\n"
        "    if not ok {\n"
        "        return IoError.NotFound\n"
        "    }\n"
        "    return 10\n"
        "}\n"
        "fn run(tok: Token, ok: bool) -> i32 {\n"
        "    let base = fail_or_ok(ok) catch |e| {\n"
        "        let _ = e\n"
        "        return -1\n"
        "    }\n"
        "    match tok {\n"
        "        Token.Eof => return base\n"
        "        Token.Int(n) => return base + n\n"
        "    }\n"
        "}\n";

    IrFixture f;
    OC_EXPECT(ctx, compile_to_ir(code, OC_OPT_O2, NULL, &f));
    OC_EXPECT_EQ_U64(ctx, f.diag.error_count, 0u);
    OC_EXPECT(ctx, find_ir_fn(&f.ir, "puts") != NULL);
    OC_EXPECT(ctx, find_ir_fn(&f.ir, "puts")->is_extern);
    OC_EXPECT(ctx, find_ir_fn(&f.ir, "run") != NULL);
    free_ir_fixture(&f);
}

void oc_register_ir_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "ir/spec_program_all_levels", test_ir_spec_program_all_levels);
    oc_run_test(ctx, "ir/verifier_rejects_malformed", test_ir_verifier_rejects_malformed);
    oc_run_test(ctx, "ir/mem2reg_ssa_promotion", test_ir_mem2reg_ssa_promotion);
    oc_run_test(ctx, "ir/const_fold_and_algebraic_simplify", test_ir_const_fold_and_algebraic_simplify);
    oc_run_test(ctx, "ir/cfg_simplification_and_sccp", test_ir_cfg_simplification_and_sccp);
    oc_run_test(ctx, "ir/value_range_bounds_check_elision", test_ir_value_range_bounds_check_elision);
    oc_run_test(ctx, "ir/value_range_null_and_div_elision", test_ir_value_range_null_and_div_elision);
    oc_run_test(ctx, "ir/errors_match_and_defer", test_ir_errors_match_and_defer);
}
