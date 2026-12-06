#ifndef OC_TEST_HARNESS_H
#define OC_TEST_HARNESS_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    int total;
    int failed;
    const char *current_test;
    bool current_failed;
    const char *only;  /* run just this test (`--run <name>`), or NULL for all */
    bool list_only;    /* print test names (`--list`) instead of running */
} OcTestCtx;

static inline bool oc_expect_impl(OcTestCtx *ctx, bool cond, const char *expr,
                                  const char *file, int line) {
    if (cond) {
        return true;
    }
    fprintf(stderr, "  FAIL [%s] %s:%d: expected (%s)\n",
            ctx->current_test, file, line, expr);
    ctx->current_failed = true;
    return false;
}

static inline bool oc_expect_eq_u64_impl(OcTestCtx *ctx, uint64_t actual, uint64_t expected,
                                         const char *file, int line) {
    if (actual == expected) {
        return true;
    }
    fprintf(stderr, "  FAIL [%s] %s:%d: got %llu, expected %llu\n",
            ctx->current_test, file, line,
            (unsigned long long)actual, (unsigned long long)expected);
    ctx->current_failed = true;
    return false;
}

static inline bool oc_expect_str_eq_impl(OcTestCtx *ctx, const char *actual, const char *expected,
                                         const char *file, int line) {
    if (actual != NULL && expected != NULL && strcmp(actual, expected) == 0) {
        return true;
    }
    fprintf(stderr, "  FAIL [%s] %s:%d:\n    got:      \"%s\"\n    expected: \"%s\"\n",
            ctx->current_test, file, line,
            actual ? actual : "(null)", expected ? expected : "(null)");
    ctx->current_failed = true;
    return false;
}

#define OC_EXPECT(ctx, cond) do { if (!oc_expect_impl((ctx), (cond), #cond, __FILE__, __LINE__)) return; } while (0)
#define OC_EXPECT_EQ_U64(ctx, a, e) do { if (!oc_expect_eq_u64_impl((ctx), (uint64_t)(a), (uint64_t)(e), __FILE__, __LINE__)) return; } while (0)
#define OC_EXPECT_STR_EQ(ctx, a, e) do { if (!oc_expect_str_eq_impl((ctx), (a), (e), __FILE__, __LINE__)) return; } while (0)

typedef void (*OcTestFn)(OcTestCtx *ctx);

static inline void oc_run_test(OcTestCtx *ctx, const char *name, OcTestFn fn) {
    if (ctx->list_only) {
        printf("%s\n", name);
        return;
    }
    if (ctx->only != NULL && strcmp(ctx->only, name) != 0) return;
    ctx->total++;
    ctx->current_test = name;
    ctx->current_failed = false;
    fn(ctx);
    if (ctx->current_failed) {
        ctx->failed++;
    } else {
        printf("  PASS %s\n", name);
        fflush(stdout);
    }
}

void oc_register_common_tests(OcTestCtx *ctx);
void oc_register_systems_tests(OcTestCtx *ctx);
void oc_register_lexer_tests(OcTestCtx *ctx);
void oc_register_parser_tests(OcTestCtx *ctx);
void oc_register_sema_tests(OcTestCtx *ctx);
void oc_register_ir_tests(OcTestCtx *ctx);
void oc_register_backend_tests(OcTestCtx *ctx);
void oc_register_module_tests(OcTestCtx *ctx);
void oc_register_opt_tooling_tests(OcTestCtx *ctx);
void oc_register_generics_tests(OcTestCtx *ctx);
void oc_register_ownership_tests(OcTestCtx *ctx);
void oc_register_interface_tests(OcTestCtx *ctx);
void oc_register_std_tests(OcTestCtx *ctx);
void oc_register_fmt_tests(OcTestCtx *ctx);
void oc_register_selfhost_tests(OcTestCtx *ctx);

#endif /* OC_TEST_HARNESS_H */
