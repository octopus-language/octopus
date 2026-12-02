#ifndef OC_BACKEND_X64_CODEGEN_H
#define OC_BACKEND_X64_CODEGEN_H

#include "backend/target.h"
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
    size_t simd_loops_emitted;
} OcCodegenStats;

typedef struct {
    bool emit_debug_info;
    bool disable_peephole;
} OcCodegenOptions;

/*
 * Emits Intel-syntax x86-64 GNU assembly (`.intel_syntax noprefix`) for `mod`
 * targeting `target_kind` (OC_TARGET_WIN64 or OC_TARGET_SYSV) into `out_asm`.
 */
bool oc_x64_emit_module(const OcIrModule *mod, OcTargetKind target_kind,
                        OcStrBuf *out_asm, OcCodegenStats *stats, OcDiagEngine *diag);

bool oc_x64_emit_module_ex(const OcIrModule *mod, OcTargetKind target_kind,
                           const OcCodegenOptions *opts, OcStrBuf *out_asm,
                           OcCodegenStats *stats, OcDiagEngine *diag);

#endif /* OC_BACKEND_X64_CODEGEN_H */
