#include <stdint.h>

static int32_t fib(int32_t n) {
    if (n <= 1) {
        return n;
    }
    return fib(n - 1) + fib(n - 2);
}

int main(void) {
    int32_t result = fib(36);
    return (int)(result % 251);
}
