#include "backend/driver.h"
#include "backend/x64_obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool oc_write_text_file(const char *path, OcStr content, OcDiagEngine *diag) {
    OC_ASSERT(path != NULL);
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        if (diag != NULL) {
            oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                           "could not open '%s' for writing", path);
        }
        return false;
    }
    if (content.len > 0 && fwrite(content.data, 1u, content.len, fp) != content.len) {
        fclose(fp);
        if (diag != NULL) {
            oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                           "failed writing '%s'", path);
        }
        return false;
    }
    if (fclose(fp) != 0) {
        if (diag != NULL) {
            oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                           "failed closing '%s'", path);
        }
        return false;
    }
    return true;
}

void oc_backend_default_output_path(const char *input_path, OcTargetKind target, OcStrBuf *out) {
    OC_ASSERT(input_path != NULL && out != NULL);
    const OcTargetInfo *info = oc_target_info(target);
    OcStr p = oc_str_from_cstr(input_path);
    if (oc_str_ends_with(p, OC_STR_LIT(".oct"))) {
        p = oc_str_slice(p, 0u, p.len - 4u);
    }
    oc_strbuf_push_str(out, p);
    oc_strbuf_push_cstr(out, info->exe_ext);
}

static bool has_unsafe_shell_chars(const char *path) {
    for (const char *p = path; *p != '\0'; p++) {
        if (*p == '"' || *p == ';' || *p == '&' || *p == '|' ||
            *p == '`' || *p == '$' || *p == '\n' || *p == '\r') {
            return true;
        }
    }
    return false;
}

static int run_tool_cmd(const char *cmd) {
    return system(cmd);
}

bool oc_link_lib_name_ok(const char *name) {
    if (name == NULL || name[0] == '\0' || name[0] == '-') return false;
    for (const char *p = name; *p != '\0'; p++) {
        char c = *p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '_' || c == '-' || c == '.' || c == '+';
        if (!ok) return false;
    }
    return true;
}

bool oc_backend_emit_and_link(const OcMachModule *mach, OcTargetKind target,
                              const char *output_path, bool keep_temps,
                              OcDiagEngine *diag) {
    return oc_backend_emit_and_link_ex(mach, target, output_path, keep_temps, NULL, diag);
}

bool oc_backend_emit_and_link_ex(const OcMachModule *mach, OcTargetKind target,
                                 const char *output_path, bool keep_temps,
                                 const OcLinkOptions *link, OcDiagEngine *diag) {
    OC_ASSERT(mach != NULL && output_path != NULL);

    if (has_unsafe_shell_chars(output_path)) {
        if (diag != NULL) {
            oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                           "output path '%s' contains unsupported characters", output_path);
        }
        return false;
    }

    OcStrBuf obj_path, cmd;
    oc_strbuf_init(&obj_path);
    oc_strbuf_init(&cmd);

    oc_strbuf_push_fmt(&obj_path, "%s.tmp.%s", output_path,
                       target == OC_TARGET_WIN64 ? "obj" : "o");

    bool ok = false;

    /* Step 1: Encode structured machine IR directly to PE/COFF (.obj) or ELF64 (.o) */
    if (!oc_x64_emit_object(mach, target, oc_strbuf_cstr(&obj_path), diag)) {
        goto cleanup;
    }

    /* Step 2: Link into native executable (try gcc, fallback to clang) */
    OcStrBuf extra;
    oc_strbuf_init(&extra);
    if (target == OC_TARGET_SYSV) oc_strbuf_push_cstr(&extra, " -pthread");
    /* Windows reserves 1 MB for the main thread's stack; reserve 8 MB, the usual default on
     * Linux, so recursive programs behave the same on both */
    if (target == OC_TARGET_WIN64) oc_strbuf_push_cstr(&extra, " -Wl,--stack,8388608");
    for (size_t i = 0; link != NULL && i < link->lib_count; i++) {
        if (!oc_link_lib_name_ok(link->libs[i])) {
            if (diag != NULL) {
                oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                               "invalid library name '%s'", link->libs[i]);
            }
            oc_strbuf_free(&extra);
            goto cleanup;
        }
        oc_strbuf_push_fmt(&extra, " -l%s", link->libs[i]);
    }
    const char *extra_flags = oc_strbuf_cstr(&extra);
    oc_strbuf_clear(&cmd);
    oc_strbuf_push_fmt(&cmd, "gcc \"%s\" -o \"%s\"%s",
                       oc_strbuf_cstr(&obj_path), output_path, extra_flags);
    if (run_tool_cmd(oc_strbuf_cstr(&cmd)) != 0) {
        oc_strbuf_clear(&cmd);
        oc_strbuf_push_fmt(&cmd, "clang \"%s\" -o \"%s\"%s",
                           oc_strbuf_cstr(&obj_path), output_path, extra_flags);
        if (run_tool_cmd(oc_strbuf_cstr(&cmd)) != 0) {
            if (diag != NULL) {
                oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                               "linker failed while producing '%s' (tried 'gcc' and 'clang')",
                               output_path);
            }
            oc_strbuf_free(&extra);
            goto cleanup;
        }
    }
    oc_strbuf_free(&extra);

    ok = true;

cleanup:
    if (!keep_temps) {
        remove(oc_strbuf_cstr(&obj_path));
    }
    oc_strbuf_free(&obj_path);
    oc_strbuf_free(&cmd);
    return ok;
}

bool oc_backend_assemble_and_link(OcStr asm_text, OcTargetKind target,
                                  const char *output_path, bool keep_temps,
                                  OcDiagEngine *diag) {
    return oc_backend_assemble_and_link_ex(asm_text, target, output_path, keep_temps, NULL, diag);
}

bool oc_backend_assemble_and_link_ex(OcStr asm_text, OcTargetKind target,
                                     const char *output_path, bool keep_temps,
                                     const OcLinkOptions *link, OcDiagEngine *diag) {
    OC_ASSERT(output_path != NULL);
    OcMachModule mach;
    bool ok = oc_x64_mach_parse_asm(asm_text, target, &mach, diag);
    if (ok) {
        ok = oc_backend_emit_and_link_ex(&mach, target, output_path, keep_temps, link, diag);
    }
    oc_mach_module_destroy(&mach);
    return ok;
}
