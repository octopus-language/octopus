#ifndef OC_BACKEND_X64_OBJ_H
#define OC_BACKEND_X64_OBJ_H

#include "backend/target.h"
#include "backend/x64_mach.h"
#include "common/common.h"
#include "common/diag.h"
#include "common/str.h"

/*
 * Directly encodes a structured `OcMachModule` into a native object file:
 *   - OC_TARGET_WIN64 -> PE/COFF x86-64 (.obj)
 *   - OC_TARGET_SYSV  -> ELF64 x86-64 (.o)
 * Requires zero external assembler (`as`) and zero assembly text parsing.
 */
bool oc_x64_emit_object(const OcMachModule *mach, OcTargetKind target,
                        const char *obj_path, OcDiagEngine *diag);

/*
 * Assembles Intel-syntax x86-64 assembly text into a native object file by
 * parsing into `OcMachModule` and calling `oc_x64_emit_object`.
 */
bool oc_x64_assemble_to_object(OcStr asm_text, OcTargetKind target,
                               const char *obj_path, OcDiagEngine *diag);

#endif /* OC_BACKEND_X64_OBJ_H */
