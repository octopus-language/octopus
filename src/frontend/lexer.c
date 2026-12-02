#include "frontend/lexer.h"

#include "common/thread.h"

#include <string.h>

enum {
    CC_HSPACE      = 1u << 0,
    CC_DIGIT       = 1u << 1,
    CC_HEX         = 1u << 2,
    CC_IDENT_START = 1u << 3,
    CC_IDENT_CONT  = 1u << 4
};

#define CC_DEC_HEX (CC_DIGIT | CC_HEX | CC_IDENT_CONT)
#define CC_ID_HEX  (CC_HEX | CC_IDENT_START | CC_IDENT_CONT)
#define CC_ID_ONLY (CC_IDENT_START | CC_IDENT_CONT)

/* 256-byte character classification table (4 L1 cache lines). */
static const uint8_t OC_CHAR_CLASS[256] = {
    [' ']  = CC_HSPACE,
    ['\t'] = CC_HSPACE,
    ['\v'] = CC_HSPACE,
    ['\f'] = CC_HSPACE,

    ['0'] = CC_DEC_HEX, ['1'] = CC_DEC_HEX, ['2'] = CC_DEC_HEX, ['3'] = CC_DEC_HEX,
    ['4'] = CC_DEC_HEX, ['5'] = CC_DEC_HEX, ['6'] = CC_DEC_HEX, ['7'] = CC_DEC_HEX,
    ['8'] = CC_DEC_HEX, ['9'] = CC_DEC_HEX,

    ['A'] = CC_ID_HEX,  ['B'] = CC_ID_HEX,  ['C'] = CC_ID_HEX,
    ['D'] = CC_ID_HEX,  ['E'] = CC_ID_HEX,  ['F'] = CC_ID_HEX,
    ['G'] = CC_ID_ONLY, ['H'] = CC_ID_ONLY, ['I'] = CC_ID_ONLY, ['J'] = CC_ID_ONLY,
    ['K'] = CC_ID_ONLY, ['L'] = CC_ID_ONLY, ['M'] = CC_ID_ONLY, ['N'] = CC_ID_ONLY,
    ['O'] = CC_ID_ONLY, ['P'] = CC_ID_ONLY, ['Q'] = CC_ID_ONLY, ['R'] = CC_ID_ONLY,
    ['S'] = CC_ID_ONLY, ['T'] = CC_ID_ONLY, ['U'] = CC_ID_ONLY, ['V'] = CC_ID_ONLY,
    ['W'] = CC_ID_ONLY, ['X'] = CC_ID_ONLY, ['Y'] = CC_ID_ONLY, ['Z'] = CC_ID_ONLY,

    ['_'] = CC_ID_ONLY,

    ['a'] = CC_ID_HEX,  ['b'] = CC_ID_HEX,  ['c'] = CC_ID_HEX,
    ['d'] = CC_ID_HEX,  ['e'] = CC_ID_HEX,  ['f'] = CC_ID_HEX,
    ['g'] = CC_ID_ONLY, ['h'] = CC_ID_ONLY, ['i'] = CC_ID_ONLY, ['j'] = CC_ID_ONLY,
    ['k'] = CC_ID_ONLY, ['l'] = CC_ID_ONLY, ['m'] = CC_ID_ONLY, ['n'] = CC_ID_ONLY,
    ['o'] = CC_ID_ONLY, ['p'] = CC_ID_ONLY, ['q'] = CC_ID_ONLY, ['r'] = CC_ID_ONLY,
    ['s'] = CC_ID_ONLY, ['t'] = CC_ID_ONLY, ['u'] = CC_ID_ONLY, ['v'] = CC_ID_ONLY,
    ['w'] = CC_ID_ONLY, ['x'] = CC_ID_ONLY, ['y'] = CC_ID_ONLY, ['z'] = CC_ID_ONLY
};

#undef CC_DEC_HEX
#undef CC_ID_HEX
#undef CC_ID_ONLY

static inline bool is_hspace(char c) {
    return (OC_CHAR_CLASS[(unsigned char)c] & CC_HSPACE) != 0u;
}

static inline bool is_digit(char c) {
    return (OC_CHAR_CLASS[(unsigned char)c] & CC_DIGIT) != 0u;
}

static inline bool is_hex_digit(char c) {
    return (OC_CHAR_CLASS[(unsigned char)c] & CC_HEX) != 0u;
}

static inline bool is_ident_start(char c) {
    return (OC_CHAR_CLASS[(unsigned char)c] & CC_IDENT_START) != 0u;
}

static inline bool is_ident_cont(char c) {
    return (OC_CHAR_CLASS[(unsigned char)c] & CC_IDENT_CONT) != 0u;
}

static inline uint32_t hex_value(char c) {
    if (c >= '0' && c <= '9') return (uint32_t)(c - '0');
    if (c >= 'a' && c <= 'f') return (uint32_t)(c - 'a' + 10);
    return (uint32_t)(c - 'A' + 10);
}

static inline uint32_t ptr_offset(const OcLexer *lex, const char *p) {
    return (uint32_t)(p - lex->base);
}

static inline OcToken make_tok(OcTokenKind kind, uint32_t start, uint32_t end) {
    return (OcToken){ .kind = kind, .span = oc_span_make(start, end) };
}

static void report_error(OcLexer *lex, uint32_t start, uint32_t end, const char *msg) {
    if (lex->diag != NULL) {
        oc_diag_report(lex->diag, OC_DIAG_ERROR, lex->source, oc_span_make(start, end), "%s", msg);
    }
}

static void lexer_init_range(OcLexer *lex, const OcSourceFile *source, OcDiagEngine *diag,
                             uint32_t start_offset, uint32_t end_offset,
                             uint32_t paren_depth, uint32_t comment_depth,
                             uint32_t open_comment_start, bool last_was_newline,
                             bool is_chunk_mode) {
    OC_ASSERT(lex != NULL);
    OC_ASSERT(source != NULL);

    lex->source = source;
    lex->diag = diag;
    lex->base = source->content;
    lex->cur = source->content + start_offset;
    lex->end = source->content + end_offset;
    lex->paren_depth = paren_depth;
    lex->block_comment_depth = comment_depth;
    lex->open_comment_start = open_comment_start;
    lex->last_was_newline = last_was_newline;
    lex->emit_doc_comments = true;
    lex->is_chunk_mode = is_chunk_mode;
}

void oc_lexer_init(OcLexer *lexer, const OcSourceFile *source, OcDiagEngine *diag) {
    uint32_t start = 0;
    if (source->len >= 3u &&
        (unsigned char)source->content[0] == 0xEFu &&
        (unsigned char)source->content[1] == 0xBBu &&
        (unsigned char)source->content[2] == 0xBFu) {
        start = 3u;
    }
    lexer_init_range(lexer, source, diag, start, source->len, 0u, 0u, 0u, true, false);
}

/* Continues scanning an open nested block comment. Returns true if closed. */
static bool continue_block_comment(OcLexer *lex) {
    const char *p = lex->cur;
    const char *end = lex->end;
    uint32_t depth = lex->block_comment_depth;

    while (p < end && depth > 0u) {
        char c = *p++;
        if (c == '/' && p < end && *p == '*') {
            p++;
            depth++;
        } else if (c == '*' && p < end && *p == '/') {
            p++;
            depth--;
        }
    }

    lex->cur = p;
    lex->block_comment_depth = depth;

    if (depth > 0u) {
        if (!lex->is_chunk_mode) {
            report_error(lex, lex->open_comment_start, lex->open_comment_start + 2u,
                         "unterminated block comment");
            lex->block_comment_depth = 0u;
        }
        return false;
    }
    return true;
}

static bool lex_escape_sequence(OcLexer *lex, const char **p_io) {
    const char *p = *p_io;
    const char *end = lex->end;
    uint32_t esc_start = ptr_offset(lex, p - 1);

    if (p >= end) {
        report_error(lex, esc_start, ptr_offset(lex, p), "unterminated escape sequence");
        *p_io = p;
        return false;
    }

    char c = *p++;
    switch (c) {
        case 'n':
        case 'r':
        case 't':
        case '\\':
        case '"':
        case '\'':
        case '0':
            *p_io = p;
            return true;

        case 'x': {
            if (p + 1 >= end || !is_hex_digit(p[0]) || !is_hex_digit(p[1])) {
                report_error(lex, esc_start, ptr_offset(lex, p),
                             "invalid hexadecimal escape sequence (expected 2 hex digits)");
                *p_io = p;
                return false;
            }
            p += 2;
            *p_io = p;
            return true;
        }

        case 'u': {
            if (p >= end || *p != '{') {
                report_error(lex, esc_start, ptr_offset(lex, p),
                             "expected '{' after '\\u' escape");
                *p_io = p;
                return false;
            }
            p++;
            uint32_t digits = 0;
            uint32_t codepoint = 0;
            bool overflow = false;
            while (p < end && *p != '}' && *p != '\n' && *p != '\r') {
                if (!is_hex_digit(*p)) {
                    break;
                }
                char h = *p++;
                digits++;
                if (digits <= 6u) {
                    codepoint = (codepoint << 4u) | hex_value(h);
                } else {
                    overflow = true;
                }
            }
            if (p >= end || *p != '}') {
                report_error(lex, esc_start, ptr_offset(lex, p),
                             "unterminated unicode escape sequence (expected '}')");
                *p_io = p;
                return false;
            }
            p++;
            *p_io = p;
            if (digits == 0u || overflow || codepoint > 0x10FFFFu ||
                (codepoint >= 0xD800u && codepoint <= 0xDFFFu)) {
                report_error(lex, esc_start, ptr_offset(lex, p),
                             "invalid unicode scalar value in escape sequence");
                return false;
            }
            return true;
        }

        default:
            report_error(lex, esc_start, ptr_offset(lex, p), "unknown escape sequence");
            *p_io = p;
            return false;
    }
}

static inline uint32_t utf8_char_len(unsigned char lead) {
    if (lead < 0x80u) return 1u;
    if ((lead & 0xE0u) == 0xC0u) return 2u;
    if ((lead & 0xF0u) == 0xE0u) return 3u;
    if ((lead & 0xF8u) == 0xF0u) return 4u;
    return 1u;
}

static OcToken lex_string(OcLexer *lex, uint32_t start) {
    const char *p = lex->cur;
    const char *end = lex->end;
    bool had_error = false;

    while (p < end) {
        char c = *p;
        if (c == '"') {
            p++;
            lex->cur = p;
            return make_tok(had_error ? OC_TOK_ERROR : OC_TOK_STRING_LIT, start, ptr_offset(lex, p));
        }
        if (c == '\n' || c == '\r') {
            lex->cur = p;
            report_error(lex, start, ptr_offset(lex, p), "unterminated string literal");
            return make_tok(OC_TOK_ERROR, start, ptr_offset(lex, p));
        }
        if (c == '\\') {
            p++;
            if (!lex_escape_sequence(lex, &p)) {
                had_error = true;
            }
        } else {
            p++;
        }
    }

    lex->cur = p;
    report_error(lex, start, ptr_offset(lex, p), "unterminated string literal");
    return make_tok(OC_TOK_ERROR, start, ptr_offset(lex, p));
}

static OcToken lex_char(OcLexer *lex, uint32_t start) {
    const char *p = lex->cur;
    const char *end = lex->end;

    if (p >= end || *p == '\n' || *p == '\r') {
        lex->cur = p;
        report_error(lex, start, ptr_offset(lex, p), "unterminated character literal");
        return make_tok(OC_TOK_ERROR, start, ptr_offset(lex, p));
    }

    if (*p == '\'') {
        p++;
        lex->cur = p;
        report_error(lex, start, ptr_offset(lex, p), "empty character literal");
        return make_tok(OC_TOK_ERROR, start, ptr_offset(lex, p));
    }

    bool had_error = false;
    uint32_t char_count = 0;

    while (p < end) {
        char c = *p;
        if (c == '\'') {
            p++;
            lex->cur = p;
            if (char_count > 1u && !had_error) {
                report_error(lex, start, ptr_offset(lex, p),
                             "character literal may only contain a single character");
                had_error = true;
            }
            return make_tok(had_error ? OC_TOK_ERROR : OC_TOK_CHAR_LIT, start, ptr_offset(lex, p));
        }
        if (c == '\n' || c == '\r') {
            lex->cur = p;
            report_error(lex, start, ptr_offset(lex, p), "unterminated character literal");
            return make_tok(OC_TOK_ERROR, start, ptr_offset(lex, p));
        }
        if (c == '\\') {
            p++;
            if (!lex_escape_sequence(lex, &p)) {
                had_error = true;
            }
            char_count++;
        } else {
            uint32_t step = utf8_char_len((unsigned char)c);
            size_t remaining = (size_t)(end - p);
            p += (size_t)step <= remaining ? (size_t)step : remaining;
            char_count++;
        }
    }

    lex->cur = p;
    report_error(lex, start, ptr_offset(lex, p), "unterminated character literal");
    return make_tok(OC_TOK_ERROR, start, ptr_offset(lex, p));
}

static inline bool is_digit_for_base(char c, int base) {
    if (base == 2)  return c == '0' || c == '1';
    if (base == 8)  return c >= '0' && c <= '7';
    if (base == 10) return is_digit(c);
    return is_hex_digit(c);
}

static OcToken lex_prefixed_int(OcLexer *lex, uint32_t start, int base, const char *base_name) {
    const char *p = lex->cur;
    uint32_t digits = 0;
    bool prev_underscore = false;
    bool had_error = false;

    /* Sentinel-safe: stops at any non-ident-cont byte (including '\n' and '\0'). */
    while (is_ident_cont(*p)) {
        char c = *p++;
        if (c == '_') {
            prev_underscore = true;
        } else if (is_digit_for_base(c, base)) {
            digits++;
            prev_underscore = false;
        } else {
            had_error = true;
            prev_underscore = false;
        }
    }

    lex->cur = p;
    uint32_t end_off = ptr_offset(lex, p);

    if (had_error || digits == 0u) {
        if (lex->diag != NULL) {
            oc_diag_report(lex->diag, OC_DIAG_ERROR, lex->source,
                           oc_span_make(start, end_off),
                           "invalid %s integer literal", base_name);
        }
        return make_tok(OC_TOK_ERROR, start, end_off);
    }

    if (prev_underscore) {
        report_error(lex, start, end_off, "integer literal cannot end with '_'");
        return make_tok(OC_TOK_ERROR, start, end_off);
    }

    return make_tok(OC_TOK_INT_LIT, start, end_off);
}

static OcToken lex_number(OcLexer *lex, uint32_t start, char first_char) {
    const char *p = lex->cur;

    if (first_char == '0') {
        char prefix = *p;
        if (prefix == 'x' || prefix == 'X') {
            lex->cur = p + 1;
            return lex_prefixed_int(lex, start, 16, "hexadecimal");
        }
        if (prefix == 'b' || prefix == 'B') {
            lex->cur = p + 1;
            return lex_prefixed_int(lex, start, 2, "binary");
        }
        if (prefix == 'o' || prefix == 'O') {
            lex->cur = p + 1;
            return lex_prefixed_int(lex, start, 8, "octal");
        }
    }

    bool is_float = false;
    bool had_error = false;
    bool prev_underscore = false;

    /* Integer part (sentinel-safe: stops at non-digit/non-underscore). */
    for (;;) {
        char c = *p;
        if (is_digit(c)) {
            prev_underscore = false;
            p++;
        } else if (c == '_') {
            prev_underscore = true;
            p++;
        } else {
            break;
        }
    }

    if (prev_underscore) {
        report_error(lex, start, ptr_offset(lex, p), "number literal cannot end with '_'");
        had_error = true;
    }

    /* Fractional part: only consume '.' when followed by a digit (preserves 0..10 and 42.abs()). */
    if (*p == '.' && is_digit(p[1])) {
        is_float = true;
        p++;
        prev_underscore = false;
        for (;;) {
            char c = *p;
            if (is_digit(c)) {
                prev_underscore = false;
                p++;
            } else if (c == '_') {
                prev_underscore = true;
                p++;
            } else {
                break;
            }
        }
        if (prev_underscore && !had_error) {
            report_error(lex, start, ptr_offset(lex, p), "float literal cannot end with '_'");
            had_error = true;
        }
    }

    /* Exponent part: e/E [+/-] digits */
    if (*p == 'e' || *p == 'E') {
        is_float = true;
        p++;
        if (*p == '+' || *p == '-') {
            p++;
        }
        uint32_t exp_digits = 0;
        prev_underscore = false;
        for (;;) {
            char c = *p;
            if (is_digit(c)) {
                exp_digits++;
                prev_underscore = false;
                p++;
            } else if (c == '_') {
                prev_underscore = true;
                p++;
            } else {
                break;
            }
        }
        if (exp_digits == 0u && !had_error) {
            report_error(lex, start, ptr_offset(lex, p), "float exponent requires at least one digit");
            had_error = true;
        } else if (prev_underscore && !had_error) {
            report_error(lex, start, ptr_offset(lex, p), "float literal cannot end with '_'");
            had_error = true;
        }
    }

    /* Reject invalid trailing identifier characters attached to a number (e.g. 123abc). */
    if (is_ident_start(*p)) {
        while (is_ident_cont(*p)) {
            p++;
        }
        if (!had_error) {
            report_error(lex, start, ptr_offset(lex, p), "invalid suffix on numeric literal");
            had_error = true;
        }
    }

    lex->cur = p;
    OcTokenKind kind = had_error ? OC_TOK_ERROR : (is_float ? OC_TOK_FLOAT_LIT : OC_TOK_INT_LIT);
    return make_tok(kind, start, ptr_offset(lex, p));
}

static inline OcToken lex_next_inline(OcLexer *lex) {
    /* Resume an open block comment carried across a parallel chunk boundary. */
    if (lex->block_comment_depth > 0u) {
        if (!continue_block_comment(lex)) {
            uint32_t eof_off = ptr_offset(lex, lex->cur);
            if (!lex->is_chunk_mode) {
                lex->last_was_newline = false;
                return make_tok(OC_TOK_ERROR, lex->open_comment_start, eof_off);
            }
            return make_tok(OC_TOK_EOF, eof_off, eof_off);
        }
    }

    const char *p = lex->cur;
    const char *end = lex->end;

    for (;;) {
        if (p >= end) {
            lex->cur = p;
            uint32_t eof_off = ptr_offset(lex, p);
            return make_tok(OC_TOK_EOF, eof_off, eof_off);
        }

        const char *tok_start = p;
        char c = *p++;

        switch ((unsigned char)c) {
            /* Fast horizontal whitespace skip (sentinel-safe). */
            case ' ':
            case '\t':
            case '\v':
            case '\f':
                while (is_hspace(*p)) {
                    p++;
                }
                continue;

            /* Newlines (\n, \r\n, or lone \r). */
            case '\r':
                if (*p == '\n') {
                    p++;
                }
                /* fallthrough */
            case '\n':
                if (lex->paren_depth > 0u || lex->last_was_newline) {
                    continue;
                }
                lex->last_was_newline = true;
                lex->cur = p;
                return make_tok(OC_TOK_NEWLINE, ptr_offset(lex, tok_start), ptr_offset(lex, p));

            /* Identifiers & Keywords */
            case 'a': case 'b': case 'c': case 'd': case 'e': case 'f': case 'g':
            case 'h': case 'i': case 'j': case 'k': case 'l': case 'm': case 'n':
            case 'o': case 'p': case 'q': case 'r': case 's': case 't': case 'u':
            case 'v': case 'w': case 'x': case 'y': case 'z':
            case 'A': case 'B': case 'C': case 'D': case 'E': case 'F': case 'G':
            case 'H': case 'I': case 'J': case 'K': case 'L': case 'M': case 'N':
            case 'O': case 'P': case 'Q': case 'R': case 'S': case 'T': case 'U':
            case 'V': case 'W': case 'X': case 'Y': case 'Z':
            case '_': {
                while (is_ident_cont(*p)) {
                    p++;
                }
                lex->last_was_newline = false;
                lex->cur = p;
                OcTokenKind kind = oc_keyword_lookup(tok_start, (size_t)(p - tok_start));
                return make_tok(kind, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            }

            /* Numeric literals */
            case '0': case '1': case '2': case '3': case '4':
            case '5': case '6': case '7': case '8': case '9':
                lex->last_was_newline = false;
                lex->cur = p;
                return lex_number(lex, ptr_offset(lex, tok_start), c);

            /* String & char literals */
            case '"':
                lex->last_was_newline = false;
                lex->cur = p;
                return lex_string(lex, ptr_offset(lex, tok_start));

            case '\'':
                lex->last_was_newline = false;
                lex->cur = p;
                return lex_char(lex, ptr_offset(lex, tok_start));

            /* Comments & slash operators */
            case '/':
                if (*p == '/') {
                    p++;
                    bool is_doc = (*p == '/' && p[1] != '/');
                    while (*p != '\n' && *p != '\r' && *p != '\0') {
                        p++;
                    }
                    if (is_doc && lex->emit_doc_comments) {
                        lex->last_was_newline = false;
                        lex->cur = p;
                        return make_tok(OC_TOK_DOC_COMMENT,
                                        ptr_offset(lex, tok_start), ptr_offset(lex, p));
                    }
                    continue;
                }
                if (*p == '*') {
                    p++;
                    lex->cur = p;
                    lex->block_comment_depth = 1u;
                    lex->open_comment_start = ptr_offset(lex, tok_start);
                    if (!continue_block_comment(lex)) {
                        p = lex->cur;
                        if (lex->is_chunk_mode) {
                            return make_tok(OC_TOK_EOF, ptr_offset(lex, p), ptr_offset(lex, p));
                        }
                        lex->last_was_newline = false;
                        return make_tok(OC_TOK_ERROR, ptr_offset(lex, tok_start), ptr_offset(lex, p));
                    }
                    p = lex->cur;
                    continue;
                }
                lex->last_was_newline = false;
                if (*p == '=') {
                    p++;
                    lex->cur = p;
                    return make_tok(OC_TOK_SLASH_EQ, ptr_offset(lex, tok_start), ptr_offset(lex, p));
                }
                lex->cur = p;
                return make_tok(OC_TOK_SLASH, ptr_offset(lex, tok_start), ptr_offset(lex, p));

            /* Delimiters */
            case '(':
                lex->last_was_newline = false;
                lex->paren_depth++;
                lex->cur = p;
                return make_tok(OC_TOK_LPAREN, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            case ')':
                lex->last_was_newline = false;
                if (lex->paren_depth > 0u) lex->paren_depth--;
                lex->cur = p;
                return make_tok(OC_TOK_RPAREN, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            case '[':
                lex->last_was_newline = false;
                lex->paren_depth++;
                lex->cur = p;
                return make_tok(OC_TOK_LBRACKET, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            case ']':
                lex->last_was_newline = false;
                if (lex->paren_depth > 0u) lex->paren_depth--;
                lex->cur = p;
                return make_tok(OC_TOK_RBRACKET, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            case '{':
                lex->last_was_newline = false;
                lex->cur = p;
                return make_tok(OC_TOK_LBRACE, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            case '}':
                lex->last_was_newline = false;
                lex->cur = p;
                return make_tok(OC_TOK_RBRACE, ptr_offset(lex, tok_start), ptr_offset(lex, p));

            /* Single-char punctuation */
            case ',': lex->last_was_newline = false; lex->cur = p; return make_tok(OC_TOK_COMMA, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            case ':': lex->last_was_newline = false; lex->cur = p; return make_tok(OC_TOK_COLON, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            case ';': lex->last_was_newline = false; lex->cur = p; return make_tok(OC_TOK_SEMI, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            case '?': lex->last_was_newline = false; lex->cur = p; return make_tok(OC_TOK_QUESTION, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            case '@': lex->last_was_newline = false; lex->cur = p; return make_tok(OC_TOK_AT, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            case '~': lex->last_was_newline = false; lex->cur = p; return make_tok(OC_TOK_TILDE, ptr_offset(lex, tok_start), ptr_offset(lex, p));

            /* Multi-char operators & punctuation */
            case '.': {
                lex->last_was_newline = false;
                OcTokenKind k = OC_TOK_DOT;
                if (*p == '.') {
                    p++;
                    if (*p == '=') {
                        p++;
                        k = OC_TOK_DOT_DOT_EQ;
                    } else {
                        k = OC_TOK_DOT_DOT;
                    }
                } else if (*p == '*') {
                    p++;
                    k = OC_TOK_DOT_STAR;
                }
                lex->cur = p;
                return make_tok(k, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            }

            case '+': {
                lex->last_was_newline = false;
                OcTokenKind k = OC_TOK_PLUS;
                if (*p == '=') { p++; k = OC_TOK_PLUS_EQ; }
                else if (*p == '%') { p++; k = OC_TOK_PLUS_PERCENT; }
                lex->cur = p;
                return make_tok(k, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            }

            case '-': {
                lex->last_was_newline = false;
                OcTokenKind k = OC_TOK_MINUS;
                if (*p == '>') { p++; k = OC_TOK_ARROW; }
                else if (*p == '=') { p++; k = OC_TOK_MINUS_EQ; }
                else if (*p == '%') { p++; k = OC_TOK_MINUS_PERCENT; }
                lex->cur = p;
                return make_tok(k, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            }

            case '*': {
                lex->last_was_newline = false;
                OcTokenKind k = OC_TOK_STAR;
                if (*p == '=') { p++; k = OC_TOK_STAR_EQ; }
                else if (*p == '%') { p++; k = OC_TOK_STAR_PERCENT; }
                lex->cur = p;
                return make_tok(k, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            }

            case '%': {
                lex->last_was_newline = false;
                OcTokenKind k = OC_TOK_PERCENT;
                if (*p == '=') { p++; k = OC_TOK_PERCENT_EQ; }
                lex->cur = p;
                return make_tok(k, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            }

            case '&': {
                lex->last_was_newline = false;
                OcTokenKind k = OC_TOK_AMP;
                if (*p == '&') { p++; k = OC_TOK_AMP_AMP; }
                else if (*p == '=') { p++; k = OC_TOK_AMP_EQ; }
                lex->cur = p;
                return make_tok(k, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            }

            case '|': {
                lex->last_was_newline = false;
                OcTokenKind k = OC_TOK_PIPE;
                if (*p == '|') { p++; k = OC_TOK_PIPE_PIPE; }
                else if (*p == '=') { p++; k = OC_TOK_PIPE_EQ; }
                lex->cur = p;
                return make_tok(k, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            }

            case '^': {
                lex->last_was_newline = false;
                OcTokenKind k = OC_TOK_CARET;
                if (*p == '=') { p++; k = OC_TOK_CARET_EQ; }
                lex->cur = p;
                return make_tok(k, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            }

            case '!': {
                lex->last_was_newline = false;
                OcTokenKind k = OC_TOK_BANG;
                if (*p == '=') { p++; k = OC_TOK_BANG_EQ; }
                lex->cur = p;
                return make_tok(k, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            }

            case '=': {
                lex->last_was_newline = false;
                OcTokenKind k = OC_TOK_EQ;
                if (*p == '=') { p++; k = OC_TOK_EQ_EQ; }
                else if (*p == '>') { p++; k = OC_TOK_FAT_ARROW; }
                lex->cur = p;
                return make_tok(k, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            }

            case '<': {
                lex->last_was_newline = false;
                OcTokenKind k = OC_TOK_LT;
                if (*p == '<') {
                    p++;
                    if (*p == '=') { p++; k = OC_TOK_LT_LT_EQ; }
                    else { k = OC_TOK_LT_LT; }
                } else if (*p == '=') {
                    p++;
                    k = OC_TOK_LT_EQ;
                }
                lex->cur = p;
                return make_tok(k, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            }

            case '>': {
                lex->last_was_newline = false;
                OcTokenKind k = OC_TOK_GT;
                if (*p == '>') {
                    p++;
                    if (*p == '=') { p++; k = OC_TOK_GT_GT_EQ; }
                    else { k = OC_TOK_GT_GT; }
                } else if (*p == '=') {
                    p++;
                    k = OC_TOK_GT_EQ;
                }
                lex->cur = p;
                return make_tok(k, ptr_offset(lex, tok_start), ptr_offset(lex, p));
            }

            default: {
                lex->last_was_newline = false;
                lex->cur = p;
                uint32_t s = ptr_offset(lex, tok_start);
                uint32_t e = ptr_offset(lex, p);
                if (lex->diag != NULL) {
                    if ((unsigned char)c >= 0x20u && (unsigned char)c < 0x7Fu) {
                        oc_diag_report(lex->diag, OC_DIAG_ERROR, lex->source,
                                       oc_span_make(s, e), "unexpected character '%c'", c);
                    } else {
                        oc_diag_report(lex->diag, OC_DIAG_ERROR, lex->source,
                                       oc_span_make(s, e), "unexpected byte 0x%02X", (unsigned char)c);
                    }
                }
                return make_tok(OC_TOK_ERROR, s, e);
            }
        }
    }
}

OcToken oc_lexer_next(OcLexer *lexer) {
    OC_ASSERT(lexer != NULL);
    return lex_next_inline(lexer);
}

static bool tokenize_range_into(OcLexer *lexer, OcTokenList *out_list, bool include_eof) {
    size_t remaining = (size_t)(lexer->end - lexer->cur);
    size_t est = (remaining / 4u) + 16u;
    if (!oc_token_list_reserve(out_list, out_list->count + est)) {
        return false;
    }

    for (;;) {
        OcToken tok = lex_next_inline(lexer);
        if (tok.kind == OC_TOK_EOF) {
            if (include_eof) {
                return oc_token_list_push(out_list, tok);
            }
            return true;
        }
        if (!oc_token_list_push(out_list, tok)) {
            return false;
        }
    }
}

bool oc_lexer_tokenize_all(OcLexer *lexer, OcTokenList *out_list) {
    OC_ASSERT(lexer != NULL);
    OC_ASSERT(out_list != NULL);
    return tokenize_range_into(lexer, out_list, true);
}

/* --- Parallel Chunked Lexer --- */

typedef struct {
    const OcSourceFile *source;
    uint32_t start;
    uint32_t end;
    bool is_last_chunk;
    OcTokenList tokens;
    OcDiagEngine diag;
    uint32_t end_paren_depth;
    uint32_t end_comment_depth;
    uint32_t end_open_comment_start;
    bool end_last_was_newline;
    bool ok;
} OcLexChunk;

static void lex_chunk_run(OcLexChunk *chunk,
                          uint32_t init_paren_depth,
                          uint32_t init_comment_depth,
                          uint32_t init_open_comment_start,
                          bool init_last_was_newline) {
    chunk->tokens.count = 0;
    oc_diag_clear(&chunk->diag);

    OcLexer lex;
    lexer_init_range(&lex, chunk->source, &chunk->diag,
                     chunk->start, chunk->end,
                     init_paren_depth, init_comment_depth,
                     init_open_comment_start, init_last_was_newline,
                     !chunk->is_last_chunk);

    chunk->ok = tokenize_range_into(&lex, &chunk->tokens, false);
    chunk->end_paren_depth = lex.paren_depth;
    chunk->end_comment_depth = lex.block_comment_depth;
    chunk->end_open_comment_start = lex.open_comment_start;
    chunk->end_last_was_newline = lex.last_was_newline;
}

static void lex_chunk_worker(void *arg) {
    OcLexChunk *chunk = (OcLexChunk *)arg;
    lex_chunk_run(chunk, 0u, 0u, 0u, true);
}

bool oc_lexer_tokenize_parallel(const OcSourceFile *source, OcDiagEngine *diag,
                                OcTokenList *out_list, uint32_t thread_count) {
    OC_ASSERT(source != NULL);
    OC_ASSERT(out_list != NULL);

    uint32_t desired_threads = thread_count;
    if (desired_threads == 0u) {
        if (source->len < OC_LEXER_PARALLEL_THRESHOLD) {
            desired_threads = 1u;
        } else {
            desired_threads = oc_cpu_count();
        }
    }

    if (desired_threads <= 1u || source->len < 64u) {
        OcLexer lex;
        oc_lexer_init(&lex, source, diag);
        return oc_lexer_tokenize_all(&lex, out_list);
    }

    /* Cap chunks so every chunk is meaningful and thread count stays reasonable. */
    if (desired_threads > 64u) {
        desired_threads = 64u;
    }

    uint32_t start0 = 0;
    if (source->len >= 3u &&
        (unsigned char)source->content[0] == 0xEFu &&
        (unsigned char)source->content[1] == 0xBBu &&
        (unsigned char)source->content[2] == 0xBFu) {
        start0 = 3u;
    }

    /* Partition source at '\n' boundaries so line-bound loops stay sentinel-safe. */
    uint32_t bounds[65];
    uint32_t chunk_count = 0;
    bounds[0] = start0;

    uint32_t usable_len = source->len - start0;
    uint32_t target_step = usable_len / desired_threads;
    if (target_step == 0u) {
        target_step = 1u;
    }

    uint32_t cur_pos = start0;
    for (uint32_t i = 1u; i < desired_threads && cur_pos < source->len; i++) {
        uint32_t approx = start0 + i * target_step;
        if (approx <= cur_pos) {
            approx = cur_pos;
        }
        if (approx >= source->len) {
            break;
        }
        const char *nl = (const char *)memchr(source->content + approx, '\n',
                                              (size_t)(source->len - approx));
        if (nl == NULL) {
            break;
        }
        uint32_t split = (uint32_t)(nl - source->content) + 1u;
        if (split >= source->len) {
            break;
        }
        bounds[++chunk_count] = split;
        cur_pos = split;
    }
    bounds[++chunk_count] = source->len;

    if (chunk_count <= 1u) {
        OcLexer lex;
        oc_lexer_init(&lex, source, diag);
        return oc_lexer_tokenize_all(&lex, out_list);
    }

    OcLexChunk *chunks = (OcLexChunk *)calloc((size_t)chunk_count, sizeof(OcLexChunk));
    OcThread **threads = (OcThread **)calloc((size_t)chunk_count, sizeof(OcThread *));
    if (chunks == NULL || threads == NULL) {
        free(chunks);
        free(threads);
        return false;
    }

    for (uint32_t i = 0; i < chunk_count; i++) {
        chunks[i].source = source;
        chunks[i].start = bounds[i];
        chunks[i].end = bounds[i + 1u];
        chunks[i].is_last_chunk = (i + 1u == chunk_count);
        oc_token_list_init(&chunks[i].tokens);
        oc_diag_init(&chunks[i].diag);
    }

    /* Spawn workers for chunks 1..N-1 while the main thread lexes chunk 0. */
    for (uint32_t i = 1u; i < chunk_count; i++) {
        threads[i] = oc_thread_spawn(lex_chunk_worker, &chunks[i]);
        if (threads[i] == NULL) {
            /* Graceful fallback: run chunk inline if thread spawn fails. */
            lex_chunk_worker(&chunks[i]);
        }
    }
    lex_chunk_worker(&chunks[0]);

    for (uint32_t i = 1u; i < chunk_count; i++) {
        oc_thread_join(threads[i]);
    }
    free(threads);

    /* Validate boundary states and re-lex any chunk whose entry state differed. */
    bool all_ok = chunks[0].ok;
    for (uint32_t i = 1u; i < chunk_count && all_ok; i++) {
        const OcLexChunk *prev = &chunks[i - 1u];
        if (prev->end_paren_depth != 0u ||
            prev->end_comment_depth != 0u ||
            !prev->end_last_was_newline) {
            lex_chunk_run(&chunks[i],
                          prev->end_paren_depth,
                          prev->end_comment_depth,
                          prev->end_open_comment_start,
                          prev->end_last_was_newline);
        }
        if (!chunks[i].ok) {
            all_ok = false;
        }
    }

    /* Merge tokens and diagnostics in exact source order. */
    if (all_ok) {
        size_t total_tokens = 1u; /* +1 for trailing OC_TOK_EOF */
        for (uint32_t i = 0; i < chunk_count; i++) {
            total_tokens += chunks[i].tokens.count;
        }
        if (!oc_token_list_reserve(out_list, out_list->count + total_tokens)) {
            all_ok = false;
        } else {
            for (uint32_t i = 0; i < chunk_count; i++) {
                if (chunks[i].tokens.count > 0u) {
                    memcpy(out_list->items + out_list->count,
                           chunks[i].tokens.items,
                           chunks[i].tokens.count * sizeof(OcToken));
                    out_list->count += chunks[i].tokens.count;
                }
                if (diag != NULL && chunks[i].diag.count > 0u) {
                    oc_diag_append(diag, &chunks[i].diag);
                }
            }
            all_ok = oc_token_list_push(out_list, make_tok(OC_TOK_EOF, source->len, source->len));
        }
    }

    for (uint32_t i = 0; i < chunk_count; i++) {
        oc_token_list_free(&chunks[i].tokens);
        oc_diag_destroy(&chunks[i].diag);
    }
    free(chunks);

    return all_ok;
}
