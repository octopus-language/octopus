#ifndef COUNTER_H
#define COUNTER_H

#include <stdint.h>


typedef struct {
    int32_t value;
    int32_t step;
} Counter;


Counter counter_make(int32_t start, int32_t step);
void counter_tick(Counter *c);

#endif // COUNTER_H