#ifndef OC_BACKEND_DRIVER_H
#define OC_BACKEND_DRIVER_H

#include "backend/target.h"
#include "common/diag.h"
#include "common/str.h"

bool oc_write_text_file(const char *path, OcStr content, OcDiagEngine *diag);

void oc_backend_default_output_path(const char *input_path, OcTargetKind target, OcStrBuf *out);

/*
 * Assembles Intel-syntax x86-64 assembly via `as` and links into a native
 * executable (PE .exe on Windows, ELF on Linux/Unix).
 */
bool oc_backend_assemble_and_link(OcStr asm_text, OcTargetKind target,
                                  const char *output_path, bool keep_temps,
                                  OcDiagEngine *diag);

#endif /* OC_BACKEND_DRIVER_H */
