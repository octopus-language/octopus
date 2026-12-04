#ifndef OC_BACKEND_X64_CODEGEN_H
#define OC_BACKEND_X64_CODEGEN_H

#include "backend/target.h"
#include "backend/x64_mach.h"
#include "common/diag.h"
#include "common/str.h"
#include "ir/ir.h"

typedef struct {
    size_t functions_emitted;
    size_t regs_assigned;
    size_t spills;
    size_t copies_coalesced;
    size_t lea_folded;
    size_t cmp_branch_fused;
    size_t div_strength_reduced;
    size_t peephole_edits;
} OcCodegenStats;

typedef struct {
    bool emit_debug_info;
    bool disable_peephole;
} OcCodegenOptions;

/*
 * Lowers `mod` into structured x86-64 machine IR (`out_mach`) targeting
 * `target_kind` (OC_TARGET_WIN64 or OC_TARGET_SYSV) and runs structured
 * peephole optimization unless `opts->disable_peephole` is set.
 * Caller owns `out_mach` and must release it with `oc_mach_module_destroy`.
 */
bool oc_x64_codegen_module(const OcIrModule *mod, OcTargetKind target_kind,
                           const OcCodegenOptions *opts, OcMachModule *out_mach,
                           OcCodegenStats *stats, OcDiagEngine *diag);

/*
 * Emits Intel-syntax x86-64 GNU assembly (`.intel_syntax noprefix`) for `mod`
 * targeting `target_kind` into `out_asm` by lowering to `OcMachModule` and
 * formatting it.
 */
bool oc_x64_emit_module(const OcIrModule *mod, OcTargetKind target_kind,
                        OcStrBuf *out_asm, OcCodegenStats *stats, OcDiagEngine *diag);

bool oc_x64_emit_module_ex(const OcIrModule *mod, OcTargetKind target_kind,
                           const OcCodegenOptions *opts, OcStrBuf *out_asm,
                           OcCodegenStats *stats, OcDiagEngine *diag);

#endif /* OC_BACKEND_X64_CODEGEN_H */
