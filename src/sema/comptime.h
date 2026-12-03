#ifndef OC_SEMA_COMPTIME_H
#define OC_SEMA_COMPTIME_H

#include "sema/sema_internal.h"

/*
 * Evaluates a compile-time expression (`comptime expr`, `comptime if`,
 * `comptime assert`) using a bounded pure-Octopus AST interpreter.
 * On success, populates `out_val` (`OC_CONST_INT`, `OC_CONST_BOOL`, or `OC_CONST_STR`) and returns true.
 * On failure, reports a compile-time diagnostic via `ctx` and returns false.
 */
bool oc_comptime_eval_expr(OcSemaCtx *ctx, const OcExpr *expr, OcConstVal *out_val);

/*
 * Evaluates a compile-time introspection builtin expression (`@type_name`,
 * `@field_count`, `@has_field`, `@field_offset`, `@field_size`, `@has_method`,
 * `@is_int`, `@is_float`, `@is_struct`, `@is_enum`, `@is_ptr`, `@is_slice`, `@needs_deinit`,
 * `@target_os`, `@compile_error`).
 */
bool oc_comptime_eval_builtin(OcSemaCtx *ctx, const OcExpr *expr, OcType **out_type, OcConstVal *out_val);

/*
 * Decodes an Octopus string literal lexeme (stripping quotes and escapes) into arena memory.
 */
OcStr oc_comptime_decode_str_lit(OcArena *arena, OcStr lexeme);

#endif /* OC_SEMA_COMPTIME_H */
