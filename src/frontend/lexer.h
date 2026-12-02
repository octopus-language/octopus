#ifndef OC_FRONTEND_LEXER_H
#define OC_FRONTEND_LEXER_H

#include "common/common.h"
#include "common/diag.h"
#include "common/fs.h"
#include "frontend/token.h"

/* Minimum file size in bytes before auto-parallel lexing spawns worker threads. */
#define OC_LEXER_PARALLEL_THRESHOLD ((uint32_t)(256u * 1024u))

typedef struct {
    const OcSourceFile *source;
    OcDiagEngine *diag;
    const char *base;
    const char *cur;
    const char *end;
    uint32_t paren_depth;          /* Tracks nesting inside (...) and [...] */
    uint32_t block_comment_depth;  /* Tracks nested block comment depth */
    uint32_t open_comment_start;   /* Start offset of outermost open block comment */
    bool last_was_newline;         /* Suppresses leading and duplicate newlines */
    bool emit_doc_comments;        /* Whether /// comments produce OC_TOK_DOC_COMMENT */
    bool is_chunk_mode;            /* Internal: defers unclosed comment error across chunks */
} OcLexer;

void oc_lexer_init(OcLexer *lexer, const OcSourceFile *source, OcDiagEngine *diag);

/* Reads and returns the next token (always ends with OC_TOK_EOF). */
OcToken oc_lexer_next(OcLexer *lexer);

/* Single-threaded tokenization into out_list, including trailing OC_TOK_EOF. */
bool oc_lexer_tokenize_all(OcLexer *lexer, OcTokenList *out_list);

/*
 * Multi-threaded tokenization into out_list, including trailing OC_TOK_EOF.
 * - thread_count == 0: auto-selects 1 thread for small files (< 256 KB),
 *                      or up to oc_cpu_count() threads for large files.
 * - thread_count >= 1: explicitly uses up to thread_count threads.
 * Produces a token stream and diagnostics identical to single-threaded lexing.
 */
bool oc_lexer_tokenize_parallel(const OcSourceFile *source, OcDiagEngine *diag,
                                OcTokenList *out_list, uint32_t thread_count);

#endif /* OC_FRONTEND_LEXER_H */
