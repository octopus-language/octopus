#include "tools/test_runner.h"

#include "backend/driver.h"
#include "backend/target.h"
#include "backend/x64_codegen.h"
#include "common/diag.h"
#include "common/str.h"
#include "frontend/loader.h"
#include "ir/ir.h"
#include "ir/ir_lower.h"
#include "ir/ir_opt.h"
#include "sema/sema.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <sys/wait.h>
#endif

#define OC_TEST_PANIC_EXIT_CODE 101

static bool item_is_test_fn(const OcItem *item) {
    if (item == NULL || item->kind != OC_ITEM_FN || item->as.fn_decl.body == NULL) return false;
    if (item->as.fn_decl.param_count != 0u) return false;
    for (size_t i = 0; i < item->attr_count; i++) {
        if (oc_str_eq_cstr(item->attrs[i].name.name, "test")) return true;
    }
    return oc_str_starts_with(item->as.fn_decl.name.name, OC_STR_LIT("test_"));
}

/* `-k <filter>`: run only the tests whose name contains `filter` */
static bool name_matches_filter(OcStr name, const char *filter) {
    if (filter == NULL || filter[0] == '\0') return true;
    size_t fl = strlen(filter);
    if (fl > name.len) return false;
    for (size_t i = 0; i + fl <= name.len; i++) {
        if (memcmp(name.data + i, filter, fl) == 0) return true;
    }
    return false;
}

static void collect_test_fns(const OcIrModule *ir, const OcModule *root_ast, const char *filter,
                             const OcIrFn ***out_fns, size_t *out_count) {
    const OcIrFn **fns = NULL;
    size_t count = 0;
    size_t cap = 0;
    for (size_t i = 0; i < root_ast->item_count; i++) {
        const OcItem *item = root_ast->items[i];
        if (!item_is_test_fn(item)) continue;
        if (!name_matches_filter(item->as.fn_decl.name.name, filter)) continue;
        for (size_t f = 0; f < ir->fn_count; f++) {
            if (!ir->fns[f]->is_extern && oc_str_eq(ir->fns[f]->name, item->as.fn_decl.name.name)) {
                if (count >= cap) {
                    size_t nc = cap == 0 ? 8u : cap * 2u;
                    fns = (const OcIrFn **)realloc(fns, nc * sizeof(const OcIrFn *));
                    OC_ASSERT(fns != NULL);
                    cap = nc;
                }
                fns[count++] = ir->fns[f];
                break;
            }
        }
    }
    *out_fns = fns;
    *out_count = count;
}

/* Synthesizes `main(argc: i32, argv: [*][*]u8) -> i32` which dispatches to a single test
 * selected by `argv[1]` (0-based decimal index). Returns 0 on pass, 1 on failure, 2 on bad
 * index. Panicking tests exit with 101 via `__oc_panic` without affecting sibling tests. */
static void synthesize_test_main(OcIrModule *ir, const OcIrFn *const *tests, size_t test_count) {
    const OcTypeTable *tt = ir->types;

    /* Rename any existing user `main` so our test harness owns `main` */
    for (size_t i = 0; i < ir->fn_count; i++) {
        if (!ir->fns[i]->is_extern && oc_str_eq_cstr(ir->fns[i]->name, "main")) {
            ir->fns[i]->name = OC_STR_LIT("__oc_user_main");
        }
    }

    const OcType *ptr_u8 = oc_type_many_ptr((OcTypeTable *)tt, tt->ty_u8, false);
    const OcType *argv_ty = oc_type_many_ptr((OcTypeTable *)tt, (OcType *)ptr_u8, false);
    const OcType *main_params[2] = { tt->ty_i32, argv_ty };
    OcIrFn *main_fn = oc_ir_fn_new(ir, OC_STR_LIT("main"), main_params, 2u, tt->ty_i32, false, OC_STR_LIT(""));

    OcBlockId entry = oc_ir_block_new(main_fn, OC_STR_LIT("entry"));
    OcValId argc_v = oc_ir_block_add_param(main_fn, entry, tt->ty_i32);
    OcValId argv_v = oc_ir_block_add_param(main_fn, entry, argv_ty);

    OcBlockId pass_bb = oc_ir_block_new(main_fn, OC_STR_LIT("t.pass"));
    OcBlockId fail_bb = oc_ir_block_new(main_fn, OC_STR_LIT("t.fail"));
    OcBlockId bad_bb = oc_ir_block_new(main_fn, OC_STR_LIT("t.bad"));
    oc_ir_emit_ret(main_fn, pass_bb, oc_ir_emit_const_int(main_fn, pass_bb, tt->ty_i32, 0u));
    oc_ir_emit_ret(main_fn, fail_bb, oc_ir_emit_const_int(main_fn, fail_bb, tt->ty_i32, 1u));
    oc_ir_emit_ret(main_fn, bad_bb, oc_ir_emit_const_int(main_fn, bad_bb, tt->ty_i32, 2u));

    if (test_count == 0u) {
        oc_ir_emit_br(main_fn, entry, pass_bb, NULL, 0u);
        oc_ir_fn_reindex_defs(main_fn);
        return;
    }

    OcBlockId parse_init = oc_ir_block_new(main_fn, OC_STR_LIT("parse.init"));
    OcBlockId parse_hdr = oc_ir_block_new(main_fn, OC_STR_LIT("parse.hdr"));
    OcBlockId parse_body = oc_ir_block_new(main_fn, OC_STR_LIT("parse.body"));
    OcBlockId dispatch_bb = oc_ir_block_new(main_fn, OC_STR_LIT("dispatch"));

    OcValId two = oc_ir_emit_const_int(main_fn, entry, tt->ty_i32, 2u);
    OcValId has_arg = oc_ir_emit_binary(main_fn, entry, OC_IR_CMP_GE, tt->ty_bool, argc_v, two);
    oc_ir_emit_br_cond(main_fn, entry, has_arg, parse_init, NULL, 0u, bad_bb, NULL, 0u);

    /* Parse non-negative decimal integer from argv[1] */
    OcSlotId idx_slot = oc_ir_slot_new(main_fn, OC_STR_LIT("idx"), tt->ty_i32);
    OcSlotId ptr_slot = oc_ir_slot_new(main_fn, OC_STR_LIT("argp"), ptr_u8);
    oc_ir_emit_slot_store(main_fn, parse_init, idx_slot,
                          oc_ir_emit_const_int(main_fn, parse_init, tt->ty_i32, 0u));
    OcValId one_u = oc_ir_emit_const_int(main_fn, parse_init, tt->ty_usize, 1u);
    OcValId argv1_addr = oc_ir_emit_binary(main_fn, parse_init, OC_IR_INDEX_ADDR, argv_ty, argv_v, one_u);
    OcValId argv1 = oc_ir_emit_unary(main_fn, parse_init, OC_IR_LOAD, ptr_u8, argv1_addr);
    oc_ir_emit_slot_store(main_fn, parse_init, ptr_slot, argv1);
    oc_ir_emit_br(main_fn, parse_init, parse_hdr, NULL, 0u);

    OcValId cur_p = oc_ir_emit_slot_load(main_fn, parse_hdr, ptr_u8, ptr_slot);
    OcValId ch = oc_ir_emit_unary(main_fn, parse_hdr, OC_IR_LOAD, tt->ty_u8, cur_p);
    OcValId nul = oc_ir_emit_const_int(main_fn, parse_hdr, tt->ty_u8, 0u);
    OcValId done = oc_ir_emit_binary(main_fn, parse_hdr, OC_IR_CMP_EQ, tt->ty_bool, ch, nul);
    oc_ir_emit_br_cond(main_fn, parse_hdr, done, dispatch_bb, NULL, 0u, parse_body, NULL, 0u);

    OcValId cur_idx = oc_ir_emit_slot_load(main_fn, parse_body, tt->ty_i32, idx_slot);
    OcValId ch32 = oc_ir_emit_unary(main_fn, parse_body, OC_IR_CAST, tt->ty_i32, ch);
    OcValId zero_ch = oc_ir_emit_const_int(main_fn, parse_body, tt->ty_i32, (uint64_t)'0');
    OcValId digit = oc_ir_emit_binary(main_fn, parse_body, OC_IR_WRAP_SUB, tt->ty_i32, ch32, zero_ch);
    OcValId ten = oc_ir_emit_const_int(main_fn, parse_body, tt->ty_i32, 10u);
    OcValId scaled = oc_ir_emit_binary(main_fn, parse_body, OC_IR_WRAP_MUL, tt->ty_i32, cur_idx, ten);
    OcValId next_idx = oc_ir_emit_binary(main_fn, parse_body, OC_IR_WRAP_ADD, tt->ty_i32, scaled, digit);
    oc_ir_emit_slot_store(main_fn, parse_body, idx_slot, next_idx);
    OcValId step_u = oc_ir_emit_const_int(main_fn, parse_body, tt->ty_usize, 1u);
    OcValId next_p = oc_ir_emit_binary(main_fn, parse_body, OC_IR_INDEX_ADDR, ptr_u8, cur_p, step_u);
    oc_ir_emit_slot_store(main_fn, parse_body, ptr_slot, next_p);
    oc_ir_emit_br(main_fn, parse_body, parse_hdr, NULL, 0u);

    /* Dispatch to the requested test index */
    OcValId target_idx = oc_ir_emit_slot_load(main_fn, dispatch_bb, tt->ty_i32, idx_slot);
    OcBlockId cur_bb = dispatch_bb;
    for (size_t i = 0; i < test_count; i++) {
        const OcIrFn *tfn = tests[i];
        OcBlockId run_bb = oc_ir_block_new(main_fn, OC_STR_LIT("t.run"));
        OcBlockId next_bb = (i + 1u < test_count) ? oc_ir_block_new(main_fn, OC_STR_LIT("t.next")) : bad_bb;

        OcValId kv = oc_ir_emit_const_int(main_fn, cur_bb, tt->ty_i32, (uint64_t)i);
        OcValId is_match = oc_ir_emit_binary(main_fn, cur_bb, OC_IR_CMP_EQ, tt->ty_bool, target_idx, kv);
        oc_ir_emit_br_cond(main_fn, cur_bb, is_match, run_bb, NULL, 0u, next_bb, NULL, 0u);

        OcValId rv = OC_VAL_INVALID;
        {
            OcIrInst call;
            memset(&call, 0, sizeof(call));
            call.op = OC_IR_CALL;
            call.type = tfn->ret_type;
            call.result = (tfn->ret_type->kind == OC_TY_VOID)
                ? OC_VAL_INVALID
                : oc_ir_val_new(main_fn, tfn->ret_type, OC_VAL_INST, run_bb, 0u);
            call.op0 = OC_VAL_INVALID;
            call.op1 = OC_VAL_INVALID;
            call.slot = OC_SLOT_INVALID;
            call.str_val = tfn->name;
            oc_ir_branch_init(&call.br_true, OC_BLOCK_INVALID);
            oc_ir_branch_init(&call.br_false, OC_BLOCK_INVALID);
            oc_ir_block_append(main_fn, run_bb, call);
            rv = call.result;
        }

        OcValId passed = OC_VAL_INVALID;
        if (tfn->ret_type->kind == OC_TY_BOOL) {
            passed = rv;
        } else if (tfn->ret_type->kind == OC_TY_ERROR_UNION) {
            /* A test returning `!void` fails when it returns an error */
            OcValId is_err = oc_ir_emit_unary(main_fn, run_bb, OC_IR_ERR_IS_ERR, tt->ty_bool, rv);
            OcValId f = oc_ir_emit_const_bool(main_fn, run_bb, tt->ty_bool, false);
            passed = oc_ir_emit_binary(main_fn, run_bb, OC_IR_CMP_EQ, tt->ty_bool, is_err, f);
        } else if (oc_type_is_int(tfn->ret_type)) {
            OcValId zt = oc_ir_emit_const_int(main_fn, run_bb, tfn->ret_type, 0u);
            passed = oc_ir_emit_binary(main_fn, run_bb, OC_IR_CMP_EQ, tt->ty_bool, rv, zt);
        } else {
            passed = oc_ir_emit_const_bool(main_fn, run_bb, tt->ty_bool, true);
        }
        oc_ir_emit_br_cond(main_fn, run_bb, passed, pass_bb, NULL, 0u, fail_bb, NULL, 0u);

        cur_bb = next_bb;
    }

    oc_ir_fn_reindex_defs(main_fn);
}

static int run_one_test_proc(const char *exe_path, size_t idx, bool *out_signaled) {
    *out_signaled = false;
    OcStrBuf cmd;
    oc_strbuf_init(&cmd);
#if defined(_WIN32)
    oc_strbuf_push_fmt(&cmd, ".\\%s %zu", exe_path, idx);
    int raw = system(oc_strbuf_cstr(&cmd));
    oc_strbuf_free(&cmd);
    return raw;
#else
    oc_strbuf_push_fmt(&cmd, "./%s %zu", exe_path, idx);
    int raw = system(oc_strbuf_cstr(&cmd));
    oc_strbuf_free(&cmd);
    if (raw == -1) return -1;
    if (WIFEXITED(raw)) return WEXITSTATUS(raw);
    if (WIFSIGNALED(raw)) {
        *out_signaled = true;
        return WTERMSIG(raw);
    }
    return -1;
#endif
}

int oc_cmd_test(int argc, char **argv) {
    const char *input_path = NULL;
    const char *search_paths[32];
    size_t search_count = 0;
    OcOptLevel opt = OC_OPT_O0;
    const char *filter = NULL;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            fprintf(stdout,
                    "Usage: oc test [options] <file.oct>\n"
                    "\n"
                    "Runs all '@test' and 'test_*' functions in <file.oct>.\n"
                    "\n"
                    "Options:\n"
                    "  -I <dir>        Add a module search directory\n"
                    "  -k <filter>     Run only the tests whose name contains <filter>\n"
                    "  -O0, -O1        Set optimization level (default: -O0)\n");
            return 0;
        } else if (strcmp(argv[i], "-k") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "oc test: missing filter after '-k'\n");
                return 1;
            }
            filter = argv[++i];
        } else if ((strcmp(argv[i], "-I") == 0 && i + 1 < argc) ||
                   (strncmp(argv[i], "-I", 2u) == 0 && argv[i][2] != '\0')) {
            if (search_count >= OC_ARRAY_LEN(search_paths)) {
                fprintf(stderr, "oc test: too many '-I' search directories (maximum %u)\n",
                        (unsigned)OC_ARRAY_LEN(search_paths));
                return 1;
            }
            search_paths[search_count++] = (argv[i][2] != '\0') ? argv[i] + 2 : argv[++i];
        } else if (strcmp(argv[i], "-O0") == 0) {
            opt = OC_OPT_O0;
        } else if (strcmp(argv[i], "-O1") == 0) {
            opt = OC_OPT_O1;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "oc test: unknown option '%s'\n", argv[i]);
            return 1;
        } else {
            input_path = argv[i];
        }
    }

    if (input_path == NULL) {
        fprintf(stderr, "oc test: missing input file\n");
        return 1;
    }

    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcLoadOptions lopts = { .search_paths = search_paths, .search_path_count = search_count };
    OcProgram prog;
    bool loaded = oc_program_load(input_path, &lopts, &diag, &prog);

    OcSemaResult sema;
    memset(&sema, 0, sizeof(sema));
    bool ran_sema = false;
    if (loaded && !oc_diag_has_errors(&diag)) {
        oc_sema_analyze_program(&prog, &diag, &sema);
        ran_sema = true;
    }

    OcIrModule ir;
    memset(&ir, 0, sizeof(ir));
    bool ran_ir = false;
    const OcIrFn **tests = NULL;
    size_t test_count = 0;
    if (ran_sema && !oc_diag_has_errors(&diag)) {
        if (oc_ir_lower_program(&prog, &sema, &diag, &ir)) {
            const OcModule *root_ast = &prog.modules[prog.root_index].ast;
            collect_test_fns(&ir, root_ast, filter, &tests, &test_count);
            synthesize_test_main(&ir, tests, test_count);
            oc_ir_optimize_module(&ir, opt, NULL, &diag);
        }
        ran_ir = true;
    }

    int exit_code = 1;
    if (ran_ir && !oc_diag_has_errors(&diag)) {
        OcTargetKind host = oc_target_host_default();
        const OcTargetInfo *tinfo = oc_target_info(host);
        OcMachModule mach;
        OcStrBuf exe_path;
        oc_strbuf_init(&exe_path);

        oc_strbuf_push_fmt(&exe_path, "oc_test_runner_tmp%s", tinfo->exe_ext);
        if (oc_x64_codegen_module(&ir, host, NULL, &mach, NULL, &diag) &&
            oc_backend_emit_and_link_ex(&mach, host, oc_strbuf_cstr(&exe_path), false,
                                        &(OcLinkOptions){ .libs = ir.link_libs, .lib_count = ir.link_lib_count },
                                        &diag)) {
            printf("Running Octopus tests in '%s'...\n", input_path);
            fflush(stdout);
            size_t failed = 0;
            for (size_t i = 0; i < test_count; i++) {
                bool signaled = false;
                int rc = run_one_test_proc(oc_strbuf_cstr(&exe_path), i, &signaled);
                if (!signaled && rc == 0) {
                    printf("  PASS " OC_STR_FMT "\n", OC_STR_ARG(tests[i]->name));
                } else if (!signaled && rc == OC_TEST_PANIC_EXIT_CODE) {
                    printf("  FAIL " OC_STR_FMT " (panicked)\n", OC_STR_ARG(tests[i]->name));
                    failed++;
                } else if (signaled) {
                    printf("  FAIL " OC_STR_FMT " (signal %d)\n", OC_STR_ARG(tests[i]->name), rc);
                    failed++;
                } else {
                    printf("  FAIL " OC_STR_FMT "\n", OC_STR_ARG(tests[i]->name));
                    failed++;
                }
                fflush(stdout);
            }
            exit_code = (failed == 0u) ? 0 : 1;
        } else {
            oc_diag_print_all(&diag, stderr);
        }

        remove(oc_strbuf_cstr(&exe_path));
        oc_strbuf_free(&exe_path);
        oc_mach_module_destroy(&mach);
    } else {
        oc_diag_print_all(&diag, stderr);
    }

    free((void *)tests);
    if (ran_ir) oc_ir_module_destroy(&ir);
    if (ran_sema) oc_sema_result_destroy(&sema);
    oc_program_destroy(&prog);
    oc_diag_destroy(&diag);
    return exit_code;
}
