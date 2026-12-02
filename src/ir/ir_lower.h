#ifndef OC_IR_LOWER_H
#define OC_IR_LOWER_H

#include "common/diag.h"
#include "frontend/ast.h"
#include "ir/ir.h"
#include "sema/sema.h"

/*
 * Lowers a semantically validated AST module into typed, CFG-based OcIR.
 * Returns true if lowering succeeded without internal errors.
 */
bool oc_ir_lower_module(const OcModule *ast_mod, const OcSemaResult *sema,
                        OcDiagEngine *diag, OcIrModule *out_ir);

#endif /* OC_IR_LOWER_H */
