#ifndef OC_BACKEND_PEEPHOLE_H
#define OC_BACKEND_PEEPHOLE_H

#include "backend/x64_mach.h"
#include "common/common.h"
#include "common/str.h"

/*
 * Performs post-codegen x86-64 peephole optimizations directly on structured
 * machine IR (`OcMachModule`) in-place:
 *   - Eliminates redundant 64-bit self-moves (`mov reg64, reg64` / `mov qword ptr, same`)
 *   - Eliminates fallthrough jumps (`jmp .Lfoo` directly followed by `.Lfoo:`)
 *   - Eliminates redundant 64-bit store-then-immediate-reload and inverse moves
 *   - Strength-reduces `mov reg64, 0` to `xor reg32, reg32` when flags are dead
 * Returns the number of peephole transformations applied.
 */
size_t oc_x64_peephole_optimize_mach(OcMachModule *mach);

/* Convenience wrapper for optimizing Intel-syntax assembly text via OcMachModule. */
size_t oc_x64_peephole_optimize(OcStrBuf *asm_buf);

#endif /* OC_BACKEND_PEEPHOLE_H */
