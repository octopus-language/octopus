#ifndef OC_IR_OPT_H
#define OC_IR_OPT_H

#include "common/diag.h"
#include "ir/ir.h"

typedef enum {
    OC_OPT_O0 = 0, /* Unoptimized IR */
    OC_OPT_O1 = 1, /* Tier 1: mem2reg, const-fold/simplify, DCE, CFG simplify */
    OC_OPT_O2 = 2  /* Tier 2: Tier 1 + SCCP + Value-Range / Interval analysis */
} OcOptLevel;

typedef struct {
    size_t slots_promoted;
    size_t constants_folded;
    size_t algebraic_simplified;
    size_t dead_insts_removed;
    size_t dead_params_removed;
    size_t blocks_removed;
    size_t blocks_merged;
    size_t jumps_threaded;
    size_t sccp_constants;
    size_t bounds_checks_elided;
    size_t null_checks_elided;
    size_t div_checks_elided;
} OcIrOptStats;

/* Individual passes (return true if the function was modified) */
bool oc_ir_pass_mem2reg(OcIrFn *fn, OcIrOptStats *stats);
bool oc_ir_pass_const_fold_and_simplify(OcIrFn *fn, const OcTypeTable *types, OcIrOptStats *stats);
bool oc_ir_pass_dce(OcIrFn *fn, OcIrOptStats *stats);
bool oc_ir_pass_cfg_simplify(OcIrFn *fn, OcIrOptStats *stats);
bool oc_ir_pass_sccp(OcIrFn *fn, const OcTypeTable *types, OcIrOptStats *stats);
bool oc_ir_pass_value_range(OcIrFn *fn, OcIrOptStats *stats);

/* Optimization pipeline drivers */
bool oc_ir_optimize_fn(OcIrFn *fn, const OcTypeTable *types, OcOptLevel level,
                       OcIrOptStats *stats, OcDiagEngine *verify_diag);
bool oc_ir_optimize_module(OcIrModule *mod, OcOptLevel level,
                           OcIrOptStats *stats, OcDiagEngine *verify_diag);

/* Internal shared optimization helpers (used by Tier 1 and Tier 2 passes) */
void oc_ir_opt_rewrite_uses(OcIrFn *fn, const OcValId *repl);
void oc_ir_opt_compact_dead(OcIrFn *fn);
OcValId oc_ir_opt_insert_entry_const_int(OcIrFn *fn, const OcType *type, uint64_t val);
OcValId oc_ir_opt_insert_entry_const_bool(OcIrFn *fn, const OcType *bool_ty, bool val);
uint64_t oc_ir_opt_mask_int(const OcType *type, uint64_t raw);
int64_t oc_ir_opt_sext_int(const OcType *type, uint64_t raw);

#endif /* OC_IR_OPT_H */
