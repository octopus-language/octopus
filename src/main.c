#include "common/common.h"
#include "common/diag.h"
#include "common/fs.h"
#include "common/str.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    const char *input_path;
    const char *output_path;
    bool show_help;
    bool show_version;
} OcCliOptions;

static void print_usage(FILE *stream) {
    fprintf(stream,
            "Usage: oc [options] <source.oc>\n"
            "\n"
            "The Octopus Programming Language Compiler\n"
            "\n"
            "Options:\n"
            "  -o <path>     Write output binary to <path>\n"
            "  -h, --help    Show this help message\n"
            "  -V, --version Print compiler version\n");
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
    if (!oc_str_ends_with(path_view, OC_STR_LIT(".oc"))) {
        oc_diag_report(&diag, OC_DIAG_WARNING, NULL, oc_span_make(0, 0),
                       "input file '%s' does not have a '.oc' extension", opts.input_path);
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

    oc_diag_print_all(&diag, stderr);
    printf("oc: loaded '%s' (%" PRIu32 " bytes, %" PRIu32 " lines)\n",
           src.path, src.len, src.line_count);

    oc_source_free(&src);
    oc_diag_destroy(&diag);
    return 0;
}
