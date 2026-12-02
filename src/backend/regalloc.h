#ifndef OC_BACKEND_REGALLOC_H
#define OC_BACKEND_REGALLOC_H

#include "backend/target.h"
#include "ir/ir.h"

typedef enum {
    OC_LOC_NONE = 0,
    OC_LOC_REG,
    OC_LOC_STACK
} OcValLocKind;

typedef struct {
    OcValLocKind kind;
    OcX64Reg reg;
    uint32_t stack_off; /* Positive offset from rbp: [rbp - stack_off] */
    uint32_t size;
} OcValLoc;

typedef struct {
    OcBlockId *block_order;
    size_t block_order_count;

    OcValLoc *val_locs;
    size_t val_count;

    uint32_t *slot_offs;
    size_t slot_count;

    OcX64Reg used_callee_regs[OC_REG_COUNT];
    size_t used_callee_count;

    uint32_t local_bytes;
    uint32_t max_call_bytes;
    uint32_t sret_save_off; /* Non-zero if function receives hidden sret pointer */
    uint32_t frame_size; /* Exact `sub rsp, frame_size` keeping 16-byte alignment */

    size_t regs_assigned;
    size_t spills;
    size_t copies_coalesced;
} OcRegAllocResult;

void oc_regalloc_run(const OcIrFn *fn, const OcTargetInfo *target, OcRegAllocResult *out);
void oc_regalloc_free(OcRegAllocResult *res);

#endif /* OC_BACKEND_REGALLOC_H */
