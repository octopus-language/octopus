#ifndef OC_SEMA_SEMA_H
#define OC_SEMA_SEMA_H

#include "common/arena.h"
#include "common/common.h"
#include "common/diag.h"
#include "common/str.h"
#include "frontend/ast.h"
#include "frontend/loader.h"
#include "sema/symtab.h"
#include "sema/type.h"

typedef enum {
    OC_UNSAFE_BLOCK = 0,
    OC_UNSAFE_EXTERN_FN,
    OC_UNSAFE_EXTERN_STRUCT
} OcUnsafeKind;

enum {
    OC_UNSAFE_OP_NONE        = 0u,
    OC_UNSAFE_OP_EXTERN_CALL = 1u << 0u,
    OC_UNSAFE_OP_RAW_DEREF   = 1u << 1u,
    OC_UNSAFE_OP_RAW_INDEX   = 1u << 2u,
    OC_UNSAFE_OP_PTR_ARITH   = 1u << 3u,
    OC_UNSAFE_OP_PTR_CAST    = 1u << 4u
};

typedef struct {
    OcUnsafeKind kind;
    const OcSourceFile *source;
    OcSpan span;
    OcStr enclosing_fn;
    OcStr detail;
    uint32_t op_flags;
} OcUnsafeEntry;

typedef struct OcPtrMapEntry OcPtrMapEntry;

typedef struct {
    OcPtrMapEntry **buckets;
    size_t bucket_count;
} OcPtrMap;

typedef struct {
    const OcItem *item;
    const OcStructInfo *owner_struct; /* NULL for free functions */
    const OcSourceFile *source;
    OcScope *mod_scope;
    OcStr mod_prefix;
} OcInstFnEntry;

typedef struct {
    OcArena arena;
    const OcModule *module;
    OcTypeTable types;
    OcScope *root_scope;
    OcScope *module_scope;
    OcScope **module_scopes;
    size_t module_scope_count;

    OcPtrMap expr_types;
    OcPtrMap expr_symbols;
    OcPtrMap expr_consts;
    OcPtrMap expr_const_strs;
    OcPtrMap expr_folded;     /* Expressions folded to a constant value during checking */
    OcPtrMap item_types;
    OcPtrMap stmt_types;

    OcInstFnEntry *inst_fns;
    size_t inst_fn_count;
    size_t inst_fn_cap;

    OcUnsafeEntry *unsafe_entries;
    size_t unsafe_count;
    size_t unsafe_cap;

    bool ok;
} OcSemaResult;

/*
 * Performs semantic analysis, type checking, flow-sensitive narrowing, and
 * compile-time safety verification on `mod`.
 * Returns true if analysis completed with zero errors.
 */
bool oc_sema_analyze(const OcModule *mod, OcDiagEngine *diag, OcSemaResult *out_result);
bool oc_sema_analyze_program(const OcProgram *prog, OcDiagEngine *diag, OcSemaResult *out_result);
void oc_sema_result_destroy(OcSemaResult *res);

const OcType *oc_sema_expr_type(const OcSemaResult *res, const OcExpr *expr);
const OcSymbol *oc_sema_expr_symbol(const OcSemaResult *res, const OcExpr *expr);
const OcType *oc_sema_item_type(const OcSemaResult *res, const OcItem *item);
const OcType *oc_sema_stmt_type(const OcSemaResult *res, const OcStmt *stmt);
bool oc_sema_expr_const_u64(const OcSemaResult *res, const OcExpr *expr, uint64_t *out_val);
bool oc_sema_expr_const_str(const OcSemaResult *res, const OcExpr *expr, OcStr *out_val);
bool oc_sema_comptime_if_taken(const OcSemaResult *res, const OcStmt *stmt);

void oc_sema_format_unsafe_audit(const OcSemaResult *res, OcStrBuf *out);
void oc_sema_print_unsafe_audit(const OcSemaResult *res, FILE *stream);

#endif /* OC_SEMA_SEMA_H */
