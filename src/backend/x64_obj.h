#ifndef OC_BACKEND_X64_OBJ_H
#define OC_BACKEND_X64_OBJ_H

#include "backend/target.h"
#include "common/common.h"
#include "common/diag.h"
#include "common/str.h"

/*
 * Directly assembles Intel-syntax x86-64 assembly produced by `oc_x64_emit_module`
 * into a native object file:
 *   - OC_TARGET_WIN64 -> PE/COFF x86-64 (.obj)
 *   - OC_TARGET_SYSV  -> ELF64 x86-64 (.o)
 * Requires zero external assembler (`as`).
 */
bool oc_x64_assemble_to_object(OcStr asm_text, OcTargetKind target,
                               const char *obj_path, OcDiagEngine *diag);

#endif /* OC_BACKEND_X64_OBJ_H */
