#include <stddef.h>
#include <stdint.h>

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static int64_t sum_array(const int64_t *nums, size_t len) {
    int64_t acc = 0;
    for (size_t i = 0; i < len; i++) {
        acc += nums[i];
    }
    return acc;
}

int main(void) {
    int64_t data[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    int64_t total = 0;
    for (int32_t r = 0; r < 8000000; r++) {
        total += sum_array(data, 16);
        data[0] = (int64_t)r & 7;
    }
    return (int)(total % 251);
}
