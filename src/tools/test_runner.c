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

static bool item_is_test_fn(const OcItem *item) {
    if (item == NULL || item->kind != OC_ITEM_FN || item->as.fn_decl.body == NULL) return false;
    if (item->as.fn_decl.param_count != 0u) return false;
    for (size_t i = 0; i < item->attr_count; i++) {
        if (oc_str_eq_cstr(item->attrs[i].name.name, "test")) return true;
    }
    return oc_str_starts_with(item->as.fn_decl.name.name, OC_STR_LIT("test_"));
}

static bool has_extern_puts(const OcIrModule *ir) {
    for (size_t i = 0; i < ir->fn_count; i++) {
        if (oc_str_eq_cstr(ir->fns[i]->name, "puts")) return true;
    }
    return false;
}

static void synthesize_test_main(OcIrModule *ir, const OcModule *root_ast) {
    const OcTypeTable *tt = ir->types;

    /* Rename any existing user `main` so our test harness owns `main` */
    for (size_t i = 0; i < ir->fn_count; i++) {
        if (!ir->fns[i]->is_extern && oc_str_eq_cstr(ir->fns[i]->name, "main")) {
            ir->fns[i]->name = OC_STR_LIT("__oc_user_main");
        }
    }

    if (!has_extern_puts(ir)) {
        const OcType *p_u8 = oc_type_many_ptr((OcTypeTable *)tt, tt->ty_u8, false);
        oc_ir_fn_new(ir, OC_STR_LIT("puts"), &p_u8, 1u, tt->ty_i32, true, OC_STR_LIT("C"));
    }

    OcIrFn *main_fn = oc_ir_fn_new(ir, OC_STR_LIT("main"), NULL, 0u, tt->ty_i32, false, OC_STR_LIT(""));
    OcBlockId cur_bb = oc_ir_block_new(main_fn, OC_STR_LIT("entry"));
    OcSlotId fail_slot = oc_ir_slot_new(main_fn, OC_STR_LIT("failed"), tt->ty_i32);
    OcValId zero = oc_ir_emit_const_int(main_fn, cur_bb, tt->ty_i32, 0u);
    oc_ir_emit_slot_store(main_fn, cur_bb, fail_slot, zero);

    const OcType *ptr_u8 = oc_type_many_ptr((OcTypeTable *)tt, tt->ty_u8, false);
    size_t test_count = 0;

    for (size_t i = 0; i < root_ast->item_count; i++) {
        const OcItem *item = root_ast->items[i];
        if (!item_is_test_fn(item)) continue;

        /* Find lowered IR function by name */
        const OcIrFn *tfn = NULL;
        for (size_t f = 0; f < ir->fn_count; f++) {
            if (!ir->fns[f]->is_extern && oc_str_eq(ir->fns[f]->name, item->as.fn_decl.name.name)) {
                tfn = ir->fns[f];
                break;
            }
        }
        if (tfn == NULL) continue;
        test_count++;

        /* Build `"  PASS <name>"` and `"  FAIL <name>"` literal strings */
        OcStrBuf pass_sb, fail_sb;
        oc_strbuf_init(&pass_sb);
        oc_strbuf_init(&fail_sb);
        oc_strbuf_push_fmt(&pass_sb, "\"  PASS " OC_STR_FMT "\"", OC_STR_ARG(tfn->name));
        oc_strbuf_push_fmt(&fail_sb, "\"  FAIL " OC_STR_FMT "\"", OC_STR_ARG(tfn->name));
        char *pass_dup = oc_arena_strdup_n(&ir->arena, pass_sb.data, pass_sb.len);
        char *fail_dup = oc_arena_strdup_n(&ir->arena, fail_sb.data, fail_sb.len);
        OcStr pass_lit = oc_str_from_parts(pass_dup, pass_sb.len);
        OcStr fail_lit = oc_str_from_parts(fail_dup, fail_sb.len);
        oc_strbuf_free(&pass_sb);
        oc_strbuf_free(&fail_sb);

        /* Call test function */
        OcValId rv = OC_VAL_INVALID;
        {
            OcIrInst call;
            memset(&call, 0, sizeof(call));
            call.op = OC_IR_CALL;
            call.type = tfn->ret_type;
            call.result = (tfn->ret_type->kind == OC_TY_VOID)
                ? OC_VAL_INVALID
                : oc_ir_val_new(main_fn, tfn->ret_type, OC_VAL_INST, cur_bb, 0u);
            call.op0 = OC_VAL_INVALID;
            call.op1 = OC_VAL_INVALID;
            call.slot = OC_SLOT_INVALID;
            call.str_val = tfn->name;
            oc_ir_branch_init(&call.br_true, OC_BLOCK_INVALID);
            oc_ir_branch_init(&call.br_false, OC_BLOCK_INVALID);
            oc_ir_block_append(main_fn, cur_bb, call);
            rv = call.result;
        }

        OcValId passed = OC_VAL_INVALID;
        if (tfn->ret_type->kind == OC_TY_BOOL) {
            passed = rv;
        } else if (oc_type_is_int(tfn->ret_type)) {
            OcValId zt = oc_ir_emit_const_int(main_fn, cur_bb, tfn->ret_type, 0u);
            passed = oc_ir_emit_binary(main_fn, cur_bb, OC_IR_CMP_EQ, tt->ty_bool, rv, zt);
        } else {
            passed = oc_ir_emit_const_bool(main_fn, cur_bb, tt->ty_bool, true);
        }

        OcBlockId pass_bb = oc_ir_block_new(main_fn, OC_STR_LIT("t.pass"));
        OcBlockId fail_bb = oc_ir_block_new(main_fn, OC_STR_LIT("t.fail"));
        OcBlockId next_bb = oc_ir_block_new(main_fn, OC_STR_LIT("t.next"));
        oc_ir_emit_br_cond(main_fn, cur_bb, passed, pass_bb, NULL, 0u, fail_bb, NULL, 0u);

        /* PASS branch */
        {
            OcValId s = oc_ir_emit_const_str(main_fn, pass_bb, tt->ty_str, pass_lit);
            OcValId p = oc_ir_emit_unary(main_fn, pass_bb, OC_IR_SLICE_PTR, ptr_u8, s);
            OcIrInst c;
            memset(&c, 0, sizeof(c));
            c.op = OC_IR_CALL;
            c.type = tt->ty_i32;
            c.result = oc_ir_val_new(main_fn, tt->ty_i32, OC_VAL_INST, pass_bb, 0u);
            c.op0 = OC_VAL_INVALID;
            c.op1 = OC_VAL_INVALID;
            c.slot = OC_SLOT_INVALID;
            c.str_val = OC_STR_LIT("puts");
            c.arg_count = 1u;
            c.args = (OcValId *)malloc(sizeof(OcValId));
            OC_ASSERT(c.args != NULL);
            c.args[0] = p;
            oc_ir_branch_init(&c.br_true, OC_BLOCK_INVALID);
            oc_ir_branch_init(&c.br_false, OC_BLOCK_INVALID);
            oc_ir_block_append(main_fn, pass_bb, c);
            oc_ir_emit_br(main_fn, pass_bb, next_bb, NULL, 0u);
        }

        /* FAIL branch */
        {
            OcValId s = oc_ir_emit_const_str(main_fn, fail_bb, tt->ty_str, fail_lit);
            OcValId p = oc_ir_emit_unary(main_fn, fail_bb, OC_IR_SLICE_PTR, ptr_u8, s);
            OcIrInst c;
            memset(&c, 0, sizeof(c));
            c.op = OC_IR_CALL;
            c.type = tt->ty_i32;
            c.result = oc_ir_val_new(main_fn, tt->ty_i32, OC_VAL_INST, fail_bb, 0u);
            c.op0 = OC_VAL_INVALID;
            c.op1 = OC_VAL_INVALID;
            c.slot = OC_SLOT_INVALID;
            c.str_val = OC_STR_LIT("puts");
            c.arg_count = 1u;
            c.args = (OcValId *)malloc(sizeof(OcValId));
            OC_ASSERT(c.args != NULL);
            c.args[0] = p;
            oc_ir_branch_init(&c.br_true, OC_BLOCK_INVALID);
            oc_ir_branch_init(&c.br_false, OC_BLOCK_INVALID);
            oc_ir_block_append(main_fn, fail_bb, c);

            OcValId cur_f = oc_ir_emit_slot_load(main_fn, fail_bb, tt->ty_i32, fail_slot);
            OcValId one = oc_ir_emit_const_int(main_fn, fail_bb, tt->ty_i32, 1u);
            OcValId inc = oc_ir_emit_binary(main_fn, fail_bb, OC_IR_ADD, tt->ty_i32, cur_f, one);
            oc_ir_emit_slot_store(main_fn, fail_bb, fail_slot, inc);
            oc_ir_emit_br(main_fn, fail_bb, next_bb, NULL, 0u);
        }

        cur_bb = next_bb;
    }

    (void)test_count;
    OcValId final_fail = oc_ir_emit_slot_load(main_fn, cur_bb, tt->ty_i32, fail_slot);
    oc_ir_emit_ret(main_fn, cur_bb, final_fail);
    oc_ir_fn_reindex_defs(main_fn);
}

int oc_cmd_test(int argc, char **argv) {
    const char *input_path = NULL;
    const char *search_paths[32];
    size_t search_count = 0;
    OcOptLevel opt = OC_OPT_O0;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            fprintf(stdout,
                    "Usage: oc test [options] <file.oct>\n"
                    "\n"
                    "Runs all '@test' and 'test_*' functions in <file.oct>.\n"
                    "\n"
                    "Options:\n"
                    "  -I <dir>        Add a module search directory\n"
                    "  -O0, -O1        Set optimization level (default: -O0)\n");
            return 0;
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
    if (ran_sema && !oc_diag_has_errors(&diag)) {
        if (oc_ir_lower_program(&prog, &sema, &diag, &ir)) {
            const OcModule *root_ast = &prog.modules[prog.root_index].ast;
            synthesize_test_main(&ir, root_ast);
            oc_ir_optimize_module(&ir, opt, NULL, &diag);
        }
        ran_ir = true;
    }

    int exit_code = 1;
    if (ran_ir && !oc_diag_has_errors(&diag)) {
        OcTargetKind host = oc_target_host_default();
        const OcTargetInfo *tinfo = oc_target_info(host);
        OcStrBuf asm_buf, exe_path, cmd;
        oc_strbuf_init(&asm_buf);
        oc_strbuf_init(&exe_path);
        oc_strbuf_init(&cmd);

        oc_strbuf_push_fmt(&exe_path, "oc_test_runner_tmp%s", tinfo->exe_ext);
        if (oc_x64_emit_module(&ir, host, &asm_buf, NULL, &diag) &&
            oc_backend_assemble_and_link(oc_strbuf_as_str(&asm_buf), host,
                                         oc_strbuf_cstr(&exe_path), false, &diag)) {
            printf("Running Octopus tests in '%s'...\n", input_path);
            fflush(stdout);
#if defined(_WIN32)
            oc_strbuf_push_fmt(&cmd, ".\\%s", oc_strbuf_cstr(&exe_path));
            int raw = system(oc_strbuf_cstr(&cmd));
            exit_code = (raw == 0) ? 0 : 1;
#else
            oc_strbuf_push_fmt(&cmd, "./%s", oc_strbuf_cstr(&exe_path));
            int raw = system(oc_strbuf_cstr(&cmd));
            exit_code = (((raw >> 8) & 0xFF) == 0) ? 0 : 1;
#endif
        } else {
            oc_diag_print_all(&diag, stderr);
        }

        remove(oc_strbuf_cstr(&exe_path));
        oc_strbuf_free(&cmd);
        oc_strbuf_free(&exe_path);
        oc_strbuf_free(&asm_buf);
    } else {
        oc_diag_print_all(&diag, stderr);
    }

    if (ran_ir) oc_ir_module_destroy(&ir);
    if (ran_sema) oc_sema_result_destroy(&sema);
    oc_program_destroy(&prog);
    oc_diag_destroy(&diag);
    return exit_code;
}
