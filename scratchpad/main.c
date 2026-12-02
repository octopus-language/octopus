#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <inttypes.h>
#include "counter.h"
#include "filebuffer.h"

Counter counter_make(int32_t start, int32_t step) {
    Counter c = {
        .value = start,
        .step = step
    };
    return c;
}


FileBuffer read_file(const char *path) {
    FileBuffer result = { .data = NULL, .len = 0, .ok = false};

    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return result;
    }
    
    fseek(f, 0, SEEK_END);
    if (fseek(f, 0, SEEK_END) !=0) {
        fclose(f);
        return result;
    }

    long raw_size = ftell(f);

    if (raw_size < 0) {
        fclose(f);
        return result;
    }
    
    size_t size = (size_t)raw_size;

    fseek(f, 0, SEEK_SET);

    char *buf = malloc(size + 1);
    if (buf == NULL) {
        fclose(f);
        return result;
    }

    size_t nread = fread(buf, 1, size, f);
    fclose(f);
    if(nread != size) {
        free(buf);
        return result;
    }

    buf[size] = '\0';
    result.data = buf;
    result.len = size;
    result.ok = true;
    return result;
}


void counter_tick(Counter *c) {
    if (c == NULL) {
        return;
    }
    c->value += c->step;
}


void test_heap(void) {
    size_t count = 10;
    int32_t *nums = malloc(count * sizeof(int32_t));
    if (nums == NULL) {
        fprintf(stderr, "malloc failed\n");
        return;
    }

    for (size_t i = 0; i < count; i++) {
        nums[i] = (int32_t)(i * i);
    }

    for (size_t i = 0; i < count; i++) {
        printf("%" PRId32 "%s", nums[i], (1 + i < count) ? " " : "\n");
    }

    free(nums);
}


int main(void) {

    Counter c = counter_make(10, 5);

    counter_tick(&c);
    counter_tick(&c);
    counter_tick(&c);

    printf("%" PRId32 "\n", c.value);

    test_heap();

    read_file("scratchpad/hello.txt");

    return 0;
}
