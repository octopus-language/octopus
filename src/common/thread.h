#ifndef OC_COMMON_THREAD_H
#define OC_COMMON_THREAD_H

#include "common/common.h"

typedef void (*OcThreadFn)(void *arg);

typedef struct OcThread OcThread;

/* Returns the number of logical CPU cores available (at least 1). */
uint32_t oc_cpu_count(void);

/* Spawns a new OS thread running fn(arg). Returns NULL on failure. */
OcThread *oc_thread_spawn(OcThreadFn fn, void *arg);

/* Waits for the thread to finish and releases its handle. */
void oc_thread_join(OcThread *thread);

#endif /* OC_COMMON_THREAD_H */
