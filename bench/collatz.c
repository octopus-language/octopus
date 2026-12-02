#include <stdint.h>

static uint64_t collatz_steps(uint64_t start) {
    uint64_t n = start;
    uint64_t steps = 0;
    while (n > 1) {
        if ((n & 1) == 0) {
            n = n >> 1;
        } else {
            n = n * 3 + 1;
        }
        steps += 1;
    }
    return steps;
}

int main(void) {
    uint64_t total = 0;
    for (int32_t i = 1; i <= 500000; i++) {
        total += collatz_steps((uint64_t)i);
    }
    return (int)(total % 251);
}
