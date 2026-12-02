#ifndef OC_TOOLS_FMT_H
#define OC_TOOLS_FMT_H

#include "common/common.h"
#include "common/str.h"

/*
 * Formats Octopus source code canonically (4-space indentation, clean spacing
 * around operators/punctuation/braces, comment preservation, normalized blank
 * lines and trailing newline) into `out`.
 */
void oc_format_source(OcStr src, OcStrBuf *out);

/* CLI entry point for `oc fmt [--write|-w|--check] <file.oct>` */
int oc_cmd_fmt(int argc, char **argv);

#endif /* OC_TOOLS_FMT_H */
