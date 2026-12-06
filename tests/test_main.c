#include "corpus.h"
#include "test_harness.h"

/* Usage: oc_tests              run every test
 *        oc_tests --list       print the test names, one per line (CTest discovery)
 *        oc_tests --run NAME   run one test */
int main(int argc, char **argv) {
    OcTestCtx ctx = { .total = 0, .failed = 0, .current_test = NULL, .current_failed = false,
                      .only = NULL, .list_only = false };
    if (argc == 2 && strcmp(argv[1], "--list") == 0) {
        ctx.list_only = true;
    } else if (argc == 3 && strcmp(argv[1], "--run") == 0) {
        ctx.only = argv[2];
    } else if (argc != 1) {
        fprintf(stderr, "usage: oc_tests [--list | --run <name>]\n");
        return 2;
    }

    if (!ctx.list_only) {
        oc_corpus_init(&ctx);
        printf("Running Octopus compiler unit tests...\n");
    }
    oc_register_common_tests(&ctx);
    oc_register_lexer_tests(&ctx);
    oc_register_parser_tests(&ctx);
    oc_register_sema_tests(&ctx);
    oc_register_ir_tests(&ctx);
    oc_register_backend_tests(&ctx);
    oc_register_module_tests(&ctx);
    oc_register_opt_tooling_tests(&ctx);
    oc_register_generics_tests(&ctx);
    oc_register_ownership_tests(&ctx);
    oc_register_interface_tests(&ctx);
    oc_register_systems_tests(&ctx);
    oc_register_std_tests(&ctx);
    oc_register_fmt_tests(&ctx);
    oc_register_selfhost_tests(&ctx);

    if (ctx.list_only) return 0;
    if (ctx.only != NULL && ctx.total == 0) {
        fprintf(stderr, "no test named '%s' (see --list)\n", ctx.only);
        return 2;
    }
    printf("\nSummary: %d/%d passed\n", ctx.total - ctx.failed, ctx.total);
    return ctx.failed == 0 ? 0 : 1;
}
