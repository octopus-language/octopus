#ifndef OC_FRONTEND_PARSER_H
#define OC_FRONTEND_PARSER_H

#include "common/common.h"
#include "common/diag.h"
#include "common/fs.h"
#include "frontend/ast.h"
#include "frontend/token.h"

/*
 * Parses a tokenized source file into an arena-allocated OcModule AST.
 * Returns true if parsing completed without errors; false if one or more
 * diagnostics were reported (partial AST may still be populated on recovery).
 */
bool oc_parse_module(const OcSourceFile *source, const OcTokenList *tokens,
                     OcDiagEngine *diag, OcModule *out_module);

#endif /* OC_FRONTEND_PARSER_H */
