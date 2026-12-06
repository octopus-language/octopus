#include "backend/driver.h"
#include "backend/target.h"
#include "backend/x64_codegen.h"
#include "backend/x64_mach.h"
#include "backend/x64_obj.h"
#include "common/diag.h"
#include "common/str.h"
#include "frontend/loader.h"
#include "ir/ir.h"
#include "ir/ir_lower.h"
#include "ir/ir_opt.h"
#include "sema/sema.h"
#include "test_harness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef OC_SOURCE_DIR
#define OC_SOURCE_DIR "."
#endif

static int sh_decode_exit(int raw) {
#if defined(_WIN32)
    return raw;
#else
    return (raw >> 8) & 0xFF;
#endif
}

static bool sh_read_all_bytes(const char *path, uint8_t **out_data, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) return false;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    long sz = ftell(fp);
    if (sz < 0 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return false;
    }
    size_t len = (size_t)sz;
    uint8_t *buf = (uint8_t *)malloc(len + 1u);
    if (buf == NULL) {
        fclose(fp);
        return false;
    }
    size_t nr = fread(buf, 1u, len, fp);
    fclose(fp);
    if (nr != len) {
        free(buf);
        return false;
    }
    buf[nr] = 0u;
    *out_data = buf;
    *out_len = nr;
    return true;
}

static bool sh_files_equal(const char *a_path, const char *b_path) {
    uint8_t *a_bytes = NULL;
    uint8_t *b_bytes = NULL;
    size_t a_len = 0u;
    size_t b_len = 0u;
    bool ok = sh_read_all_bytes(a_path, &a_bytes, &a_len) &&
              sh_read_all_bytes(b_path, &b_bytes, &b_len);
    if (!ok) {
        fprintf(stderr, "  failed reading object file(s): '%s' / '%s'\n", a_path, b_path);
        free(a_bytes);
        free(b_bytes);
        return false;
    }
    bool same = (a_len > 10000u && a_len == b_len && memcmp(a_bytes, b_bytes, a_len) == 0);
    if (!same) {
        size_t min_len = a_len < b_len ? a_len : b_len;
        size_t diff_at = min_len;
        for (size_t i = 0; i < min_len; i++) {
            if (a_bytes[i] != b_bytes[i]) {
                diff_at = i;
                break;
            }
        }
        fprintf(stderr, "  object mismatch (%s vs %s): sizes %zu vs %zu, first diff at byte %zu\n",
                a_path, b_path, a_len, b_len, diff_at);
    }
    free(a_bytes);
    free(b_bytes);
    return same;
}

/* Compiles `entry_path` using the bootstrap compiler (`oc_core`), optionally emitting an object
 * file (`out_obj`) and/or linking an executable (`out_exe`). */
static bool sh_bootstrap_compile(const char *entry_path, const char *out_obj, const char *out_exe,
                                 OcOptLevel opt) {
    OcDiagEngine diag;
    oc_diag_init(&diag);

    const char *spaths[1] = { OC_SOURCE_DIR };
    OcLoadOptions lopts = { .search_paths = spaths, .search_path_count = 1u };
    OcProgram prog;
    bool loaded = oc_program_load(entry_path, &lopts, &diag, &prog);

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
            oc_ir_optimize_module(&ir, opt, NULL, &diag);
        }
        ran_ir = true;
    }

    OcTargetKind host = oc_target_host_default();
    OcMachModule mach;
    memset(&mach, 0, sizeof(mach));
    bool ran_mach = false;
    bool ok = false;

    if (ran_ir && !oc_diag_has_errors(&diag)) {
        ok = oc_x64_codegen_module(&ir, host, NULL, &mach, NULL, &diag);
        ran_mach = true;
    }
    if (ok && out_obj != NULL) {
        ok = oc_x64_emit_object(&mach, host, out_obj, &diag);
    }
    if (ok && out_exe != NULL) {
        OcLinkOptions link = { .libs = (const char *const *)ir.link_libs,
                               .lib_count = ir.link_lib_count };
        ok = oc_backend_emit_and_link_ex(&mach, host, out_exe, false, &link, &diag);
    }
    if (!ok || oc_diag_has_errors(&diag)) {
        oc_diag_print_all(&diag, stderr);
        ok = false;
    }

    if (ran_mach) oc_mach_module_destroy(&mach);
    if (ran_ir) oc_ir_module_destroy(&ir);
    if (ran_sema) oc_sema_result_destroy(&sema);
    oc_program_destroy(&prog);
    oc_diag_destroy(&diag);
    return ok;
}

static int sh_run_compiler(const char *compiler_exe, const char *args) {
    OcStrBuf cmd;
    oc_strbuf_init(&cmd);
#if defined(_WIN32)
    oc_strbuf_push_fmt(&cmd, ".\\%s %s", compiler_exe, args);
#else
    oc_strbuf_push_fmt(&cmd, "./%s %s", compiler_exe, args);
#endif
    int rc = sh_decode_exit(system(oc_strbuf_cstr(&cmd)));
    oc_strbuf_free(&cmd);
    return rc;
}

/* Fixed-point self-hosting test:
 *   1. The bootstrap compiler builds the self-built compiler and emits its `-O0` object.
 *   2. The self-built compiler builds the rebuilt compiler and emits `-O0` and `-O1` objects.
 *   3. The rebuilt compiler emits `-O0` and `-O1` objects for `compiler/main.oct`.
 *   4. Object bytes must be identical: bootstrap == self-built == rebuilt at `-O0`, and
 *      self-built == rebuilt at `-O1`.
 *   5. The rebuilt compiler compiles and executes `examples/hello.oct`. */
static void test_selfhost_fixed_point(OcTestCtx *ctx) {
    OcTargetKind host = oc_target_host_default();
    const OcTargetInfo *tinfo = oc_target_info(host);
    const char *obj_ext = (host == OC_TARGET_WIN64) ? ".obj" : ".o";

    OcStrBuf entry_path, hello_path, self_exe, rebuilt_exe, hello_exe;
    OcStrBuf boot_o0_obj, self_o0_obj, rebuilt_o0_obj, self_o1_obj, rebuilt_o1_obj;
    OcStrBuf args, cmd;
    oc_strbuf_init(&entry_path);
    oc_strbuf_init(&hello_path);
    oc_strbuf_init(&self_exe);
    oc_strbuf_init(&rebuilt_exe);
    oc_strbuf_init(&hello_exe);
    oc_strbuf_init(&boot_o0_obj);
    oc_strbuf_init(&self_o0_obj);
    oc_strbuf_init(&rebuilt_o0_obj);
    oc_strbuf_init(&self_o1_obj);
    oc_strbuf_init(&rebuilt_o1_obj);
    oc_strbuf_init(&args);
    oc_strbuf_init(&cmd);

    oc_strbuf_push_fmt(&entry_path, "%s/compiler/main.oct", OC_SOURCE_DIR);
    oc_strbuf_push_fmt(&hello_path, "%s/examples/hello.oct", OC_SOURCE_DIR);
    oc_strbuf_push_fmt(&self_exe, "oc_fp_self%s", tinfo->exe_ext);
    oc_strbuf_push_fmt(&rebuilt_exe, "oc_fp_rebuilt%s", tinfo->exe_ext);
    oc_strbuf_push_fmt(&hello_exe, "oc_fp_hello%s", tinfo->exe_ext);
    oc_strbuf_push_fmt(&boot_o0_obj, "oc_fp_boot_o0%s", obj_ext);
    oc_strbuf_push_fmt(&self_o0_obj, "oc_fp_self_o0%s", obj_ext);
    oc_strbuf_push_fmt(&rebuilt_o0_obj, "oc_fp_rebuilt_o0%s", obj_ext);
    oc_strbuf_push_fmt(&self_o1_obj, "oc_fp_self_o1%s", obj_ext);
    oc_strbuf_push_fmt(&rebuilt_o1_obj, "oc_fp_rebuilt_o1%s", obj_ext);

#define SH_CHECK(ctx, cond) \
    do { if (!oc_expect_impl((ctx), (cond), #cond, __FILE__, __LINE__)) goto cleanup; } while (0)

    /* 1. Bootstrap compiler -> self-built compiler + bootstrap -O0 object */
    SH_CHECK(ctx, sh_bootstrap_compile(oc_strbuf_cstr(&entry_path), oc_strbuf_cstr(&boot_o0_obj),
                                       oc_strbuf_cstr(&self_exe), OC_OPT_O0));

    /* 2. Self-built compiler -> rebuilt compiler (-O1) + -O0/-O1 objects */
    oc_strbuf_clear(&args);
    oc_strbuf_push_fmt(&args, "-O0 -c -I \"%s\" \"%s\" -o \"%s\"",
                       OC_SOURCE_DIR, oc_strbuf_cstr(&entry_path), oc_strbuf_cstr(&self_o0_obj));
    SH_CHECK(ctx, sh_run_compiler(oc_strbuf_cstr(&self_exe), oc_strbuf_cstr(&args)) == 0);

    oc_strbuf_clear(&args);
    oc_strbuf_push_fmt(&args, "-O1 -c -I \"%s\" \"%s\" -o \"%s\"",
                       OC_SOURCE_DIR, oc_strbuf_cstr(&entry_path), oc_strbuf_cstr(&self_o1_obj));
    SH_CHECK(ctx, sh_run_compiler(oc_strbuf_cstr(&self_exe), oc_strbuf_cstr(&args)) == 0);

    oc_strbuf_clear(&args);
    oc_strbuf_push_fmt(&args, "-O1 -I \"%s\" \"%s\" -o \"%s\"",
                       OC_SOURCE_DIR, oc_strbuf_cstr(&entry_path), oc_strbuf_cstr(&rebuilt_exe));
    SH_CHECK(ctx, sh_run_compiler(oc_strbuf_cstr(&self_exe), oc_strbuf_cstr(&args)) == 0);

    /* 3. Rebuilt compiler -> -O0/-O1 objects */
    oc_strbuf_clear(&args);
    oc_strbuf_push_fmt(&args, "-O0 -c -I \"%s\" \"%s\" -o \"%s\"",
                       OC_SOURCE_DIR, oc_strbuf_cstr(&entry_path), oc_strbuf_cstr(&rebuilt_o0_obj));
    SH_CHECK(ctx, sh_run_compiler(oc_strbuf_cstr(&rebuilt_exe), oc_strbuf_cstr(&args)) == 0);

    oc_strbuf_clear(&args);
    oc_strbuf_push_fmt(&args, "-O1 -c -I \"%s\" \"%s\" -o \"%s\"",
                       OC_SOURCE_DIR, oc_strbuf_cstr(&entry_path), oc_strbuf_cstr(&rebuilt_o1_obj));
    SH_CHECK(ctx, sh_run_compiler(oc_strbuf_cstr(&rebuilt_exe), oc_strbuf_cstr(&args)) == 0);

    /* 4. Byte-for-byte object equivalence */
    SH_CHECK(ctx, sh_files_equal(oc_strbuf_cstr(&boot_o0_obj), oc_strbuf_cstr(&self_o0_obj)));
    SH_CHECK(ctx, sh_files_equal(oc_strbuf_cstr(&self_o0_obj), oc_strbuf_cstr(&rebuilt_o0_obj)));
    SH_CHECK(ctx, sh_files_equal(oc_strbuf_cstr(&self_o1_obj), oc_strbuf_cstr(&rebuilt_o1_obj)));

    /* 5. Rebuilt compiler builds and runs examples/hello.oct */
    oc_strbuf_clear(&args);
    oc_strbuf_push_fmt(&args, "-O1 -I \"%s\" \"%s\" -o \"%s\"",
                       OC_SOURCE_DIR, oc_strbuf_cstr(&hello_path), oc_strbuf_cstr(&hello_exe));
    SH_CHECK(ctx, sh_run_compiler(oc_strbuf_cstr(&rebuilt_exe), oc_strbuf_cstr(&args)) == 0);

    oc_strbuf_clear(&cmd);
#if defined(_WIN32)
    oc_strbuf_push_fmt(&cmd, ".\\%s > nul", oc_strbuf_cstr(&hello_exe));
#else
    oc_strbuf_push_fmt(&cmd, "./%s > /dev/null", oc_strbuf_cstr(&hello_exe));
#endif
    SH_CHECK(ctx, sh_decode_exit(system(oc_strbuf_cstr(&cmd))) == 0);

#undef SH_CHECK

cleanup:
    remove(oc_strbuf_cstr(&self_exe));
    remove(oc_strbuf_cstr(&rebuilt_exe));
    remove(oc_strbuf_cstr(&hello_exe));
    remove(oc_strbuf_cstr(&boot_o0_obj));
    remove(oc_strbuf_cstr(&self_o0_obj));
    remove(oc_strbuf_cstr(&rebuilt_o0_obj));
    remove(oc_strbuf_cstr(&self_o1_obj));
    remove(oc_strbuf_cstr(&rebuilt_o1_obj));
    oc_strbuf_free(&entry_path);
    oc_strbuf_free(&hello_path);
    oc_strbuf_free(&self_exe);
    oc_strbuf_free(&rebuilt_exe);
    oc_strbuf_free(&hello_exe);
    oc_strbuf_free(&boot_o0_obj);
    oc_strbuf_free(&self_o0_obj);
    oc_strbuf_free(&rebuilt_o0_obj);
    oc_strbuf_free(&self_o1_obj);
    oc_strbuf_free(&rebuilt_o1_obj);
    oc_strbuf_free(&args);
    oc_strbuf_free(&cmd);
}

void oc_register_selfhost_tests(OcTestCtx *ctx) {
    oc_run_test(ctx, "selfhost.fixed_point", test_selfhost_fixed_point);
}
