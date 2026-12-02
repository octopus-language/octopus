#include "common/diag.h"
#include "common/fs.h"
#include "common/str.h"
#include "frontend/lexer.h"
#include "test_harness.h"

typedef struct {
    OcTokenKind kind;
    const char *lexeme; /* NULL skips lexeme comparison */
} ExpectedTok;

static void check_tokens(OcTestCtx *ctx, const char *input,
                         const ExpectedTok *expected, size_t expected_count,
                         size_t expected_errors) {
    OcSourceFile src;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)oc_source_from_memory("test.oct", oc_str_from_cstr(input), &src),
                     (uint64_t)OC_FILE_OK);

    OcDiagEngine diag;
    oc_diag_init(&diag);

    OcLexer lexer;
    oc_lexer_init(&lexer, &src, &diag);

    OcTokenList list;
    oc_token_list_init(&list);
    OC_EXPECT(ctx, oc_lexer_tokenize_all(&lexer, &list));

    OC_EXPECT_EQ_U64(ctx, diag.error_count, expected_errors);
    OC_EXPECT_EQ_U64(ctx, list.count, expected_count);

    for (size_t i = 0; i < expected_count; i++) {
        OC_EXPECT_EQ_U64(ctx, (uint64_t)list.items[i].kind, (uint64_t)expected[i].kind);
        if (expected[i].lexeme != NULL) {
            OcStr lexeme = oc_token_lexeme(list.items[i], &src);
            OC_EXPECT(ctx, oc_str_eq_cstr(lexeme, expected[i].lexeme));
        }
    }

    oc_token_list_free(&list);
    oc_diag_destroy(&diag);
    oc_source_free(&src);
}

static void check_parallel_matches_serial(OcTestCtx *ctx, const char *input, uint32_t threads) {
    OcSourceFile src;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)oc_source_from_memory("par.oct", oc_str_from_cstr(input), &src),
                     (uint64_t)OC_FILE_OK);

    OcDiagEngine diag_serial;
    OcDiagEngine diag_par;
    oc_diag_init(&diag_serial);
    oc_diag_init(&diag_par);

    OcTokenList tok_serial;
    OcTokenList tok_par;
    oc_token_list_init(&tok_serial);
    oc_token_list_init(&tok_par);

    OcLexer lex;
    oc_lexer_init(&lex, &src, &diag_serial);
    OC_EXPECT(ctx, oc_lexer_tokenize_all(&lex, &tok_serial));
    OC_EXPECT(ctx, oc_lexer_tokenize_parallel(&src, &diag_par, &tok_par, threads));

    OC_EXPECT_EQ_U64(ctx, tok_par.count, tok_serial.count);
    for (size_t i = 0; i < tok_serial.count; i++) {
        OC_EXPECT_EQ_U64(ctx, (uint64_t)tok_par.items[i].kind, (uint64_t)tok_serial.items[i].kind);
        OC_EXPECT_EQ_U64(ctx, tok_par.items[i].span.start, tok_serial.items[i].span.start);
        OC_EXPECT_EQ_U64(ctx, tok_par.items[i].span.end, tok_serial.items[i].span.end);
    }

    OC_EXPECT_EQ_U64(ctx, diag_par.count, diag_serial.count);
    OC_EXPECT_EQ_U64(ctx, diag_par.error_count, diag_serial.error_count);
    for (size_t i = 0; i < diag_serial.count; i++) {
        OC_EXPECT_EQ_U64(ctx, diag_par.items[i].span.start, diag_serial.items[i].span.start);
        OC_EXPECT_EQ_U64(ctx, diag_par.items[i].span.end, diag_serial.items[i].span.end);
        OC_EXPECT_STR_EQ(ctx, diag_par.items[i].message, diag_serial.items[i].message);
    }

    oc_token_list_free(&tok_serial);
    oc_token_list_free(&tok_par);
    oc_diag_destroy(&diag_serial);
    oc_diag_destroy(&diag_par);
    oc_source_free(&src);
}

static void test_lexer_token_size(OcTestCtx *ctx) {
    /* Keep tokens compact (12 bytes) for CPU cache efficiency. */
    OC_EXPECT_EQ_U64(ctx, sizeof(OcToken), 12u);
}

static void test_lexer_keywords_and_idents(OcTestCtx *ctx) {
    const char *src =
        "fn let var const struct enum error type import pub extern "
        "if else match for in while loop break continue return defer errdefer "
        "true false null self mut as try catch orelse unsafe sizeof alignof "
        "and or not _ fn_1 letter i32 str";

    const ExpectedTok expected[] = {
        { OC_TOK_KW_FN, "fn" },
        { OC_TOK_KW_LET, "let" },
        { OC_TOK_KW_VAR, "var" },
        { OC_TOK_KW_CONST, "const" },
        { OC_TOK_KW_STRUCT, "struct" },
        { OC_TOK_KW_ENUM, "enum" },
        { OC_TOK_KW_ERROR, "error" },
        { OC_TOK_KW_TYPE, "type" },
        { OC_TOK_KW_IMPORT, "import" },
        { OC_TOK_KW_PUB, "pub" },
        { OC_TOK_KW_EXTERN, "extern" },
        { OC_TOK_KW_IF, "if" },
        { OC_TOK_KW_ELSE, "else" },
        { OC_TOK_KW_MATCH, "match" },
        { OC_TOK_KW_FOR, "for" },
        { OC_TOK_KW_IN, "in" },
        { OC_TOK_KW_WHILE, "while" },
        { OC_TOK_KW_LOOP, "loop" },
        { OC_TOK_KW_BREAK, "break" },
        { OC_TOK_KW_CONTINUE, "continue" },
        { OC_TOK_KW_RETURN, "return" },
        { OC_TOK_KW_DEFER, "defer" },
        { OC_TOK_KW_ERRDEFER, "errdefer" },
        { OC_TOK_KW_TRUE, "true" },
        { OC_TOK_KW_FALSE, "false" },
        { OC_TOK_KW_NULL, "null" },
        { OC_TOK_KW_SELF, "self" },
        { OC_TOK_KW_MUT, "mut" },
        { OC_TOK_KW_AS, "as" },
        { OC_TOK_KW_TRY, "try" },
        { OC_TOK_KW_CATCH, "catch" },
        { OC_TOK_KW_ORELSE, "orelse" },
        { OC_TOK_KW_UNSAFE, "unsafe" },
        { OC_TOK_KW_SIZEOF, "sizeof" },
        { OC_TOK_KW_ALIGNOF, "alignof" },
        { OC_TOK_KW_AND, "and" },
        { OC_TOK_KW_OR, "or" },
        { OC_TOK_KW_NOT, "not" },
        { OC_TOK_IDENT, "_" },
        { OC_TOK_IDENT, "fn_1" },
        { OC_TOK_IDENT, "letter" },
        { OC_TOK_IDENT, "i32" },
        { OC_TOK_IDENT, "str" },
        { OC_TOK_EOF, "" },
    };

    check_tokens(ctx, src, expected, OC_ARRAY_LEN(expected), 0u);
}

static void test_lexer_operators_and_punct(OcTestCtx *ctx) {
    const char *src =
        "( ) [ ] { } , : ; . .. ..= .* -> => ? @ "
        "+ += +% - -= -% * *= *% / /= % %= "
        "& && &= | || |= ^ ^= ~ ! != = == "
        "< <= << <<= > >= >> >>=";

    const ExpectedTok expected[] = {
        { OC_TOK_LPAREN, "(" },
        { OC_TOK_RPAREN, ")" },
        { OC_TOK_LBRACKET, "[" },
        { OC_TOK_RBRACKET, "]" },
        { OC_TOK_LBRACE, "{" },
        { OC_TOK_RBRACE, "}" },
        { OC_TOK_COMMA, "," },
        { OC_TOK_COLON, ":" },
        { OC_TOK_SEMI, ";" },
        { OC_TOK_DOT, "." },
        { OC_TOK_DOT_DOT, ".." },
        { OC_TOK_DOT_DOT_EQ, "..=" },
        { OC_TOK_DOT_STAR, ".*" },
        { OC_TOK_ARROW, "->" },
        { OC_TOK_FAT_ARROW, "=>" },
        { OC_TOK_QUESTION, "?" },
        { OC_TOK_AT, "@" },
        { OC_TOK_PLUS, "+" },
        { OC_TOK_PLUS_EQ, "+=" },
        { OC_TOK_PLUS_PERCENT, "+%" },
        { OC_TOK_MINUS, "-" },
        { OC_TOK_MINUS_EQ, "-=" },
        { OC_TOK_MINUS_PERCENT, "-%" },
        { OC_TOK_STAR, "*" },
        { OC_TOK_STAR_EQ, "*=" },
        { OC_TOK_STAR_PERCENT, "*%" },
        { OC_TOK_SLASH, "/" },
        { OC_TOK_SLASH_EQ, "/=" },
        { OC_TOK_PERCENT, "%" },
        { OC_TOK_PERCENT_EQ, "%=" },
        { OC_TOK_AMP, "&" },
        { OC_TOK_AMP_AMP, "&&" },
        { OC_TOK_AMP_EQ, "&=" },
        { OC_TOK_PIPE, "|" },
        { OC_TOK_PIPE_PIPE, "||" },
        { OC_TOK_PIPE_EQ, "|=" },
        { OC_TOK_CARET, "^" },
        { OC_TOK_CARET_EQ, "^=" },
        { OC_TOK_TILDE, "~" },
        { OC_TOK_BANG, "!" },
        { OC_TOK_BANG_EQ, "!=" },
        { OC_TOK_EQ, "=" },
        { OC_TOK_EQ_EQ, "==" },
        { OC_TOK_LT, "<" },
        { OC_TOK_LT_EQ, "<=" },
        { OC_TOK_LT_LT, "<<" },
        { OC_TOK_LT_LT_EQ, "<<=" },
        { OC_TOK_GT, ">" },
        { OC_TOK_GT_EQ, ">=" },
        { OC_TOK_GT_GT, ">>" },
        { OC_TOK_GT_GT_EQ, ">>=" },
        { OC_TOK_EOF, "" },
    };

    check_tokens(ctx, src, expected, OC_ARRAY_LEN(expected), 0u);
}

static void test_lexer_numbers_and_ranges(OcTestCtx *ctx) {
    const char *src =
        "0 42 1_000_000 0xDEAD_BEEF 0b1010_0101 0o755 "
        "3.14 1.0e-5 6.022_140e+23 2E10 "
        "0..10 0..=10 42.abs()";

    const ExpectedTok expected[] = {
        { OC_TOK_INT_LIT, "0" },
        { OC_TOK_INT_LIT, "42" },
        { OC_TOK_INT_LIT, "1_000_000" },
        { OC_TOK_INT_LIT, "0xDEAD_BEEF" },
        { OC_TOK_INT_LIT, "0b1010_0101" },
        { OC_TOK_INT_LIT, "0o755" },
        { OC_TOK_FLOAT_LIT, "3.14" },
        { OC_TOK_FLOAT_LIT, "1.0e-5" },
        { OC_TOK_FLOAT_LIT, "6.022_140e+23" },
        { OC_TOK_FLOAT_LIT, "2E10" },
        { OC_TOK_INT_LIT, "0" },
        { OC_TOK_DOT_DOT, ".." },
        { OC_TOK_INT_LIT, "10" },
        { OC_TOK_INT_LIT, "0" },
        { OC_TOK_DOT_DOT_EQ, "..=" },
        { OC_TOK_INT_LIT, "10" },
        { OC_TOK_INT_LIT, "42" },
        { OC_TOK_DOT, "." },
        { OC_TOK_IDENT, "abs" },
        { OC_TOK_LPAREN, "(" },
        { OC_TOK_RPAREN, ")" },
        { OC_TOK_EOF, "" },
    };

    check_tokens(ctx, src, expected, OC_ARRAY_LEN(expected), 0u);
}

static void test_lexer_strings_and_chars(OcTestCtx *ctx) {
    const char *src =
        "\"hello\\nworld\" \"hex\\x7F\\u{1F419}\" 'a' '\\n' '\\x41' '\\u{1F419}' '\xCF\x80'";

    const ExpectedTok expected[] = {
        { OC_TOK_STRING_LIT, "\"hello\\nworld\"" },
        { OC_TOK_STRING_LIT, "\"hex\\x7F\\u{1F419}\"" },
        { OC_TOK_CHAR_LIT, "'a'" },
        { OC_TOK_CHAR_LIT, "'\\n'" },
        { OC_TOK_CHAR_LIT, "'\\x41'" },
        { OC_TOK_CHAR_LIT, "'\\u{1F419}'" },
        { OC_TOK_CHAR_LIT, "'\xCF\x80'" },
        { OC_TOK_EOF, "" },
    };

    check_tokens(ctx, src, expected, OC_ARRAY_LEN(expected), 0u);
}

static void test_lexer_comments_and_bom(OcTestCtx *ctx) {
    const char *src =
        "\xEF\xBB\xBF"
        "// regular comment\n"
        "//// banner comment is not doc\n"
        "/// Adds two integers\n"
        "/* outer /* nested */ still outer */"
        "fn add";

    const ExpectedTok expected[] = {
        { OC_TOK_DOC_COMMENT, "/// Adds two integers" },
        { OC_TOK_NEWLINE, NULL },
        { OC_TOK_KW_FN, "fn" },
        { OC_TOK_IDENT, "add" },
        { OC_TOK_EOF, "" },
    };

    check_tokens(ctx, src, expected, OC_ARRAY_LEN(expected), 0u);
}

static void test_lexer_newlines_and_parens(OcTestCtx *ctx) {
    const char *src =
        "\n\n"
        "let a = foo(\n"
        "    1,\n"
        "    2\n"
        ")\n\n\n"
        "let b = [\n"
        "    3,\n"
        "    4\n"
        "]; let c = 5\r\n";

    const ExpectedTok expected[] = {
        { OC_TOK_KW_LET, "let" },
        { OC_TOK_IDENT, "a" },
        { OC_TOK_EQ, "=" },
        { OC_TOK_IDENT, "foo" },
        { OC_TOK_LPAREN, "(" },
        { OC_TOK_INT_LIT, "1" },
        { OC_TOK_COMMA, "," },
        { OC_TOK_INT_LIT, "2" },
        { OC_TOK_RPAREN, ")" },
        { OC_TOK_NEWLINE, NULL },
        { OC_TOK_KW_LET, "let" },
        { OC_TOK_IDENT, "b" },
        { OC_TOK_EQ, "=" },
        { OC_TOK_LBRACKET, "[" },
        { OC_TOK_INT_LIT, "3" },
        { OC_TOK_COMMA, "," },
        { OC_TOK_INT_LIT, "4" },
        { OC_TOK_RBRACKET, "]" },
        { OC_TOK_SEMI, ";" },
        { OC_TOK_KW_LET, "let" },
        { OC_TOK_IDENT, "c" },
        { OC_TOK_EQ, "=" },
        { OC_TOK_INT_LIT, "5" },
        { OC_TOK_NEWLINE, NULL },
        { OC_TOK_EOF, "" },
    };

    check_tokens(ctx, src, expected, OC_ARRAY_LEN(expected), 0u);
}

static void test_lexer_error_recovery(OcTestCtx *ctx) {
    const char *src =
        "let bad1 = 0b102\n"
        "let bad2 = 0x\n"
        "let bad3 = 123abc\n"
        "let bad4 = 1.0e\n"
        "let bad5 = \"unterminated\n"
        "let bad6 = ''\n"
        "let bad7 = 'ab'\n"
        "let bad8 = \"\\q\"\n"
        "let bad9 = \"\\u{D800}\"\n"
        "let ok = $ 42\n"
        "/* unclosed /* nested */";

    OcSourceFile file;
    OC_EXPECT_EQ_U64(ctx, (uint64_t)oc_source_from_memory("bad.oct", oc_str_from_cstr(src), &file),
                     (uint64_t)OC_FILE_OK);

    OcDiagEngine diag;
    oc_diag_init(&diag);

    OcLexer lexer;
    oc_lexer_init(&lexer, &file, &diag);

    OcTokenList list;
    oc_token_list_init(&list);
    OC_EXPECT(ctx, oc_lexer_tokenize_all(&lexer, &list));

    OC_EXPECT_EQ_U64(ctx, diag.error_count, 11u);

    bool found_ok = false;
    bool found_42 = false;
    for (size_t i = 0; i < list.count; i++) {
        OcStr lexeme = oc_token_lexeme(list.items[i], &file);
        if (list.items[i].kind == OC_TOK_IDENT && oc_str_eq_cstr(lexeme, "ok")) {
            found_ok = true;
        }
        if (list.items[i].kind == OC_TOK_INT_LIT && oc_str_eq_cstr(lexeme, "42")) {
            found_42 = true;
        }
    }
    OC_EXPECT(ctx, found_ok);
    OC_EXPECT(ctx, found_42);
    OC_EXPECT_EQ_U64(ctx, (uint64_t)list.items[list.count - 1u].kind, (uint64_t)OC_TOK_EOF);

    oc_token_list_free(&list);
    oc_diag_destroy(&diag);
    oc_source_free(&file);
}

static void test_lexer_golden_program(OcTestCtx *ctx) {
    const char *src =
        "@align(16)\n"
        "struct Vec2 {\n"
        "    x: f32\n"
        "    y: f32\n"
        "}\n"
        "\n"
        "fn find(nums: []i32, target: i32) -> ?usize {\n"
        "    for i in 0..nums.len {\n"
        "        if nums[i] == target and i < 100 {\n"
        "            return i\n"
        "        }\n"
        "    }\n"
        "    return null\n"
        "}\n";

    const ExpectedTok expected[] = {
        { OC_TOK_AT, "@" },
        { OC_TOK_IDENT, "align" },
        { OC_TOK_LPAREN, "(" },
        { OC_TOK_INT_LIT, "16" },
        { OC_TOK_RPAREN, ")" },
        { OC_TOK_NEWLINE, NULL },
        { OC_TOK_KW_STRUCT, "struct" },
        { OC_TOK_IDENT, "Vec2" },
        { OC_TOK_LBRACE, "{" },
        { OC_TOK_NEWLINE, NULL },
        { OC_TOK_IDENT, "x" },
        { OC_TOK_COLON, ":" },
        { OC_TOK_IDENT, "f32" },
        { OC_TOK_NEWLINE, NULL },
        { OC_TOK_IDENT, "y" },
        { OC_TOK_COLON, ":" },
        { OC_TOK_IDENT, "f32" },
        { OC_TOK_NEWLINE, NULL },
        { OC_TOK_RBRACE, "}" },
        { OC_TOK_NEWLINE, NULL },
        { OC_TOK_KW_FN, "fn" },
        { OC_TOK_IDENT, "find" },
        { OC_TOK_LPAREN, "(" },
        { OC_TOK_IDENT, "nums" },
        { OC_TOK_COLON, ":" },
        { OC_TOK_LBRACKET, "[" },
        { OC_TOK_RBRACKET, "]" },
        { OC_TOK_IDENT, "i32" },
        { OC_TOK_COMMA, "," },
        { OC_TOK_IDENT, "target" },
        { OC_TOK_COLON, ":" },
        { OC_TOK_IDENT, "i32" },
        { OC_TOK_RPAREN, ")" },
        { OC_TOK_ARROW, "->" },
        { OC_TOK_QUESTION, "?" },
        { OC_TOK_IDENT, "usize" },
        { OC_TOK_LBRACE, "{" },
        { OC_TOK_NEWLINE, NULL },
        { OC_TOK_KW_FOR, "for" },
        { OC_TOK_IDENT, "i" },
        { OC_TOK_KW_IN, "in" },
        { OC_TOK_INT_LIT, "0" },
        { OC_TOK_DOT_DOT, ".." },
        { OC_TOK_IDENT, "nums" },
        { OC_TOK_DOT, "." },
        { OC_TOK_IDENT, "len" },
        { OC_TOK_LBRACE, "{" },
        { OC_TOK_NEWLINE, NULL },
        { OC_TOK_KW_IF, "if" },
        { OC_TOK_IDENT, "nums" },
        { OC_TOK_LBRACKET, "[" },
        { OC_TOK_IDENT, "i" },
        { OC_TOK_RBRACKET, "]" },
        { OC_TOK_EQ_EQ, "==" },
        { OC_TOK_IDENT, "target" },
        { OC_TOK_KW_AND, "and" },
        { OC_TOK_IDENT, "i" },
        { OC_TOK_LT, "<" },
        { OC_TOK_INT_LIT, "100" },
        { OC_TOK_LBRACE, "{" },
        { OC_TOK_NEWLINE, NULL },
        { OC_TOK_KW_RETURN, "return" },
        { OC_TOK_IDENT, "i" },
        { OC_TOK_NEWLINE, NULL },
        { OC_TOK_RBRACE, "}" },
        { OC_TOK_NEWLINE, NULL },
        { OC_TOK_RBRACE, "}" },
        { OC_TOK_NEWLINE, NULL },
        { OC_TOK_KW_RETURN, "return" },
        { OC_TOK_KW_NULL, "null" },
        { OC_TOK_NEWLINE, NULL },
        { OC_TOK_RBRACE, "}" },
        { OC_TOK_NEWLINE, NULL },
        { OC_TOK_EOF, "" },
    };

    check_tokens(ctx, src, expected, OC_ARRAY_LEN(expected), 0u);
}

static void test_lexer_parallel_equivalence(OcTestCtx *ctx) {
    /* 1. Large repeated program exercising all chunks in parallel. */
    OcStrBuf big;
    oc_strbuf_init(&big);
    for (int i = 0; i < 400; i++) {
        oc_strbuf_push_fmt(&big,
            "/// Function %d\n"
            "fn compute_%d(a: i32, b: []i32) -> i32 {\n"
            "    var sum: i32 = 0x1A_2B +% %d\n"
            "    for idx in 0..b.len {\n"
            "        if b[idx] > 0 and idx < 100 {\n"
            "            sum += b[idx]\n"
            "        }\n"
            "    }\n"
            "    return sum\n"
            "}\n\n",
            i, i, i);
    }
    check_parallel_matches_serial(ctx, oc_strbuf_cstr(&big), 4u);
    oc_strbuf_free(&big);

    /* 2. Cross-chunk nested block comment + cross-chunk multi-line array literal. */
    const char *tricky =
        "let start = 1\n"
        "/* outer comment starts in chunk 0\n"
        "   /* nested comment\n"
        "      crossing multiple chunk splits\n"
        "   */\n"
        "   still inside outer comment\n"
        "   and more lines here...\n"
        "*/\n"
        "let arr = [\n"
        "    10,\n"
        "    20,\n"
        "    30,\n"
        "    40,\n"
        "    50,\n"
        "    60\n"
        "]\n"
        "let bad_tok = $ 99\n"
        "/* unclosed comment spanning to EOF\n"
        "   line A\n"
        "   line B\n";
    check_parallel_matches_serial(ctx, tricky, 6u);
}

void oc_register_lexer_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "lexer_token_size", test_lexer_token_size);
    oc_run_test(ctx, "lexer_keywords_and_idents", test_lexer_keywords_and_idents);
    oc_run_test(ctx, "lexer_operators_and_punct", test_lexer_operators_and_punct);
    oc_run_test(ctx, "lexer_numbers_and_ranges", test_lexer_numbers_and_ranges);
    oc_run_test(ctx, "lexer_strings_and_chars", test_lexer_strings_and_chars);
    oc_run_test(ctx, "lexer_comments_and_bom", test_lexer_comments_and_bom);
    oc_run_test(ctx, "lexer_newlines_and_parens", test_lexer_newlines_and_parens);
    oc_run_test(ctx, "lexer_error_recovery", test_lexer_error_recovery);
    oc_run_test(ctx, "lexer_golden_program", test_lexer_golden_program);
    oc_run_test(ctx, "lexer_parallel_equivalence", test_lexer_parallel_equivalence);
}
