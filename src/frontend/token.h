#ifndef OC_FRONTEND_TOKEN_H
#define OC_FRONTEND_TOKEN_H

#include "common/common.h"
#include "common/diag.h"
#include "common/str.h"

typedef enum {
    /* Special */
    OC_TOK_EOF = 0,
    OC_TOK_ERROR,
    OC_TOK_NEWLINE,
    OC_TOK_DOC_COMMENT,

    /* Identifiers & Literals */
    OC_TOK_IDENT,
    OC_TOK_INT_LIT,
    OC_TOK_FLOAT_LIT,
    OC_TOK_CHAR_LIT,
    OC_TOK_STRING_LIT,

    /* Keywords: Declarations */
    OC_TOK_KW_FN,
    OC_TOK_KW_LET,
    OC_TOK_KW_VAR,
    OC_TOK_KW_CONST,
    OC_TOK_KW_STRUCT,
    OC_TOK_KW_ENUM,
    OC_TOK_KW_ERROR,
    OC_TOK_KW_TYPE,
    OC_TOK_KW_IMPORT,
    OC_TOK_KW_PUB,
    OC_TOK_KW_EXTERN,

    /* Keywords: Control Flow */
    OC_TOK_KW_IF,
    OC_TOK_KW_ELSE,
    OC_TOK_KW_MATCH,
    OC_TOK_KW_FOR,
    OC_TOK_KW_IN,
    OC_TOK_KW_WHILE,
    OC_TOK_KW_LOOP,
    OC_TOK_KW_BREAK,
    OC_TOK_KW_CONTINUE,
    OC_TOK_KW_RETURN,
    OC_TOK_KW_DEFER,
    OC_TOK_KW_ERRDEFER,
    OC_TOK_KW_WITH,

    /* Keywords: Types, Values & Operators */
    OC_TOK_KW_TRUE,
    OC_TOK_KW_FALSE,
    OC_TOK_KW_NULL,
    OC_TOK_KW_SELF,
    OC_TOK_KW_MUT,
    OC_TOK_KW_AS,
    OC_TOK_KW_TRY,
    OC_TOK_KW_CATCH,
    OC_TOK_KW_ORELSE,
    OC_TOK_KW_UNSAFE,
    OC_TOK_KW_COMPTIME,
    OC_TOK_KW_SIZEOF,
    OC_TOK_KW_ALIGNOF,
    OC_TOK_KW_AND,
    OC_TOK_KW_OR,
    OC_TOK_KW_NOT,
    OC_TOK_KW_ASSERT,
    OC_TOK_KW_UNREACHABLE,

    /* Delimiters */
    OC_TOK_LPAREN,        /* ( */
    OC_TOK_RPAREN,        /* ) */
    OC_TOK_LBRACKET,      /* [ */
    OC_TOK_RBRACKET,      /* ] */
    OC_TOK_LBRACE,        /* { */
    OC_TOK_RBRACE,        /* } */

    /* Punctuation */
    OC_TOK_COMMA,         /* , */
    OC_TOK_COLON,         /* : */
    OC_TOK_SEMI,          /* ; */
    OC_TOK_DOT,           /* . */
    OC_TOK_DOT_DOT,       /* .. */
    OC_TOK_DOT_DOT_EQ,    /* ..= */
    OC_TOK_DOT_STAR,      /* .* */
    OC_TOK_ARROW,         /* -> */
    OC_TOK_FAT_ARROW,     /* => */
    OC_TOK_QUESTION,      /* ? */
    OC_TOK_AT,            /* @ */

    /* Arithmetic & Wrapping */
    OC_TOK_PLUS,          /* + */
    OC_TOK_PLUS_EQ,       /* += */
    OC_TOK_PLUS_PERCENT,  /* +% */
    OC_TOK_MINUS,         /* - */
    OC_TOK_MINUS_EQ,      /* -= */
    OC_TOK_MINUS_PERCENT, /* -% */
    OC_TOK_STAR,          /* * */
    OC_TOK_STAR_EQ,       /* *= */
    OC_TOK_STAR_PERCENT,  /* *% */
    OC_TOK_SLASH,         /* / */
    OC_TOK_SLASH_EQ,      /* /= */
    OC_TOK_PERCENT,       /* % */
    OC_TOK_PERCENT_EQ,    /* %= */

    /* Bitwise, Logical & Comparison */
    OC_TOK_AMP,           /* & */
    OC_TOK_AMP_AMP,       /* && */
    OC_TOK_AMP_EQ,        /* &= */
    OC_TOK_PIPE,          /* | */
    OC_TOK_PIPE_PIPE,     /* || */
    OC_TOK_PIPE_EQ,       /* |= */
    OC_TOK_CARET,         /* ^ */
    OC_TOK_CARET_EQ,      /* ^= */
    OC_TOK_TILDE,         /* ~ */
    OC_TOK_BANG,          /* ! */
    OC_TOK_BANG_EQ,       /* != */
    OC_TOK_EQ,            /* = */
    OC_TOK_EQ_EQ,         /* == */
    OC_TOK_LT,            /* < */
    OC_TOK_LT_EQ,         /* <= */
    OC_TOK_LT_LT,         /* << */
    OC_TOK_LT_LT_EQ,      /* <<= */
    OC_TOK_GT,            /* > */
    OC_TOK_GT_EQ,         /* >= */
    OC_TOK_GT_GT,         /* >> */
    OC_TOK_GT_GT_EQ,      /* >>= */

    OC_TOK_COUNT
} OcTokenKind;

/* Compact 12-byte token (lexeme is sliced zero-copy from OcSourceFile via span). */
typedef struct {
    OcTokenKind kind;
    OcSpan span;
} OcToken;

typedef struct {
    OcToken *items;
    size_t count;
    size_t cap;
} OcTokenList;

static inline OcStr oc_token_lexeme(OcToken tok, const OcSourceFile *source) {
    OC_ASSERT(source != NULL);
    return oc_str_from_parts(source->content + tok.span.start,
                             (size_t)(tok.span.end - tok.span.start));
}

const char *oc_token_kind_name(OcTokenKind kind);
OcTokenKind oc_keyword_lookup(const char *data, size_t len);

void oc_token_list_init(OcTokenList *list);
void oc_token_list_free(OcTokenList *list);
bool oc_token_list_reserve(OcTokenList *list, size_t min_cap);
bool oc_token_list_push(OcTokenList *list, OcToken tok);

void oc_token_dump(const OcToken *tok, const OcSourceFile *source, FILE *stream);

#endif /* OC_FRONTEND_TOKEN_H */
