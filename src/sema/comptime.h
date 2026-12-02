#ifndef OC_SEMA_COMPTIME_H
#define OC_SEMA_COMPTIME_H

#include "sema/sema_internal.h"

/*
 * Evaluates a compile-time expression (`comptime expr`, `comptime if`,
 * `comptime assert`) using a bounded pure-Octopus AST interpreter.
 * On success, populates `out_val` (`OC_CONST_INT` or `OC_CONST_BOOL`) and returns true.
 * On failure, reports a compile-time diagnostic via `ctx` and returns false.
 */
bool oc_comptime_eval_expr(OcSemaCtx *ctx, const OcExpr *expr, OcConstVal *out_val);

#endif /* OC_SEMA_COMPTIME_H */
