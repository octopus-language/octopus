#include "backend/driver.h"
#include "backend/target.h"
#include "backend/x64_codegen.h"
#include "backend/x64_obj.h"
#include "common/common.h"
#include "common/diag.h"
#include "common/fs.h"
#include "common/str.h"
#include "frontend/ast.h"
#include "frontend/lexer.h"
#include "frontend/loader.h"
#include "frontend/parser.h"
#include "ir/ir.h"
#include "ir/ir_lower.h"
#include "ir/ir_opt.h"
#include "sema/sema.h"
#include "tools/fmt.h"
#include "tools/test_runner.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    const char *input_path;
    const char *output_path;
    const char *search_paths[32];
    size_t search_path_count;
    const char *link_libs[32];
    size_t link_lib_count;
    bool dump_tokens;
    bool dump_ast;
    bool dump_modules;
    bool dump_types;
    bool dump_ir;
    bool dump_asm;
    bool emit_asm;
    bool emit_obj;
    bool emit_debug_info;
    bool check_only;
    bool audit_unsafe;
    OcOptLevel opt_level;
    OcTargetKind target;
    bool show_help;
    bool show_version;
} OcCliOptions;

static void print_usage(FILE *stream) {
    fprintf(stream,
            "Usage: oc [options] <source.oct>\n"
            "       oc test [options] <source.oct>\n"
            "       oc fmt [--check | --stdout] <path>...\n"
            "\n"
            "The Octopus Programming Language Compiler\n"
            "\n"
            "Options:\n"
            "  -o <path>           Write output binary, object (-c), or assembly (-S) to <path>\n"
            "  -I <dir>            Add a module import search directory (repeatable)\n"
            "  -l <name>           Link the C library <name> (repeatable; also '@link(\"name\")')\n"
            "  -O0, -O1            Set optimization level (default: -O0)\n"
            "  -c                  Emit native object file (.obj / .o) without linking\n"
            "  -S                  Emit x86-64 assembly (.s) instead of linking a binary\n"
            "  -g                  Emit debug line information\n"
            "  --target <abi>      Target ABI: win64 or sysv (default: host)\n"
            "  --check             Type-check and verify IR without emitting a binary\n"
            "  --dump-tokens       Print the lexed token stream and exit\n"
            "  --dump-ast          Print the parsed AST and exit\n"
            "  --dump-modules      Print the loaded module graph and exit\n"
            "  --dump-types        Print the types and resolutions from type checking and exit\n"
            "  --dump-ir           Print the lowered/optimized SSA IR and exit\n"
            "  --dump-asm          Print generated x86-64 assembly and exit\n"
            "  --audit-unsafe      Report every unsafe block and extern FFI boundary\n"
            "  -h, --help          Show this help message\n"
            "  -V, --version       Print compiler version\n");
}

static bool parse_args(int argc, char **argv, OcCliOptions *opts, OcDiagEngine *diag) {
    memset(opts, 0, sizeof(*opts));
    opts->target = oc_target_host_default();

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
        if (strcmp(arg, "--dump-modules") == 0) {
            opts->dump_modules = true;
            continue;
        }
        if (strcmp(arg, "--dump-types") == 0) {
            opts->dump_types = true;
            continue;
        }
        if (strcmp(arg, "--dump-ir") == 0) {
            opts->dump_ir = true;
            continue;
        }
        if (strcmp(arg, "--dump-asm") == 0) {
            opts->dump_asm = true;
            continue;
        }
        if (strcmp(arg, "-S") == 0) {
            opts->emit_asm = true;
            continue;
        }
        if (strcmp(arg, "-c") == 0) {
            opts->emit_obj = true;
            continue;
        }
        if (strcmp(arg, "-g") == 0) {
            opts->emit_debug_info = true;
            continue;
        }
        if (strcmp(arg, "--check") == 0) {
            opts->check_only = true;
            continue;
        }
        if (strcmp(arg, "--audit-unsafe") == 0) {
            opts->audit_unsafe = true;
            continue;
        }
        if (strcmp(arg, "--target") == 0) {
            if (i + 1 >= argc) {
                oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                               "missing ABI name after '--target' (expected 'win64' or 'sysv')");
                return false;
            }
            if (!oc_target_parse(argv[++i], &opts->target)) {
                oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                               "unknown target ABI '%s' (expected 'win64' or 'sysv')", argv[i]);
                return false;
            }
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
        if (strncmp(arg, "-O", 2u) == 0) {
            oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                           "unsupported optimization level '%s' (available: -O0, -O1)", arg);
            return false;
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
        if (strcmp(arg, "-I") == 0) {
            if (i + 1 >= argc) {
                oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                               "missing directory path after '-I'");
                return false;
            }
            if (opts->search_path_count >= OC_ARRAY_LEN(opts->search_paths)) {
                oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                               "too many '-I' search directories (maximum 32)");
                return false;
            }
            opts->search_paths[opts->search_path_count++] = argv[++i];
            continue;
        }
        if (strncmp(arg, "-l", 2u) == 0) {
            const char *lib = arg[2] != '\0' ? arg + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (lib == NULL || !oc_link_lib_name_ok(lib)) {
                oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                               lib == NULL ? "missing library name after '-l'"
                                           : "invalid library name after '-l' (letters, digits, '_', '-', '.' and '+')");
                return false;
            }
            if (opts->link_lib_count >= OC_ARRAY_LEN(opts->link_libs)) {
                oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                               "too many '-l' libraries (maximum 32)");
                return false;
            }
            opts->link_libs[opts->link_lib_count++] = lib;
            continue;
        }
        if (strncmp(arg, "-I", 2u) == 0 && arg[2] != '\0') {
            if (opts->search_path_count >= OC_ARRAY_LEN(opts->search_paths)) {
                oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                               "too many '-I' search directories (maximum 32)");
                return false;
            }
            opts->search_paths[opts->search_path_count++] = arg + 2;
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
    if (argc >= 2 && strcmp(argv[1], "test") == 0) {
        return oc_cmd_test(argc - 2, argv + 2);
    }
    if (argc >= 2 && strcmp(argv[1], "fmt") == 0) {
        return oc_cmd_fmt(argc - 2, argv + 2);
    }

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

    if (opts.dump_tokens || opts.dump_ast) {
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
        oc_diag_print_all(&diag, stderr);
        oc_ast_dump_module(&mod, stdout);
        int exit_code = oc_diag_has_errors(&diag) ? 1 : 0;
        oc_module_destroy(&mod);
        oc_token_list_free(&tokens);
        oc_source_free(&src);
        oc_diag_destroy(&diag);
        return exit_code;
    }

    OcLoadOptions load_opts = {
        .search_paths = opts.search_paths,
        .search_path_count = opts.search_path_count
    };
    OcProgram prog;
    bool loaded = oc_program_load(opts.input_path, &load_opts, &diag, &prog);

    if (opts.dump_modules) {
        oc_diag_print_all(&diag, stderr);
        oc_program_dump(&prog, stdout);
        int exit_code = oc_diag_has_errors(&diag) ? 1 : 0;
        oc_program_destroy(&prog);
        oc_diag_destroy(&diag);
        return exit_code;
    }

    OcSemaResult sema;
    bool ran_sema = false;
    if (loaded && !oc_diag_has_errors(&diag)) {
        oc_sema_analyze_program(&prog, &diag, &sema);
        ran_sema = true;
    }

    OcIrModule ir;
    memset(&ir, 0, sizeof(ir));
    bool ran_ir = false;
    if (ran_sema && !oc_diag_has_errors(&diag) && !opts.dump_types) {
        if (oc_ir_lower_program(&prog, &sema, &diag, &ir)) {
            oc_ir_optimize_module(&ir, opts.opt_level, NULL, &diag);
        }
        ran_ir = true;
    }

    if (opts.dump_types) {
        oc_diag_print_all(&diag, stderr);
        if (ran_sema) {
            OcStrBuf types_buf;
            oc_strbuf_init(&types_buf);
            oc_sema_dump_types(&prog, &sema, &types_buf);
            fwrite(oc_strbuf_cstr(&types_buf), 1u, types_buf.len, stdout);
            oc_strbuf_free(&types_buf);
        }
    } else if (opts.audit_unsafe && ran_sema) {
        oc_diag_print_all(&diag, stderr);
        oc_sema_print_unsafe_audit(&sema, stdout);
    } else if (opts.dump_ir && ran_ir && !oc_diag_has_errors(&diag)) {
        oc_diag_print_all(&diag, stderr);
        oc_ir_dump_module(&ir, stdout);
    } else if (opts.check_only) {
        oc_diag_print_all(&diag, stderr);
        if (!oc_diag_has_errors(&diag)) {
            printf("oc: checked '%s' (%zu module%s, %zu functions, -O%d)\n",
                   opts.input_path, prog.module_count,
                   prog.module_count == 1u ? "" : "s",
                   ran_ir ? ir.fn_count : 0u, (int)opts.opt_level);
        }
    } else if (ran_ir && !oc_diag_has_errors(&diag)) {
        OcMachModule mach;
        OcCodegenOptions cg_opts = {
            .emit_debug_info = opts.emit_debug_info,
            .disable_peephole = false
        };
        oc_x64_codegen_module(&ir, opts.target, &cg_opts, &mach, NULL, &diag);

        if (opts.dump_asm) {
            OcStrBuf asm_buf;
            oc_strbuf_init(&asm_buf);
            oc_x64_mach_format(&mach, &asm_buf);
            oc_diag_print_all(&diag, stderr);
            fwrite(oc_strbuf_cstr(&asm_buf), 1u, asm_buf.len, stdout);
            oc_strbuf_free(&asm_buf);
        } else if (opts.emit_asm) {
            OcStrBuf asm_buf, out_path_buf;
            oc_strbuf_init(&asm_buf);
            oc_strbuf_init(&out_path_buf);
            oc_x64_mach_format(&mach, &asm_buf);
            const char *out_path = opts.output_path;
            if (out_path == NULL) {
                OcStr p = oc_str_from_cstr(opts.input_path);
                if (oc_str_ends_with(p, OC_STR_LIT(".oct"))) {
                    p = oc_str_slice(p, 0u, p.len - 4u);
                }
                oc_strbuf_push_str(&out_path_buf, p);
                oc_strbuf_push_cstr(&out_path_buf, ".s");
                out_path = oc_strbuf_cstr(&out_path_buf);
            }
            oc_write_text_file(out_path, oc_strbuf_as_str(&asm_buf), &diag);
            oc_diag_print_all(&diag, stderr);
            oc_strbuf_free(&out_path_buf);
            oc_strbuf_free(&asm_buf);
        } else if (opts.emit_obj) {
            OcStrBuf out_path_buf;
            oc_strbuf_init(&out_path_buf);
            const char *out_path = opts.output_path;
            if (out_path == NULL) {
                OcStr p = oc_str_from_cstr(opts.input_path);
                if (oc_str_ends_with(p, OC_STR_LIT(".oct"))) {
                    p = oc_str_slice(p, 0u, p.len - 4u);
                }
                oc_strbuf_push_str(&out_path_buf, p);
                oc_strbuf_push_cstr(&out_path_buf, opts.target == OC_TARGET_WIN64 ? ".obj" : ".o");
                out_path = oc_strbuf_cstr(&out_path_buf);
            }
            oc_x64_emit_object(&mach, opts.target, out_path, &diag);
            oc_diag_print_all(&diag, stderr);
            oc_strbuf_free(&out_path_buf);
        } else if (!oc_ir_module_has_main(&ir)) {
            oc_diag_report(&diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                           "no 'main' function in '%s': a program needs 'fn main()' or 'fn main() -> i32' "
                           "(use -c to emit an object file without one)", opts.input_path);
            oc_diag_print_all(&diag, stderr);
        } else {
            OcStrBuf out_path_buf;
            oc_strbuf_init(&out_path_buf);
            const char *out_path = opts.output_path;
            if (out_path == NULL) {
                oc_backend_default_output_path(opts.input_path, opts.target, &out_path_buf);
                out_path = oc_strbuf_cstr(&out_path_buf);
            }
            /* `-l` libraries, then the program's `@link` ones */
            const char *libs[96];
            size_t lib_count = 0;
            for (size_t i = 0; i < opts.link_lib_count && lib_count < OC_ARRAY_LEN(libs); i++) {
                libs[lib_count++] = opts.link_libs[i];
            }
            for (size_t i = 0; i < ir.link_lib_count && lib_count < OC_ARRAY_LEN(libs); i++) {
                libs[lib_count++] = ir.link_libs[i];
            }
            OcLinkOptions link = { .libs = libs, .lib_count = lib_count };
            oc_backend_emit_and_link_ex(&mach, opts.target, out_path, false, &link, &diag);
            oc_diag_print_all(&diag, stderr);
            oc_strbuf_free(&out_path_buf);
        }

        oc_mach_module_destroy(&mach);
    } else {
        oc_diag_print_all(&diag, stderr);
    }

    int exit_code = oc_diag_has_errors(&diag) ? 1 : 0;

    if (ran_ir) {
        oc_ir_module_destroy(&ir);
    }
    if (ran_sema) {
        oc_sema_result_destroy(&sema);
    }
    oc_program_destroy(&prog);
    oc_diag_destroy(&diag);
    return exit_code;
}
