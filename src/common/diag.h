#ifndef OC_COMMON_DIAG_H
#define OC_COMMON_DIAG_H

#include "common/arena.h"
#include "common/common.h"
#include "common/fs.h"
#include "common/str.h"

/* Half-open byte range [start, end) inside an OcSourceFile */
typedef struct {
    uint32_t start;
    uint32_t end;
} OcSpan;

static inline OcSpan oc_span_make(uint32_t start, uint32_t end) {
    return (OcSpan){ .start = start, .end = end >= start ? end : start };
}

static inline OcSpan oc_span_merge(OcSpan a, OcSpan b) {
    uint32_t start = a.start < b.start ? a.start : b.start;
    uint32_t end = a.end > b.end ? a.end : b.end;
    return (OcSpan){ .start = start, .end = end };
}

typedef enum {
    OC_DIAG_NOTE = 0,
    OC_DIAG_WARNING,
    OC_DIAG_ERROR
} OcDiagSeverity;

typedef struct {
    OcDiagSeverity severity;
    const OcSourceFile *source; /* May be NULL for non-source diagnostics */
    OcSpan span;
    const char *message;
} OcDiag;

typedef struct {
    OcArena arena;
    OcDiag *items;
    size_t count;
    size_t cap;
    size_t error_count;
    size_t warning_count;
} OcDiagEngine;

void oc_diag_init(OcDiagEngine *engine);
void oc_diag_destroy(OcDiagEngine *engine);
void oc_diag_clear(OcDiagEngine *engine);

void oc_diag_report(OcDiagEngine *engine, OcDiagSeverity severity,
                    const OcSourceFile *source, OcSpan span,
                    const char *fmt, ...);
void oc_diag_append(OcDiagEngine *dst, const OcDiagEngine *src);

bool oc_diag_has_errors(const OcDiagEngine *engine);

void oc_diag_format_one(const OcDiag *diag, OcStrBuf *out);
void oc_diag_print_all(const OcDiagEngine *engine, FILE *stream);

#endif /* OC_COMMON_DIAG_H */
