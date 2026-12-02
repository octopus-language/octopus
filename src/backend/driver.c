#include "backend/driver.h"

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

bool oc_backend_assemble_and_link(OcStr asm_text, OcTargetKind target,
                                  const char *output_path, bool keep_temps,
                                  OcDiagEngine *diag) {
    OC_ASSERT(output_path != NULL);
    OC_UNUSED(target);

    if (has_unsafe_shell_chars(output_path)) {
        if (diag != NULL) {
            oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                           "output path '%s' contains unsupported characters", output_path);
        }
        return false;
    }

    OcStrBuf asm_path, obj_path, cmd;
    oc_strbuf_init(&asm_path);
    oc_strbuf_init(&obj_path);
    oc_strbuf_init(&cmd);

    oc_strbuf_push_fmt(&asm_path, "%s.tmp.s", output_path);
    oc_strbuf_push_fmt(&obj_path, "%s.tmp.o", output_path);

    bool ok = false;
    if (!oc_write_text_file(oc_strbuf_cstr(&asm_path), asm_text, diag)) {
        goto cleanup;
    }

    /* Step 1: Assemble with GNU `as` */
    oc_strbuf_clear(&cmd);
    oc_strbuf_push_fmt(&cmd, "as --64 \"%s\" -o \"%s\"",
                       oc_strbuf_cstr(&asm_path), oc_strbuf_cstr(&obj_path));
    if (run_tool_cmd(oc_strbuf_cstr(&cmd)) != 0) {
        if (diag != NULL) {
            oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                           "assembler 'as' failed while assembling '%s'",
                           oc_strbuf_cstr(&asm_path));
        }
        goto cleanup;
    }

    /* Step 2: Link into native executable (try gcc, fallback to clang) */
    oc_strbuf_clear(&cmd);
    oc_strbuf_push_fmt(&cmd, "gcc \"%s\" -o \"%s\"",
                       oc_strbuf_cstr(&obj_path), output_path);
    if (run_tool_cmd(oc_strbuf_cstr(&cmd)) != 0) {
        oc_strbuf_clear(&cmd);
        oc_strbuf_push_fmt(&cmd, "clang \"%s\" -o \"%s\"",
                           oc_strbuf_cstr(&obj_path), output_path);
        if (run_tool_cmd(oc_strbuf_cstr(&cmd)) != 0) {
            if (diag != NULL) {
                oc_diag_report(diag, OC_DIAG_ERROR, NULL, oc_span_make(0, 0),
                               "linker failed while producing '%s' (tried 'gcc' and 'clang')",
                               output_path);
            }
            goto cleanup;
        }
    }

    ok = true;

cleanup:
    if (!keep_temps) {
        remove(oc_strbuf_cstr(&asm_path));
        remove(oc_strbuf_cstr(&obj_path));
    }
    oc_strbuf_free(&asm_path);
    oc_strbuf_free(&obj_path);
    oc_strbuf_free(&cmd);
    return ok;
}
