#include "frontend/token.h"

#include <inttypes.h>
#include <string.h>

OcTokenKind oc_keyword_lookup(const char *s, size_t len) {
    switch (len) {
        case 2u:
            switch (s[0]) {
                case 'a': if (s[1] == 's') return OC_TOK_KW_AS; break;
                case 'f': if (s[1] == 'n') return OC_TOK_KW_FN; break;
                case 'i':
                    if (s[1] == 'f') return OC_TOK_KW_IF;
                    if (s[1] == 'n') return OC_TOK_KW_IN;
                    break;
                case 'o': if (s[1] == 'r') return OC_TOK_KW_OR; break;
                default: break;
            }
            return OC_TOK_IDENT;

        case 3u:
            switch (s[0]) {
                case 'a': if (memcmp(s + 1, "nd", 2u) == 0) return OC_TOK_KW_AND; break;
                case 'f': if (memcmp(s + 1, "or", 2u) == 0) return OC_TOK_KW_FOR; break;
                case 'l': if (memcmp(s + 1, "et", 2u) == 0) return OC_TOK_KW_LET; break;
                case 'm': if (memcmp(s + 1, "ut", 2u) == 0) return OC_TOK_KW_MUT; break;
                case 'n': if (memcmp(s + 1, "ot", 2u) == 0) return OC_TOK_KW_NOT; break;
                case 'p': if (memcmp(s + 1, "ub", 2u) == 0) return OC_TOK_KW_PUB; break;
                case 't': if (memcmp(s + 1, "ry", 2u) == 0) return OC_TOK_KW_TRY; break;
                case 'v': if (memcmp(s + 1, "ar", 2u) == 0) return OC_TOK_KW_VAR; break;
                default: break;
            }
            return OC_TOK_IDENT;

        case 4u:
            switch (s[0]) {
                case 'e':
                    if (memcmp(s + 1, "lse", 3u) == 0) return OC_TOK_KW_ELSE;
                    if (memcmp(s + 1, "num", 3u) == 0) return OC_TOK_KW_ENUM;
                    break;
                case 'l': if (memcmp(s + 1, "oop", 3u) == 0) return OC_TOK_KW_LOOP; break;
                case 'n': if (memcmp(s + 1, "ull", 3u) == 0) return OC_TOK_KW_NULL; break;
                case 's': if (memcmp(s + 1, "elf", 3u) == 0) return OC_TOK_KW_SELF; break;
                case 't':
                    if (memcmp(s + 1, "rue", 3u) == 0) return OC_TOK_KW_TRUE;
                    if (memcmp(s + 1, "ype", 3u) == 0) return OC_TOK_KW_TYPE;
                    break;
                case 'w':
                    if (memcmp(s + 1, "ith", 3u) == 0) return OC_TOK_KW_WITH;
                    break;
                default: break;
            }
            return OC_TOK_IDENT;

        case 5u:
            switch (s[0]) {
                case 'b': if (memcmp(s + 1, "reak", 4u) == 0) return OC_TOK_KW_BREAK; break;
                case 'c':
                    if (memcmp(s + 1, "atch", 4u) == 0) return OC_TOK_KW_CATCH;
                    if (memcmp(s + 1, "onst", 4u) == 0) return OC_TOK_KW_CONST;
                    break;
                case 'd': if (memcmp(s + 1, "efer", 4u) == 0) return OC_TOK_KW_DEFER; break;
                case 'e': if (memcmp(s + 1, "rror", 4u) == 0) return OC_TOK_KW_ERROR; break;
                case 'f': if (memcmp(s + 1, "alse", 4u) == 0) return OC_TOK_KW_FALSE; break;
                case 'm': if (memcmp(s + 1, "atch", 4u) == 0) return OC_TOK_KW_MATCH; break;
                case 'w': if (memcmp(s + 1, "hile", 4u) == 0) return OC_TOK_KW_WHILE; break;
                default: break;
            }
            return OC_TOK_IDENT;

        case 6u:
            switch (s[0]) {
                case 'e': if (memcmp(s + 1, "xtern", 5u) == 0) return OC_TOK_KW_EXTERN; break;
                case 'i': if (memcmp(s + 1, "mport", 5u) == 0) return OC_TOK_KW_IMPORT; break;
                case 'o': if (memcmp(s + 1, "relse", 5u) == 0) return OC_TOK_KW_ORELSE; break;
                case 'r': if (memcmp(s + 1, "eturn", 5u) == 0) return OC_TOK_KW_RETURN; break;
                case 's':
                    if (memcmp(s + 1, "izeof", 5u) == 0) return OC_TOK_KW_SIZEOF;
                    if (memcmp(s + 1, "truct", 5u) == 0) return OC_TOK_KW_STRUCT;
                    break;
                case 'u': if (memcmp(s + 1, "nsafe", 5u) == 0) return OC_TOK_KW_UNSAFE; break;
                case 'a': if (memcmp(s + 1, "ssert", 5u) == 0) return OC_TOK_KW_ASSERT; break;
                default: break;
            }
            return OC_TOK_IDENT;

        case 11u:
            if (memcmp(s, "unreachable", 11u) == 0) return OC_TOK_KW_UNREACHABLE;
            return OC_TOK_IDENT;

        case 7u:
            if (memcmp(s, "alignof", 7u) == 0) return OC_TOK_KW_ALIGNOF;
            return OC_TOK_IDENT;

        case 8u:
            if (s[0] == 'c' && memcmp(s + 1, "ontinue", 7u) == 0) return OC_TOK_KW_CONTINUE;
            if (s[0] == 'c' && memcmp(s + 1, "omptime", 7u) == 0) return OC_TOK_KW_COMPTIME;
            if (s[0] == 'e' && memcmp(s + 1, "rrdefer", 7u) == 0) return OC_TOK_KW_ERRDEFER;
            return OC_TOK_IDENT;

        default:
            return OC_TOK_IDENT;
    }
}

const char *oc_token_kind_name(OcTokenKind kind) {
    switch (kind) {
        case OC_TOK_EOF:           return "EOF";
        case OC_TOK_ERROR:         return "ERROR";
        case OC_TOK_NEWLINE:       return "NEWLINE";
        case OC_TOK_DOC_COMMENT:   return "DOC_COMMENT";

        case OC_TOK_IDENT:         return "IDENT";
        case OC_TOK_INT_LIT:       return "INT_LIT";
        case OC_TOK_FLOAT_LIT:     return "FLOAT_LIT";
        case OC_TOK_CHAR_LIT:      return "CHAR_LIT";
        case OC_TOK_STRING_LIT:    return "STRING_LIT";

        case OC_TOK_KW_FN:         return "KW_FN";
        case OC_TOK_KW_LET:        return "KW_LET";
        case OC_TOK_KW_VAR:        return "KW_VAR";
        case OC_TOK_KW_CONST:      return "KW_CONST";
        case OC_TOK_KW_STRUCT:     return "KW_STRUCT";
        case OC_TOK_KW_ENUM:       return "KW_ENUM";
        case OC_TOK_KW_ERROR:      return "KW_ERROR";
        case OC_TOK_KW_TYPE:       return "KW_TYPE";
        case OC_TOK_KW_IMPORT:     return "KW_IMPORT";
        case OC_TOK_KW_PUB:        return "KW_PUB";
        case OC_TOK_KW_EXTERN:     return "KW_EXTERN";

        case OC_TOK_KW_IF:         return "KW_IF";
        case OC_TOK_KW_ELSE:       return "KW_ELSE";
        case OC_TOK_KW_MATCH:      return "KW_MATCH";
        case OC_TOK_KW_FOR:        return "KW_FOR";
        case OC_TOK_KW_IN:         return "KW_IN";
        case OC_TOK_KW_WHILE:      return "KW_WHILE";
        case OC_TOK_KW_LOOP:       return "KW_LOOP";
        case OC_TOK_KW_BREAK:      return "KW_BREAK";
        case OC_TOK_KW_CONTINUE:   return "KW_CONTINUE";
        case OC_TOK_KW_RETURN:     return "KW_RETURN";
        case OC_TOK_KW_DEFER:      return "KW_DEFER";
        case OC_TOK_KW_ERRDEFER:   return "KW_ERRDEFER";
        case OC_TOK_KW_WITH:       return "KW_WITH";

        case OC_TOK_KW_TRUE:       return "KW_TRUE";
        case OC_TOK_KW_FALSE:      return "KW_FALSE";
        case OC_TOK_KW_NULL:       return "KW_NULL";
        case OC_TOK_KW_SELF:       return "KW_SELF";
        case OC_TOK_KW_MUT:        return "KW_MUT";
        case OC_TOK_KW_AS:         return "KW_AS";
        case OC_TOK_KW_TRY:        return "KW_TRY";
        case OC_TOK_KW_CATCH:      return "KW_CATCH";
        case OC_TOK_KW_ORELSE:     return "KW_ORELSE";
        case OC_TOK_KW_UNSAFE:     return "KW_UNSAFE";
        case OC_TOK_KW_COMPTIME:   return "KW_COMPTIME";
        case OC_TOK_KW_SIZEOF:     return "KW_SIZEOF";
        case OC_TOK_KW_ALIGNOF:    return "KW_ALIGNOF";
        case OC_TOK_KW_AND:        return "KW_AND";
        case OC_TOK_KW_OR:         return "KW_OR";
        case OC_TOK_KW_NOT:        return "KW_NOT";
        case OC_TOK_KW_ASSERT:     return "KW_ASSERT";
        case OC_TOK_KW_UNREACHABLE: return "KW_UNREACHABLE";

        case OC_TOK_LPAREN:        return "LPAREN";
        case OC_TOK_RPAREN:        return "RPAREN";
        case OC_TOK_LBRACKET:      return "LBRACKET";
        case OC_TOK_RBRACKET:      return "RBRACKET";
        case OC_TOK_LBRACE:        return "LBRACE";
        case OC_TOK_RBRACE:        return "RBRACE";

        case OC_TOK_COMMA:         return "COMMA";
        case OC_TOK_COLON:         return "COLON";
        case OC_TOK_SEMI:          return "SEMI";
        case OC_TOK_DOT:           return "DOT";
        case OC_TOK_DOT_DOT:       return "DOT_DOT";
        case OC_TOK_DOT_DOT_EQ:    return "DOT_DOT_EQ";
        case OC_TOK_DOT_STAR:      return "DOT_STAR";
        case OC_TOK_ARROW:         return "ARROW";
        case OC_TOK_FAT_ARROW:     return "FAT_ARROW";
        case OC_TOK_QUESTION:      return "QUESTION";
        case OC_TOK_AT:            return "AT";

        case OC_TOK_PLUS:          return "PLUS";
        case OC_TOK_PLUS_EQ:       return "PLUS_EQ";
        case OC_TOK_PLUS_PERCENT:  return "PLUS_PERCENT";
        case OC_TOK_MINUS:         return "MINUS";
        case OC_TOK_MINUS_EQ:      return "MINUS_EQ";
        case OC_TOK_MINUS_PERCENT: return "MINUS_PERCENT";
        case OC_TOK_STAR:          return "STAR";
        case OC_TOK_STAR_EQ:       return "STAR_EQ";
        case OC_TOK_STAR_PERCENT:  return "STAR_PERCENT";
        case OC_TOK_SLASH:         return "SLASH";
        case OC_TOK_SLASH_EQ:      return "SLASH_EQ";
        case OC_TOK_PERCENT:       return "PERCENT";
        case OC_TOK_PERCENT_EQ:    return "PERCENT_EQ";

        case OC_TOK_AMP:           return "AMP";
        case OC_TOK_AMP_AMP:       return "AMP_AMP";
        case OC_TOK_AMP_EQ:        return "AMP_EQ";
        case OC_TOK_PIPE:          return "PIPE";
        case OC_TOK_PIPE_PIPE:     return "PIPE_PIPE";
        case OC_TOK_PIPE_EQ:       return "PIPE_EQ";
        case OC_TOK_CARET:         return "CARET";
        case OC_TOK_CARET_EQ:      return "CARET_EQ";
        case OC_TOK_TILDE:         return "TILDE";
        case OC_TOK_BANG:          return "BANG";
        case OC_TOK_BANG_EQ:       return "BANG_EQ";
        case OC_TOK_EQ:            return "EQ";
        case OC_TOK_EQ_EQ:         return "EQ_EQ";
        case OC_TOK_LT:            return "LT";
        case OC_TOK_LT_EQ:         return "LT_EQ";
        case OC_TOK_LT_LT:         return "LT_LT";
        case OC_TOK_LT_LT_EQ:      return "LT_LT_EQ";
        case OC_TOK_GT:            return "GT";
        case OC_TOK_GT_EQ:         return "GT_EQ";
        case OC_TOK_GT_GT:         return "GT_GT";
        case OC_TOK_GT_GT_EQ:      return "GT_GT_EQ";

        case OC_TOK_COUNT:         break;
    }
    return "UNKNOWN";
}

void oc_token_list_init(OcTokenList *list) {
    OC_ASSERT(list != NULL);
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

void oc_token_list_free(OcTokenList *list) {
    if (list == NULL) {
        return;
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

bool oc_token_list_reserve(OcTokenList *list, size_t min_cap) {
    OC_ASSERT(list != NULL);
    if (min_cap <= list->cap) {
        return true;
    }
    size_t new_cap = list->cap == 0 ? 64u : list->cap;
    while (new_cap < min_cap) {
        if (new_cap > SIZE_MAX / 2u) {
            new_cap = min_cap;
            break;
        }
        new_cap *= 2u;
    }
    if (new_cap > SIZE_MAX / sizeof(OcToken)) {
        return false;
    }
    OcToken *new_items = (OcToken *)realloc(list->items, new_cap * sizeof(OcToken));
    if (new_items == NULL) {
        return false;
    }
    list->items = new_items;
    list->cap = new_cap;
    return true;
}

bool oc_token_list_push(OcTokenList *list, OcToken tok) {
    OC_ASSERT(list != NULL);
    if (list->count >= list->cap) {
        if (!oc_token_list_reserve(list, list->count + 1u)) {
            return false;
        }
    }
    list->items[list->count++] = tok;
    return true;
}

void oc_token_dump(const OcToken *tok, const OcSourceFile *source, FILE *stream) {
    OC_ASSERT(tok != NULL);
    OC_ASSERT(stream != NULL);

    if (source != NULL) {
        OcLineCol lc = oc_source_line_col(source, tok->span.start);
        fprintf(stream, "%4" PRIu32 ":%-3" PRIu32 " ", lc.line, lc.col);
    }

    const char *name = oc_token_kind_name(tok->kind);
    if (tok->kind == OC_TOK_NEWLINE) {
        fprintf(stream, "%-16s \"\\n\"\n", name);
    } else if (tok->kind == OC_TOK_EOF) {
        fprintf(stream, "%-16s \"\"\n", name);
    } else {
        OcStr lexeme = source != NULL ? oc_token_lexeme(*tok, source) : OC_STR_LIT("");
        fprintf(stream, "%-16s `" OC_STR_FMT "`\n", name, OC_STR_ARG(lexeme));
    }
}
