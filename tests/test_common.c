#include "common/arena.h"
#include "common/diag.h"
#include "common/fs.h"
#include "common/map.h"
#include "common/str.h"
#include "test_harness.h"

#include <stdint.h>

static void test_arena_basic_and_alignment(OcTestCtx *ctx) {
    OcArena arena;
    oc_arena_init(&arena, 128u);

    int32_t *a = OC_ARENA_NEW(&arena, int32_t);
    OC_EXPECT(ctx, a != NULL);
    OC_EXPECT(ctx, ((uintptr_t)a % _Alignof(int32_t)) == 0);
    *a = 42;

    void *aligned64 = oc_arena_alloc_aligned(&arena, 24u, 64u);
    OC_EXPECT(ctx, aligned64 != NULL);
    OC_EXPECT(ctx, ((uintptr_t)aligned64 % 64u) == 0);

    /* Oversized allocation larger than default block size */
    uint8_t *big = (uint8_t *)oc_arena_alloc_zero(&arena, 512u);
    OC_EXPECT(ctx, big != NULL);
    for (size_t i = 0; i < 512u; i++) {
        OC_EXPECT_EQ_U64(ctx, big[i], 0u);
    }
    OC_EXPECT_EQ_U64(ctx, (uint64_t)*a, 42u);

    char *copy = oc_arena_strdup_n(&arena, "octopus!", 7u);
    OC_EXPECT(ctx, copy != NULL);
    OC_EXPECT_STR_EQ(ctx, copy, "octopus");

    /* Reset should reuse existing blocks without leaking */
    size_t reserved_before = arena.total_reserved;
    oc_arena_reset(&arena);
    OC_EXPECT_EQ_U64(ctx, arena.total_allocated, 0u);
    void *reused = oc_arena_alloc(&arena, 32u);
    OC_EXPECT(ctx, reused != NULL);
    OC_EXPECT_EQ_U64(ctx, arena.total_reserved, reserved_before);

    oc_arena_destroy(&arena);
}

static void test_str_and_strbuf(OcTestCtx *ctx) {
    OcStr full = OC_STR_LIT("octopus.oct");
    OC_EXPECT(ctx, oc_str_starts_with(full, OC_STR_LIT("octo")));
    OC_EXPECT(ctx, oc_str_ends_with(full, OC_STR_LIT(".oct")));
    OC_EXPECT(ctx, !oc_str_ends_with(full, OC_STR_LIT(".rs")));

    OcStr slice = oc_str_slice(full, 0u, 7u);
    OC_EXPECT(ctx, oc_str_eq_cstr(slice, "octopus"));
    OC_EXPECT(ctx, oc_str_hash(slice) == oc_str_hash(OC_STR_LIT("octopus")));
    OC_EXPECT(ctx, oc_str_hash(slice) != oc_str_hash(OC_STR_LIT("squid")));

    OcStrBuf buf;
    oc_strbuf_init(&buf);
    OC_EXPECT(ctx, oc_strbuf_push_cstr(&buf, "hello"));
    OC_EXPECT(ctx, oc_strbuf_push_char(&buf, ' '));
    OC_EXPECT(ctx, oc_strbuf_push_str(&buf, slice));
    OC_EXPECT(ctx, oc_strbuf_push_fmt(&buf, " #%d", 8));
    OC_EXPECT_STR_EQ(ctx, oc_strbuf_cstr(&buf), "hello octopus #8");
    OC_EXPECT_EQ_U64(ctx, buf.len, 16u);

    oc_strbuf_clear(&buf);
    OC_EXPECT_EQ_U64(ctx, buf.len, 0u);
    OC_EXPECT_STR_EQ(ctx, oc_strbuf_cstr(&buf), "");

    oc_strbuf_free(&buf);
}

static void test_source_line_lookup(OcTestCtx *ctx) {
    OcStr text = OC_STR_LIT("fn main() {\r\n    let x = 10;\n    return x;\n}");
    OcSourceFile src;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)oc_source_from_memory("test.oct", text, &src), (uint64_t)OC_FILE_OK);
    OC_EXPECT_EQ_U64(ctx, src.line_count, 4u);

    /* Line 1, col 1 -> 'f' */
    OcLineCol lc1 = oc_source_line_col(&src, 0u);
    OC_EXPECT_EQ_U64(ctx, lc1.line, 1u);
    OC_EXPECT_EQ_U64(ctx, lc1.col, 1u);

    /* Line 2 starts right after "fn main() {\r\n" (13 bytes) */
    OcLineCol lc2 = oc_source_line_col(&src, 13u + 4u); /* 'l' in "let" */
    OC_EXPECT_EQ_U64(ctx, lc2.line, 2u);
    OC_EXPECT_EQ_U64(ctx, lc2.col, 5u);

    /* Verify \r\n stripping on line 1 */
    OcStr line1 = oc_source_line_text(&src, 1u);
    OC_EXPECT(ctx, oc_str_eq_cstr(line1, "fn main() {"));

    OcStr line2 = oc_source_line_text(&src, 2u);
    OC_EXPECT(ctx, oc_str_eq_cstr(line2, "    let x = 10;"));

    OcStr line4 = oc_source_line_text(&src, 4u);
    OC_EXPECT(ctx, oc_str_eq_cstr(line4, "}"));

    oc_source_free(&src);
}

static void test_diag_formatting(OcTestCtx *ctx) {
    OcStr text = OC_STR_LIT("fn main() {\n    let x = 10 + bad;\n}\n");
    OcSourceFile src;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)oc_source_from_memory("sample.oct", text, &src), (uint64_t)OC_FILE_OK);

    OcDiagEngine diag;
    oc_diag_init(&diag);

    /* Highlight "bad" on line 2 (offset 12 + 17 = 29, len 3) */
    uint32_t bad_offset = 12u + 17u;
    oc_diag_report(&diag, OC_DIAG_ERROR, &src, oc_span_make(bad_offset, bad_offset + 3u),
                   "undefined identifier '%s'", "bad");

    OC_EXPECT(ctx, oc_diag_has_errors(&diag));
    OC_EXPECT_EQ_U64(ctx, diag.count, 1u);
    OC_EXPECT_EQ_U64(ctx, diag.error_count, 1u);

    OcStrBuf rendered;
    oc_strbuf_init(&rendered);
    oc_diag_format_one(&diag.items[0], &rendered);

    const char *expected =
        "sample.oct:2:18: error: undefined identifier 'bad'\n"
        "  2 |     let x = 10 + bad;\n"
        "    |                  ^~~\n";
    OC_EXPECT_STR_EQ(ctx, oc_strbuf_cstr(&rendered), expected);

    oc_strbuf_free(&rendered);
    oc_diag_destroy(&diag);
    oc_source_free(&src);
}

static void test_ptrmap_basic_and_grow(OcTestCtx *ctx) {
    OcArena arena;
    oc_arena_init(&arena, 4096u);

    OcPtrMap map;
    oc_ptrmap_init(&map, &arena, 16u);
    OC_EXPECT(ctx, oc_ptrmap_get(&map, NULL) == NULL);

    int keys[200];
    int vals[200];
    for (int i = 0; i < 200; i++) {
        keys[i] = i;
        vals[i] = i * 10;
        oc_ptrmap_put(&map, &arena, &keys[i], &vals[i]);
    }
    OC_EXPECT_EQ_U64(ctx, map.count, 200u);
    OC_EXPECT(ctx, map.cap >= 256u);

    for (int i = 0; i < 200; i++) {
        const int *got = (const int *)oc_ptrmap_get(&map, &keys[i]);
        OC_EXPECT(ctx, got == &vals[i]);
    }

    /* Overwrite existing key */
    int updated = 999;
    oc_ptrmap_put(&map, &arena, &keys[42], &updated);
    OC_EXPECT_EQ_U64(ctx, map.count, 200u);
    OC_EXPECT(ctx, oc_ptrmap_get(&map, &keys[42]) == &updated);

    /* Missing key */
    int missing = 0;
    OC_EXPECT(ctx, oc_ptrmap_get(&map, &missing) == NULL);

    oc_arena_destroy(&arena);
}

void oc_register_common_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "arena_basic_and_alignment", test_arena_basic_and_alignment);
    oc_run_test(ctx, "str_and_strbuf", test_str_and_strbuf);
    oc_run_test(ctx, "source_line_lookup", test_source_line_lookup);
    oc_run_test(ctx, "diag_formatting", test_diag_formatting);
    oc_run_test(ctx, "ptrmap_basic_and_grow", test_ptrmap_basic_and_grow);
}
