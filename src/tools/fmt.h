#ifndef OC_TOOLS_FMT_H
#define OC_TOOLS_FMT_H

#include "common/common.h"
#include "common/diag.h"
#include "common/fs.h"
#include "common/str.h"

/* Canonical layout: 4-space indentation, lines of at most 100 columns where a break is
 * possible, no semicolons, a trailing comma on every multi-line list. */
#define OC_FMT_MAX_WIDTH 100u
#define OC_FMT_INDENT_WIDTH 4u

typedef enum {
    OC_FMT_OK = 0,
    OC_FMT_PARSE_ERROR,   /* the source does not parse; the errors are in `diag` */
    OC_FMT_INTERNAL_ERROR /* the result failed the self-check; nothing should be written */
} OcFmtStatus;

/*
 * Formats `src` into `out` (cleared first). The program is printed from its AST with every
 * comment kept in order. Before returning OC_FMT_OK the result is parsed again and checked
 * to have the same AST and the same comments, so formatting never changes what a program
 * means.
 */
OcFmtStatus oc_fmt_source(const OcSourceFile *src, OcDiagEngine *diag, OcStrBuf *out);

/* CLI entry point for `oc fmt [--check | --stdout] <path>...` (`-` reads standard input). */
int oc_cmd_fmt(int argc, char **argv);

#endif /* OC_TOOLS_FMT_H */
