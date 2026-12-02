#include "common/diag.h"

#include <inttypes.h>
#include <stdarg.h>
#include <string.h>

static const char *severity_label(OcDiagSeverity severity) {
    switch (severity) {
        case OC_DIAG_NOTE:
            return "note";
        case OC_DIAG_WARNING:
            return "warning";
        case OC_DIAG_ERROR:
            return "error";
    }
    return "error";
}

void oc_diag_init(OcDiagEngine *engine) {
    OC_ASSERT(engine != NULL);
    oc_arena_init(&engine->arena, 4096u);
    engine->items = NULL;
    engine->count = 0;
    engine->cap = 0;
    engine->error_count = 0;
    engine->warning_count = 0;
}

void oc_diag_destroy(OcDiagEngine *engine) {
    if (engine == NULL) {
        return;
    }
    oc_arena_destroy(&engine->arena);
    free(engine->items);
    engine->items = NULL;
    engine->count = 0;
    engine->cap = 0;
    engine->error_count = 0;
    engine->warning_count = 0;
}

void oc_diag_clear(OcDiagEngine *engine) {
    OC_ASSERT(engine != NULL);
    oc_arena_reset(&engine->arena);
    engine->count = 0;
    engine->error_count = 0;
    engine->warning_count = 0;
}

static bool diag_reserve(OcDiagEngine *engine) {
    if (engine->count < engine->cap) {
        return true;
    }
    size_t new_cap = engine->cap == 0 ? 16u : engine->cap * 2u;
    OcDiag *new_items = (OcDiag *)realloc(engine->items, new_cap * sizeof(OcDiag));
    if (new_items == NULL) {
        return false;
    }
    engine->items = new_items;
    engine->cap = new_cap;
    return true;
}

void oc_diag_report(OcDiagEngine *engine, OcDiagSeverity severity,
                    const OcSourceFile *source, OcSpan span,
                    const char *fmt, ...) {
    OC_ASSERT(engine != NULL);
    OC_ASSERT(fmt != NULL);

    if (severity == OC_DIAG_ERROR) {
        engine->error_count++;
    } else if (severity == OC_DIAG_WARNING) {
        engine->warning_count++;
    }

    OcStrBuf msg;
    oc_strbuf_init(&msg);
    va_list args;
    va_start(args, fmt);
    bool ok = oc_strbuf_push_vfmt(&msg, fmt, args);
    va_end(args);

    const char *stored_msg = "out of memory while formatting diagnostic";
    if (ok) {
        char *copy = oc_arena_strdup_n(&engine->arena, msg.data, msg.len);
        if (copy != NULL) {
            stored_msg = copy;
        }
    }
    oc_strbuf_free(&msg);

    if (!diag_reserve(engine)) {
        return;
    }

    engine->items[engine->count++] = (OcDiag){
        .severity = severity,
        .source = source,
        .span = span,
        .message = stored_msg
    };
}

void oc_diag_append(OcDiagEngine *dst, const OcDiagEngine *src) {
    OC_ASSERT(dst != NULL);
    OC_ASSERT(src != NULL);

    for (size_t i = 0; i < src->count; i++) {
        const OcDiag *d = &src->items[i];
        oc_diag_report(dst, d->severity, d->source, d->span, "%s", d->message);
    }
}

bool oc_diag_has_errors(const OcDiagEngine *engine) {
    OC_ASSERT(engine != NULL);
    return engine->error_count > 0;
}

static uint32_t count_digits(uint32_t value) {
    uint32_t digits = 1;
    while (value >= 10u) {
        value /= 10u;
        digits++;
    }
    return digits;
}

void oc_diag_format_one(const OcDiag *diag, OcStrBuf *out) {
    OC_ASSERT(diag != NULL);
    OC_ASSERT(out != NULL);

    const char *label = severity_label(diag->severity);

    if (diag->source == NULL) {
        oc_strbuf_push_fmt(out, "%s: %s\n", label, diag->message);
        return;
    }

    OcLineCol start_lc = oc_source_line_col(diag->source, diag->span.start);
    oc_strbuf_push_fmt(out, "%s:%" PRIu32 ":%" PRIu32 ": %s: %s\n",
                       diag->source->path, start_lc.line, start_lc.col,
                       label, diag->message);

    OcStr line_text = oc_source_line_text(diag->source, start_lc.line);
    uint32_t gutter_width = count_digits(start_lc.line);
    if (gutter_width < 2u) {
        gutter_width = 2u;
    }

    /* Source line: " 12 | let x = 1;" */
    oc_strbuf_push_fmt(out, " %*" PRIu32 " | " OC_STR_FMT "\n",
                       (int)gutter_width, start_lc.line, OC_STR_ARG(line_text));

    /* Caret line: "    |         ^~~~" */
    oc_strbuf_push_char(out, ' ');
    for (uint32_t i = 0; i < gutter_width; i++) {
        oc_strbuf_push_char(out, ' ');
    }
    oc_strbuf_push_cstr(out, " | ");

    /* Preserve tabs up to start column so the caret aligns visually */
    size_t caret_col_idx = start_lc.col > 0 ? (size_t)(start_lc.col - 1u) : 0u;
    for (size_t i = 0; i < caret_col_idx; i++) {
        if (i < line_text.len && line_text.data[i] == '\t') {
            oc_strbuf_push_char(out, '\t');
        } else {
            oc_strbuf_push_char(out, ' ');
        }
    }

    /* Compute highlight length clamped to the current line */
    uint32_t raw_span_len = diag->span.end > diag->span.start
        ? (diag->span.end - diag->span.start)
        : 1u;
    size_t max_on_line = caret_col_idx < line_text.len
        ? (line_text.len - caret_col_idx)
        : 1u;
    size_t highlight_len = oc_min_size((size_t)raw_span_len, max_on_line);
    if (highlight_len == 0) {
        highlight_len = 1u;
    }

    oc_strbuf_push_char(out, '^');
    for (size_t i = 1u; i < highlight_len; i++) {
        oc_strbuf_push_char(out, '~');
    }
    oc_strbuf_push_char(out, '\n');
}

void oc_diag_print_all(const OcDiagEngine *engine, FILE *stream) {
    OC_ASSERT(engine != NULL);
    OC_ASSERT(stream != NULL);

    OcStrBuf buf;
    oc_strbuf_init(&buf);
    for (size_t i = 0; i < engine->count; i++) {
        oc_strbuf_clear(&buf);
        oc_diag_format_one(&engine->items[i], &buf);
        fwrite(oc_strbuf_cstr(&buf), 1u, buf.len, stream);
    }
    oc_strbuf_free(&buf);
}
