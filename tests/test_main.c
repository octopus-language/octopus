#include "test_harness.h"

int main(void) {
    OcTestCtx ctx = { .total = 0, .failed = 0, .current_test = NULL, .current_failed = false };

    printf("Running Octopus compiler unit tests...\n");
    oc_register_common_tests(&ctx);
    oc_register_lexer_tests(&ctx);
    oc_register_parser_tests(&ctx);
    oc_register_sema_tests(&ctx);
    oc_register_ir_tests(&ctx);
    oc_register_backend_tests(&ctx);
    oc_register_module_tests(&ctx);
    oc_register_opt_tooling_tests(&ctx);

    printf("\nSummary: %d/%d passed\n", ctx.total - ctx.failed, ctx.total);
    return ctx.failed == 0 ? 0 : 1;
}
