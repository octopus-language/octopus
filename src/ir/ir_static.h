#ifndef OC_IR_STATIC_H
#define OC_IR_STATIC_H

#include "common/map.h"
#include "ir/ir.h"
#include "sema/sema.h"

/*
 * Statically allocated data: top-level `var`s, aggregate (and float) `const`s, and the strings
 * and arrays their initializers point into. Initializers are compile-time constants (sema checks
 * them with `oc_sema_check_const_initializer`), so each one is evaluated here into the byte image
 * the program sees in memory, plus relocations for the addresses it holds (strings, functions,
 * other globals). The images become `OcIrGlobal`s that the backend emits in .rodata / .data / .bss.
 */

struct OcStaticGlobal;

typedef struct {
    OcIrModule *ir;
    const OcSemaResult *sema;
    OcTypeTable *types;
    OcDiagEngine *diag;
    OcArena *arena;             /* the IR module's arena */

    struct OcStaticGlobal **globals;
    size_t global_count;
    size_t global_cap;
    OcPtrMap sym_globals;       /* const OcSymbol * -> global index + 1 */
    OcStrMap str_globals;       /* string bytes -> global index + 1 */
    size_t anon_count;
} OcStaticEnv;

void oc_static_env_init(OcStaticEnv *env, OcIrModule *ir, const OcSemaResult *sema,
                        OcDiagEngine *diag);

/* Appends the globals built so far to the IR module and frees the environment */
void oc_static_env_finish(OcStaticEnv *env);

/* The top-level constant `sym` holds a value that is not a folded scalar: aggregates, floats,
 * and other non-scalar constants live in read-only data */
bool oc_static_is_data_const(const OcSymbol *sym);

/* A top-level `var` */
bool oc_static_is_global_var(const OcSymbol *sym);

/* Symbol of the global holding constant / `var` `sym`, built (with its initializer) on first use */
OcStr oc_static_global_of(OcStaticEnv *env, const OcSymbol *sym);

/* Symbol of a NUL-terminated read-only copy of `bytes` (shared by equal strings) */
OcStr oc_static_string(OcStaticEnv *env, OcStr bytes);

/* Adds a read-only global with the given image (copied); returns its symbol */
OcStr oc_static_add_table(OcStaticEnv *env, OcStr name_hint, const OcType *type,
                          const uint8_t *bytes, uint64_t size, uint32_t align,
                          const OcIrDataReloc *relocs, size_t reloc_count);

#endif /* OC_IR_STATIC_H */
