#include "common/thread.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

struct OcThread {
    HANDLE handle;
    OcThreadFn fn;
    void *arg;
};

static DWORD WINAPI oc_win32_thread_trampoline(LPVOID param) {
    OcThread *t = (OcThread *)param;
    t->fn(t->arg);
    return 0;
}

uint32_t oc_cpu_count(void) {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwNumberOfProcessors > 0 ? (uint32_t)info.dwNumberOfProcessors : 1u;
}

OcThread *oc_thread_spawn(OcThreadFn fn, void *arg) {
    OC_ASSERT(fn != NULL);
    OcThread *t = (OcThread *)malloc(sizeof(OcThread));
    if (t == NULL) {
        return NULL;
    }
    t->fn = fn;
    t->arg = arg;
    t->handle = CreateThread(NULL, 0, oc_win32_thread_trampoline, t, 0, NULL);
    if (t->handle == NULL) {
        free(t);
        return NULL;
    }
    return t;
}

void oc_thread_join(OcThread *thread) {
    if (thread == NULL) {
        return;
    }
    WaitForSingleObject(thread->handle, INFINITE);
    CloseHandle(thread->handle);
    free(thread);
}

#else
#include <pthread.h>
#include <unistd.h>

struct OcThread {
    pthread_t handle;
    OcThreadFn fn;
    void *arg;
};

static void *oc_posix_thread_trampoline(void *param) {
    OcThread *t = (OcThread *)param;
    t->fn(t->arg);
    return NULL;
}

uint32_t oc_cpu_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (uint32_t)n : 1u;
}

OcThread *oc_thread_spawn(OcThreadFn fn, void *arg) {
    OC_ASSERT(fn != NULL);
    OcThread *t = (OcThread *)malloc(sizeof(OcThread));
    if (t == NULL) {
        return NULL;
    }
    t->fn = fn;
    t->arg = arg;
    if (pthread_create(&t->handle, NULL, oc_posix_thread_trampoline, t) != 0) {
        free(t);
        return NULL;
    }
    return t;
}

void oc_thread_join(OcThread *thread) {
    if (thread == NULL) {
        return;
    }
    pthread_join(thread->handle, NULL);
    free(thread);
}
#endif
