#ifndef OC_BACKEND_PEEPHOLE_H
#define OC_BACKEND_PEEPHOLE_H

#include "common/common.h"
#include "common/str.h"

/*
 * Performs post-codegen x86-64 Intel-syntax peephole optimizations on `asm_buf`
 * in-place:
 *   - Eliminates redundant self-moves (`mov reg, reg`)
 *   - Eliminates fallthrough jumps (`jmp .Lfoo` directly followed by `.Lfoo:`)
 *   - Eliminates redundant store-then-immediate-reload (`mov [rbp-N], r; mov r, [rbp-N]`)
 *   - Eliminates redundant inverse moves (`mov a, b; mov b, a`)
 *   - Strength-reduces `mov reg, 0` to `xor reg32, reg32` when flags are dead
 * Returns the number of peephole transformations applied.
 */
size_t oc_x64_peephole_optimize(OcStrBuf *asm_buf);

#endif /* OC_BACKEND_PEEPHOLE_H */
