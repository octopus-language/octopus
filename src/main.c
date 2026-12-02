#include "common/common.h"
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

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    const char *input_path;
    const char *output_path;
    bool dump_tokens;
    bool dump_ast;
    bool dump_ir;
    bool audit_unsafe;
    OcOptLevel opt_level;
    bool show_help;
    bool show_version;
} OcCliOptions;

static void print_usage(FILE *stream) {
    fprintf(stream,
            "Usage: oc [options] <source.oct>\n"
            "\n"
            "The Octopus Programming Language Compiler\n"
            "\n"
            "Options:\n"
            "  -o <path>       Write output binary to <path>\n"
            "  -O0, -O1, -O2   Set optimization level (default: -O0)\n"
            "  --dump-tokens   Print the lexed token stream and exit\n"
            "  --dump-ast      Print the parsed AST and exit\n"
            "  --dump-ir       Print the lowered/optimized SSA IR and exit\n"
            "  --audit-unsafe  Report every unsafe block and extern FFI boundary\n"
            "  -h, --help      Show this help message\n"
            "  -V, --version   Print compiler version\n");
}

static bool parse_args(int argc, char **argv, OcCliOptions *opts, OcDiagEngine *diag) {
    memset(opts, 0, sizeof(*opts));

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            opts->show_help = true;
            return true;
        }
        if (strcmp(arg, "-V") == 0 || strcmp(arg, "--version") == 0) {
            opts->show_version = true;
            return true;
        }
        if (strcmp(arg, "--dump-tokens") == 0) {
            opts->dump_tokens = true;
            continue;
        }
        if (strcmp(arg, "--dump-ast") == 0) {
            opts->dump_ast = true;
            continue;
        }
        if (strcmp(arg, "--dump-ir") == 0) {
            opts->dump_ir = true;
            continue;
        }
        if (strcmp(arg, "--audit-unsafe") == 0) {
            opts->audit_unsafe = true;
            continue;
        }
        if (strcmp(arg, "-O0") == 0) {
            opts->opt_level = OC_OPT_O0;
            continue;
        }
        if (strcmp(arg, "-O1") == 0) {
            opts->opt_level = OC_OPT_O1;
            continue;
        }
        if (strcmp(arg, "-O2") == 0) {
            opts->opt_level = OC_OPT_O2;
            continue;
        }
        if (strcmp(arg, "-o") == 0) {
            if (i + 1 >= argc) {
                oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                               "missing output path after '-o'");
                return false;
            }
            opts->output_path = argv[++i];
            continue;
        }
        if (arg[0] == '-') {
            oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                           "unknown option '%s'", arg);
            return false;
        }
        if (opts->input_path != NULL) {
            oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                           "multiple input files are not supported yet (got '%s')", arg);
            return false;
        }
        opts->input_path = arg;
    }

    return true;
}

int main(int argc, char **argv) {
    OcDiagEngine diag;
    oc_diag_init(&diag);

    OcCliOptions opts;
    if (!parse_args(argc, argv, &opts, &diag)) {
        oc_diag_print_all(&diag, stderr);
        oc_diag_destroy(&diag);
        return 1;
    }

    if (opts.show_help) {
        print_usage(stdout);
        oc_diag_destroy(&diag);
        return 0;
    }

    if (opts.show_version) {
        printf("octopus %s\n", OC_VERSION_STRING);
        oc_diag_destroy(&diag);
        return 0;
    }

    if (opts.input_path == NULL) {
        print_usage(stderr);
        oc_diag_destroy(&diag);
        return 1;
    }

    OcStr path_view = oc_str_from_cstr(opts.input_path);
    if (!oc_str_ends_with(path_view, OC_STR_LIT(".oct"))) {
        oc_diag_report(&diag, OC_DIAG_WARNING, NULL, oc_span_make(0, 0),
                       "input file '%s' does not have a '.oct' extension", opts.input_path);
    }

    OcSourceFile src;
    OcFileError err = oc_source_load(opts.input_path, &src);
    if (err != OC_FILE_OK) {
        oc_diag_report(&diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                       "could not open '%s': %s", opts.input_path, oc_file_error_str(err));
        oc_diag_print_all(&diag, stderr);
        oc_diag_destroy(&diag);
        return 1;
    }

    OcTokenList tokens;
    oc_token_list_init(&tokens);
    if (!oc_lexer_tokenize_parallel(&src, &diag, &tokens, 0u)) {
        oc_diag_report(&diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                       "out of memory while tokenizing '%s'", src.path);
        oc_diag_print_all(&diag, stderr);
        oc_token_list_free(&tokens);
        oc_source_free(&src);
        oc_diag_destroy(&diag);
        return 1;
    }

    if (opts.dump_tokens) {
        oc_diag_print_all(&diag, stderr);
        for (size_t i = 0; i < tokens.count; i++) {
            oc_token_dump(&tokens.items[i], &src, stdout);
        }
        int code = oc_diag_has_errors(&diag) ? 1 : 0;
        oc_token_list_free(&tokens);
        oc_source_free(&src);
        oc_diag_destroy(&diag);
        return code;
    }

    OcModule mod;
    oc_parse_module(&src, &tokens, &diag, &mod);

    if (opts.dump_ast) {
        oc_diag_print_all(&diag, stderr);
        oc_ast_dump_module(&mod, stdout);
        int exit_code = oc_diag_has_errors(&diag) ? 1 : 0;
        oc_module_destroy(&mod);
        oc_token_list_free(&tokens);
        oc_source_free(&src);
        oc_diag_destroy(&diag);
        return exit_code;
    }

    OcSemaResult sema;
    bool ran_sema = false;
    if (!oc_diag_has_errors(&diag)) {
        oc_sema_analyze(&mod, &diag, &sema);
        ran_sema = true;
    }

    OcIrModule ir;
    bool ran_ir = false;
    if (ran_sema && !oc_diag_has_errors(&diag)) {
        if (oc_ir_lower_module(&mod, &sema, &diag, &ir)) {
            oc_ir_optimize_module(&ir, opts.opt_level, NULL, &diag);
        }
        ran_ir = true;
    }

    oc_diag_print_all(&diag, stderr);

    if (opts.audit_unsafe && ran_sema) {
        oc_sema_print_unsafe_audit(&sema, stdout);
    } else if (opts.dump_ir && ran_ir && !oc_diag_has_errors(&diag)) {
        oc_ir_dump_module(&ir, stdout);
    } else if (!oc_diag_has_errors(&diag)) {
        printf("oc: compiled '%s' to IR (%zu functions, %zu items, -O%d)\n",
               src.path, ran_ir ? ir.fn_count : 0u, mod.item_count, (int)opts.opt_level);
    }

    int exit_code = oc_diag_has_errors(&diag) ? 1 : 0;

    if (ran_ir) {
        oc_ir_module_destroy(&ir);
    }
    if (ran_sema) {
        oc_sema_result_destroy(&sema);
    }
    oc_module_destroy(&mod);
    oc_token_list_free(&tokens);
    oc_source_free(&src);
    oc_diag_destroy(&diag);
    return exit_code;
}
