#include "frontend/parser.h"

#include <stdalign.h>
#include <stdio.h>
#include <string.h>

#define OC_PARSER_MAX_DEPTH 512u

/* Temporary growable buffer committed as a flat contiguous slice into OcArena. */
typedef struct {
    unsigned char *data;
    size_t count;
    size_t cap;
    size_t elem_size;
} OcTempBuf;

static void temp_init(OcTempBuf *b, size_t elem_size) {
    b->data = NULL;
    b->count = 0;
    b->cap = 0;
    b->elem_size = elem_size;
}

static void temp_free(OcTempBuf *b) {
    free(b->data);
    b->data = NULL;
    b->count = 0;
    b->cap = 0;
}

static bool temp_push(OcTempBuf *b, const void *elem) {
    if (b->count >= b->cap) {
        size_t new_cap = b->cap == 0 ? 8u : b->cap * 2u;
        if (new_cap < b->cap || new_cap > SIZE_MAX / b->elem_size) {
            return false;
        }
        unsigned char *new_data = (unsigned char *)realloc(b->data, new_cap * b->elem_size);
        if (new_data == NULL) {
            return false;
        }
        b->data = new_data;
        b->cap = new_cap;
    }
    memcpy(b->data + b->count * b->elem_size, elem, b->elem_size);
    b->count++;
    return true;
}

static void *temp_commit(OcTempBuf *b, OcArena *arena, size_t align, size_t *out_count) {
    *out_count = b->count;
    if (b->count == 0) {
        temp_free(b);
        return NULL;
    }
    void *dst = oc_arena_alloc_array(arena, b->count, b->elem_size, align);
    if (dst != NULL) {
        memcpy(dst, b->data, b->count * b->elem_size);
    }
    temp_free(b);
    return dst;
}

typedef struct {
    const OcSourceFile *source;
    const OcToken *tokens;
    size_t token_count;
    size_t pos;
    OcDiagEngine *diag;
    OcModule *mod;
    uint32_t depth;
    bool had_error;
    /* Labels of the loops enclosing the current position, innermost last: `break name`
     * names a label when `name` is one of these, and is a value otherwise */
    OcStr labels[64];
    size_t label_count;
    /* Statements a tuple destructuring adds after itself (see parse_tuple_binding) */
    OcStmt *pending_stmts[32];
    size_t pending_count;
    unsigned tuple_tmp_count;
    /* Function literals, lifted to hidden module-level functions (see parse_fn_literal) */
    OcTempBuf lifted_fns;
    unsigned fn_lit_count;
    OcStr synth_fn_name; /* set: parse_fn_item takes this name instead of reading one */
} OcParser;

/* --- Token Cursor Helpers --- */

static inline OcToken peek(const OcParser *p) {
    if (p->pos >= p->token_count) {
        return p->tokens[p->token_count - 1u];
    }
    return p->tokens[p->pos];
}

static inline OcToken peek_at(const OcParser *p, size_t offset) {
    if (offset >= p->token_count - p->pos) {
        return p->tokens[p->token_count - 1u];
    }
    return p->tokens[p->pos + offset];
}

static inline OcToken prev_tok(const OcParser *p) {
    return p->pos > 0 ? p->tokens[p->pos - 1u] : p->tokens[0];
}

static inline bool is_eof(const OcParser *p) {
    return peek(p).kind == OC_TOK_EOF;
}

static inline OcToken advance_tok(OcParser *p) {
    OcToken t = peek(p);
    if (p->pos + 1u < p->token_count) {
        p->pos++;
    }
    return t;
}

static inline bool match_tok(OcParser *p, OcTokenKind kind) {
    if (peek(p).kind == kind) {
        advance_tok(p);
        return true;
    }
    return false;
}

static inline void skip_newlines(OcParser *p) {
    while (peek(p).kind == OC_TOK_NEWLINE) {
        advance_tok(p);
    }
}

static inline void skip_terminators(OcParser *p) {
    while (peek(p).kind == OC_TOK_NEWLINE || peek(p).kind == OC_TOK_SEMI) {
        advance_tok(p);
    }
}

static inline OcStr tok_text(const OcParser *p, OcToken tok) {
    return oc_token_lexeme(tok, p->source);
}

static void error_at(OcParser *p, OcSpan span, const char *msg) {
    p->had_error = true;
    if (p->diag != NULL) {
        oc_diag_report(p->diag, OC_DIAG_ERROR, p->source, span, "%s", msg);
    }
}

static void error_expected(OcParser *p, const char *expected) {
    OcToken got = peek(p);
    p->had_error = true;
    if (p->diag != NULL) {
        if (got.kind == OC_TOK_EOF) {
            oc_diag_report(p->diag, OC_DIAG_ERROR, p->source, got.span,
                           "expected %s, found end of file", expected);
        } else if (got.kind == OC_TOK_NEWLINE) {
            oc_diag_report(p->diag, OC_DIAG_ERROR, p->source, got.span,
                           "expected %s, found newline", expected);
        } else {
            OcStr lex = tok_text(p, got);
            oc_diag_report(p->diag, OC_DIAG_ERROR, p->source, got.span,
                           "expected %s, found '" OC_STR_FMT "'", expected, OC_STR_ARG(lex));
        }
    }
}

static bool expect_tok(OcParser *p, OcTokenKind kind, const char *desc) {
    if (match_tok(p, kind)) {
        return true;
    }
    error_expected(p, desc);
    return false;
}

static bool expect_ident(OcParser *p, OcIdent *out) {
    OcToken t = peek(p);
    if (t.kind != OC_TOK_IDENT) {
        error_expected(p, "identifier");
        out->name = OC_STR_LIT("");
        out->span = t.span;
        return false;
    }
    advance_tok(p);
    out->name = tok_text(p, t);
    out->span = t.span;
    return true;
}

/* Expects statement termination: ';', NEWLINE, or lookahead '}' / EOF. */
static void expect_term(OcParser *p) {
    OcTokenKind k = peek(p).kind;
    if (k == OC_TOK_SEMI || k == OC_TOK_NEWLINE) {
        advance_tok(p);
        return;
    }
    if (k == OC_TOK_RBRACE || k == OC_TOK_EOF) {
        return;
    }
    error_expected(p, "newline or ';'");
}

static bool enter_depth(OcParser *p) {
    if (p->depth >= OC_PARSER_MAX_DEPTH) {
        error_at(p, peek(p).span, "maximum nesting depth exceeded");
        return false;
    }
    p->depth++;
    return true;
}

static void leave_depth(OcParser *p) {
    OC_ASSERT(p->depth > 0u);
    p->depth--;
}

/* --- Error Recovery Synchronization --- */

static bool is_stmt_sync_token(OcTokenKind k) {
    switch (k) {
        case OC_TOK_KW_LET:
        case OC_TOK_KW_VAR:
        case OC_TOK_KW_CONST:
        case OC_TOK_KW_RETURN:
        case OC_TOK_KW_DEFER:
        case OC_TOK_KW_ERRDEFER:
        case OC_TOK_KW_IF:
        case OC_TOK_KW_WHILE:
        case OC_TOK_KW_FOR:
        case OC_TOK_KW_LOOP:
        case OC_TOK_KW_MATCH:
        case OC_TOK_KW_BREAK:
        case OC_TOK_KW_CONTINUE:
        case OC_TOK_KW_UNSAFE:
        case OC_TOK_KW_WITH:
        case OC_TOK_KW_FN:
        case OC_TOK_KW_STRUCT:
        case OC_TOK_KW_ENUM:
        case OC_TOK_KW_ERROR:
        case OC_TOK_KW_TYPE:
        case OC_TOK_KW_IMPORT:
        case OC_TOK_KW_PUB:
        case OC_TOK_KW_EXTERN:
        case OC_TOK_RBRACE:
        case OC_TOK_EOF:
            return true;
        default:
            return false;
    }
}

static void synchronize_stmt(OcParser *p) {
    if (is_eof(p)) return;
    if (peek(p).kind != OC_TOK_RBRACE) {
        advance_tok(p);
    }
    while (!is_eof(p)) {
        OcTokenKind prev = prev_tok(p).kind;
        if (prev == OC_TOK_SEMI || prev == OC_TOK_NEWLINE) {
            return;
        }
        if (is_stmt_sync_token(peek(p).kind)) {
            return;
        }
        advance_tok(p);
    }
}

static void synchronize_item(OcParser *p) {
    if (is_eof(p)) return;
    advance_tok(p);
    while (!is_eof(p)) {
        switch (peek(p).kind) {
            case OC_TOK_KW_PUB:
            case OC_TOK_KW_IMPORT:
            case OC_TOK_KW_FN:
            case OC_TOK_KW_EXTERN:
            case OC_TOK_KW_STRUCT:
            case OC_TOK_KW_ENUM:
            case OC_TOK_KW_ERROR:
            case OC_TOK_KW_CONST:
            case OC_TOK_KW_VAR:
            case OC_TOK_KW_TYPE:
            case OC_TOK_AT:
            case OC_TOK_DOC_COMMENT:
                return;
            default:
                advance_tok(p);
                break;
        }
    }
}

/* --- Forward Declarations --- */

static OcTypeNode *parse_type(OcParser *p);
static OcTypeNode *parse_primary_type(OcParser *p);
static OcExpr *parse_expr_bp(OcParser *p, uint8_t min_bp, bool allow_struct_lit);
static OcStmt *parse_block(OcParser *p);
static OcStmt *parse_stmt(OcParser *p);
static OcItem *parse_fn_item(OcParser *p, bool is_pub, bool is_extern, OcStr abi, OcSpan start_span,
                             bool sig_only);
static OcStmt *parse_if_stmt(OcParser *p);
static OcStmt *parse_match_stmt(OcParser *p);
static OcStmt *parse_loop_stmt(OcParser *p, OcIdent label);
static OcStmt *alloc_stmt(OcParser *p, OcStmtKind kind, OcSpan span);
static bool at_stmt_end(const OcParser *p);

static bool is_primitive_value_type_name(OcStr s) {
    return oc_str_eq_cstr(s, "i8") || oc_str_eq_cstr(s, "i16") ||
           oc_str_eq_cstr(s, "i32") || oc_str_eq_cstr(s, "i64") ||
           oc_str_eq_cstr(s, "isize") || oc_str_eq_cstr(s, "u8") ||
           oc_str_eq_cstr(s, "u16") || oc_str_eq_cstr(s, "u32") ||
           oc_str_eq_cstr(s, "u64") || oc_str_eq_cstr(s, "usize") ||
           oc_str_eq_cstr(s, "bool");
}

static bool is_primitive_type_name(OcStr s) {
    return is_primitive_value_type_name(s) ||
           oc_str_eq_cstr(s, "f32") || oc_str_eq_cstr(s, "f64") ||
           oc_str_eq_cstr(s, "str") || oc_str_eq_cstr(s, "void") ||
           oc_str_eq_cstr(s, "noreturn") || oc_str_eq_cstr(s, "anyerror");
}

/* Looks ahead without consuming tokens to decide if the next generic argument must be
 * parsed as a type node (rather than an expression that sema can interpret as type or const). */
static bool looks_like_type_arg(const OcParser *p, bool in_type_pos) {
    OcToken t = peek(p);
    if (t.kind == OC_TOK_STAR || t.kind == OC_TOK_QUESTION || t.kind == OC_TOK_KW_FN) {
        return true;
    }
    if (t.kind == OC_TOK_KW_EXTERN && peek_at(p, 1u).kind == OC_TOK_STRING_LIT &&
        peek_at(p, 2u).kind == OC_TOK_KW_FN) {
        return true; /* extern "C" fn(...) */
    }
    if (t.kind == OC_TOK_LPAREN) {
        OcTokenKind k1 = peek_at(p, 1u).kind;
        if (k1 == OC_TOK_RPAREN) {
            return true; /* `()` unit tuple type */
        }
        /* Tuple type `(A, B)` / `(A,)`: top-level comma inside balanced parens */
        size_t depth = 1u;
        size_t off = 1u;
        while (depth > 0u) {
            OcTokenKind tk = peek_at(p, off).kind;
            if (tk == OC_TOK_EOF) return false;
            if (tk == OC_TOK_LPAREN || tk == OC_TOK_LBRACKET) depth++;
            else if (tk == OC_TOK_RPAREN || tk == OC_TOK_RBRACKET) depth--;
            else if (tk == OC_TOK_COMMA && depth == 1u) return true;
            off++;
        }
        return false;
    }
    if (t.kind == OC_TOK_LBRACKET) {
        OcTokenKind k1 = peek_at(p, 1u).kind;
        if (k1 == OC_TOK_RBRACKET || k1 == OC_TOK_STAR) {
            return true; /* []T, []mut T, [*]T, [*]mut T */
        }
        /* Scan past balanced `[ ... ]` to distinguish `[N]T` (array type) from `[a, b]` (array lit) */
        size_t depth = 1u;
        size_t off = 1u;
        while (depth > 0u) {
            OcTokenKind tk = peek_at(p, off).kind;
            if (tk == OC_TOK_EOF) return false;
            if (tk == OC_TOK_LBRACKET) depth++;
            else if (tk == OC_TOK_RBRACKET) depth--;
            off++;
        }
        OcTokenKind after = peek_at(p, off).kind;
        return after != OC_TOK_COMMA && after != OC_TOK_RBRACKET &&
               after != OC_TOK_RPAREN && after != OC_TOK_EOF;
    }
    if (t.kind == OC_TOK_BANG) {
        OcToken next = peek_at(p, 1u);
        if (next.kind == OC_TOK_KW_TRUE || next.kind == OC_TOK_KW_FALSE) {
            return false;
        }
        if (in_type_pos || next.kind == OC_TOK_STAR || next.kind == OC_TOK_QUESTION ||
            next.kind == OC_TOK_LBRACKET || next.kind == OC_TOK_KW_FN) {
            return true;
        }
        if (next.kind == OC_TOK_IDENT && is_primitive_type_name(tok_text(p, next))) {
            return true;
        }
        return false;
    }
    if (t.kind == OC_TOK_IDENT) {
        /* Detect `T ! E` error union types: `IDENT ('.' IDENT)* ('[' ... ']')? '!'` */
        size_t off = 1u;
        while (peek_at(p, off).kind == OC_TOK_DOT && peek_at(p, off + 1u).kind == OC_TOK_IDENT) {
            off += 2u;
        }
        if (peek_at(p, off).kind == OC_TOK_LBRACKET) {
            size_t depth = 1u;
            off++;
            while (depth > 0u) {
                OcTokenKind tk = peek_at(p, off).kind;
                if (tk == OC_TOK_EOF) return false;
                if (tk == OC_TOK_LBRACKET) depth++;
                else if (tk == OC_TOK_RBRACKET) depth--;
                off++;
            }
        }
        if (peek_at(p, off).kind == OC_TOK_BANG) {
            return true;
        }
    }
    return false;
}

static OcGenericArg parse_generic_arg(OcParser *p, bool in_type_pos) {
    OcSpan start_sp = peek(p).span;
    if (looks_like_type_arg(p, in_type_pos)) {
        OcTypeNode *tn = parse_type(p);
        return (OcGenericArg){
            .is_type = true,
            .type_node = tn,
            .expr_node = NULL,
            .span = tn != NULL ? tn->span : start_sp
        };
    }
    OcExpr *ex = parse_expr_bp(p, 1u, true);
    return (OcGenericArg){
        .is_type = false,
        .type_node = NULL,
        .expr_node = ex,
        .span = ex != NULL ? ex->span : start_sp
    };
}

static bool parse_generic_arg_list(OcParser *p, bool in_type_pos,
                                   OcGenericArg **out_args, size_t *out_count,
                                   OcSpan *out_end) {
    OcTempBuf args;
    temp_init(&args, sizeof(OcGenericArg));
    skip_newlines(p);
    if (peek(p).kind == OC_TOK_RBRACKET) {
        error_at(p, peek(p).span, "generic argument list cannot be empty");
        advance_tok(p);
        temp_free(&args);
        *out_args = NULL;
        *out_count = 0;
        if (out_end != NULL) *out_end = prev_tok(p).span;
        return false;
    }
    while (!is_eof(p) && peek(p).kind != OC_TOK_RBRACKET) {
        size_t before = p->pos;
        OcGenericArg ga = parse_generic_arg(p, in_type_pos);
        temp_push(&args, &ga);
        skip_newlines(p);
        if (!match_tok(p, OC_TOK_COMMA)) {
            break;
        }
        skip_newlines(p);
        if (p->pos == before) {
            break;
        }
    }
    expect_tok(p, OC_TOK_RBRACKET, "']'");
    if (out_end != NULL) *out_end = prev_tok(p).span;
    *out_args = (OcGenericArg *)temp_commit(
        &args, &p->mod->arena, _Alignof(OcGenericArg), out_count);
    return true;
}

static void parse_generic_params(OcParser *p, OcGenericParam **out_params, size_t *out_count) {
    *out_params = NULL;
    *out_count = 0;
    if (!match_tok(p, OC_TOK_LBRACKET)) {
        return;
    }
    OcTempBuf params;
    temp_init(&params, sizeof(OcGenericParam));
    skip_newlines(p);
    if (peek(p).kind == OC_TOK_RBRACKET) {
        error_at(p, peek(p).span, "generic parameter list cannot be empty");
        advance_tok(p);
        temp_free(&params);
        return;
    }
    while (!is_eof(p) && peek(p).kind != OC_TOK_RBRACKET) {
        OcToken first = peek(p);
        OcGenericParam gp = { 0 };
        if (match_tok(p, OC_TOK_KW_CONST)) {
            gp.kind = OC_GPARAM_CONST;
            if (!expect_ident(p, &gp.name)) break;
            expect_tok(p, OC_TOK_COLON, "':'");
            gp.value_type = parse_type(p);
            gp.span = oc_span_merge(first.span, gp.value_type != NULL ? gp.value_type->span : gp.name.span);
        } else {
            if (!expect_ident(p, &gp.name)) break;
            OcSpan end_sp = gp.name.span;
            if (match_tok(p, OC_TOK_COLON)) {
                OcToken nt = peek(p);
                if (nt.kind == OC_TOK_IDENT && is_primitive_value_type_name(tok_text(p, nt)) &&
                    peek_at(p, 1u).kind != OC_TOK_DOT && peek_at(p, 1u).kind != OC_TOK_LBRACKET) {
                    gp.kind = OC_GPARAM_CONST;
                    gp.value_type = parse_type(p);
                    if (gp.value_type != NULL) end_sp = gp.value_type->span;
                } else {
                    /* Interface bounds: `T: Ord`, `T: Hash + Eq`, `T: Iterator[i64]` */
                    gp.kind = OC_GPARAM_TYPE;
                    OcTempBuf bounds;
                    temp_init(&bounds, sizeof(OcTypeNode *));
                    do {
                        OcTypeNode *bt = parse_primary_type(p);
                        if (bt == NULL) break;
                        temp_push(&bounds, &bt);
                        end_sp = bt->span;
                    } while (match_tok(p, OC_TOK_PLUS));
                    gp.bounds = (OcTypeNode **)temp_commit(
                        &bounds, &p->mod->arena, _Alignof(OcTypeNode *), &gp.bound_count);
                }
            } else {
                gp.kind = OC_GPARAM_TYPE;
            }
            gp.span = oc_span_merge(first.span, end_sp);
        }
        temp_push(&params, &gp);
        skip_newlines(p);
        if (!match_tok(p, OC_TOK_COMMA)) {
            break;
        }
        skip_newlines(p);
    }
    expect_tok(p, OC_TOK_RBRACKET, "']'");
    *out_params = (OcGenericParam *)temp_commit(
        &params, &p->mod->arena, _Alignof(OcGenericParam), out_count);
}

static OcExpr *parse_expr(OcParser *p) {
    return parse_expr_bp(p, 1u, true);
}

static OcExpr *parse_expr_no_struct(OcParser *p) {
    return parse_expr_bp(p, 1u, false);
}

/* --- Type Parsing --- */

static OcTypeNode *alloc_type(OcParser *p, OcTypeKind kind, OcSpan span) {
    OcTypeNode *node = (OcTypeNode *)oc_arena_alloc_zero(&p->mod->arena, sizeof(OcTypeNode));
    OC_ASSERT(node != NULL);
    node->kind = kind;
    node->span = span;
    return node;
}

static OcTypeNode *parse_primary_type(OcParser *p) {
    if (!enter_depth(p)) {
        return NULL;
    }

    OcToken t = peek(p);
    OcTypeNode *res = NULL;

    if (t.kind == OC_TOK_QUESTION) {
        advance_tok(p);
        OcTypeNode *inner = parse_type(p);
        if (inner != NULL) {
            res = alloc_type(p, OC_TYPE_OPTIONAL, oc_span_merge(t.span, inner->span));
            res->as.optional.inner = inner;
        }
        leave_depth(p);
        return res;
    }

    /* `(A, B)` is a tuple type, `(A,)` a one-element tuple and `(A)` just `A` */
    if (t.kind == OC_TOK_LPAREN) {
        advance_tok(p);
        OcTempBuf elems;
        temp_init(&elems, sizeof(OcTypeNode *));
        bool trailing_comma = false;
        while (!is_eof(p) && peek(p).kind != OC_TOK_RPAREN) {
            OcTypeNode *e = parse_type(p);
            if (e == NULL) break;
            temp_push(&elems, &e);
            trailing_comma = match_tok(p, OC_TOK_COMMA);
            if (!trailing_comma) break;
        }
        expect_tok(p, OC_TOK_RPAREN, "')'");
        if (elems.count == 1u && !trailing_comma) {
            OcTypeNode *only = *(OcTypeNode **)elems.data;
            temp_free(&elems);
            leave_depth(p);
            return only;
        }
        res = alloc_type(p, OC_TYPE_TUPLE, oc_span_merge(t.span, prev_tok(p).span));
        res->as.tuple.elems = (OcTypeNode **)temp_commit(&elems, &p->mod->arena, _Alignof(OcTypeNode *),
                                                         &res->as.tuple.count);
        leave_depth(p);
        return res;
    }

    if (t.kind == OC_TOK_BANG) {
        advance_tok(p);
        OcTypeNode *ok = parse_type(p);
        if (ok != NULL) {
            res = alloc_type(p, OC_TYPE_ERROR_UNION, oc_span_merge(t.span, ok->span));
            res->as.error_union.ok_type = ok;
            res->as.error_union.err_type = NULL;
        }
        leave_depth(p);
        return res;
    }

    if (t.kind == OC_TOK_STAR) {
        advance_tok(p);
        bool is_mut = match_tok(p, OC_TOK_KW_MUT);
        OcTypeNode *elem = parse_type(p);
        if (elem != NULL) {
            res = alloc_type(p, OC_TYPE_PTR, oc_span_merge(t.span, elem->span));
            res->as.ptr.elem = elem;
            res->as.ptr.is_mut = is_mut;
        }
        leave_depth(p);
        return res;
    }

    if (t.kind == OC_TOK_LBRACKET) {
        advance_tok(p);
        if (match_tok(p, OC_TOK_RBRACKET)) {
            bool is_mut = match_tok(p, OC_TOK_KW_MUT);
            OcTypeNode *elem = parse_type(p);
            if (elem != NULL) {
                res = alloc_type(p, OC_TYPE_SLICE, oc_span_merge(t.span, elem->span));
                res->as.ptr.elem = elem;
                res->as.ptr.is_mut = is_mut;
            }
            leave_depth(p);
            return res;
        }
        if (match_tok(p, OC_TOK_STAR)) {
            expect_tok(p, OC_TOK_RBRACKET, "']'");
            bool is_mut = match_tok(p, OC_TOK_KW_MUT);
            OcTypeNode *elem = parse_type(p);
            if (elem != NULL) {
                res = alloc_type(p, OC_TYPE_MANY_PTR, oc_span_merge(t.span, elem->span));
                res->as.ptr.elem = elem;
                res->as.ptr.is_mut = is_mut;
            }
            leave_depth(p);
            return res;
        }
        OcExpr *len_expr = parse_expr(p);
        expect_tok(p, OC_TOK_RBRACKET, "']'");
        OcTypeNode *elem = parse_type(p);
        if (elem != NULL) {
            res = alloc_type(p, OC_TYPE_ARRAY, oc_span_merge(t.span, elem->span));
            res->as.array.len_expr = len_expr;
            res->as.array.elem = elem;
        }
        leave_depth(p);
        return res;
    }

    /* `extern "C" fn(...)`: a pointer to a function with the C calling convention */
    bool fn_c_abi = false;
    if (t.kind == OC_TOK_KW_EXTERN && peek_at(p, 1u).kind == OC_TOK_STRING_LIT &&
        peek_at(p, 2u).kind == OC_TOK_KW_FN) {
        advance_tok(p);
        OcToken abi_tok = advance_tok(p);
        if (!oc_str_eq_cstr(tok_text(p, abi_tok), "\"C\"")) {
            error_at(p, abi_tok.span, "only the \"C\" ABI is supported for function pointer types");
        }
        fn_c_abi = true;
        t = peek(p);
    }
    if (t.kind == OC_TOK_KW_FN) {
        advance_tok(p);
        expect_tok(p, OC_TOK_LPAREN, "'('");
        OcTempBuf params;
        temp_init(&params, sizeof(OcTypeNode *));
        while (!is_eof(p) && peek(p).kind != OC_TOK_RPAREN) {
            OcTypeNode *pt = parse_type(p);
            if (pt != NULL) {
                temp_push(&params, &pt);
            } else {
                break;
            }
            if (!match_tok(p, OC_TOK_COMMA)) {
                break;
            }
        }
        expect_tok(p, OC_TOK_RPAREN, "')'");
        OcTypeNode *ret = NULL;
        OcSpan end_span = prev_tok(p).span;
        if (match_tok(p, OC_TOK_ARROW)) {
            ret = parse_type(p);
            if (ret != NULL) {
                end_span = ret->span;
            }
        }
        res = alloc_type(p, OC_TYPE_FN, oc_span_merge(t.span, end_span));
        res->as.fn_type.params = (OcTypeNode **)temp_commit(
            &params, &p->mod->arena, _Alignof(OcTypeNode *), &res->as.fn_type.param_count);
        res->as.fn_type.ret_type = ret;
        res->as.fn_type.is_c_abi = fn_c_abi;
        leave_depth(p);
        return res;
    }

    if (t.kind == OC_TOK_IDENT && oc_str_eq_cstr(tok_text(p, t), "dyn") &&
        peek_at(p, 1u).kind == OC_TOK_IDENT) {
        /* `dyn Iface` (contextual keyword): an interface object, used behind a pointer */
        advance_tok(p);
        OcTypeNode *iface = parse_primary_type(p);
        if (iface != NULL) {
            res = alloc_type(p, OC_TYPE_DYN, oc_span_merge(t.span, iface->span));
            res->as.dyn_type.iface = iface;
        }
        leave_depth(p);
        return res;
    }

    if (t.kind == OC_TOK_IDENT) {
        OcTempBuf segs;
        temp_init(&segs, sizeof(OcIdent));
        OcIdent first;
        expect_ident(p, &first);
        temp_push(&segs, &first);
        OcSpan end_span = first.span;
        while (match_tok(p, OC_TOK_DOT)) {
            OcIdent seg;
            if (!expect_ident(p, &seg)) {
                break;
            }
            temp_push(&segs, &seg);
            end_span = seg.span;
        }
        if (match_tok(p, OC_TOK_LBRACKET)) {
            OcGenericArg *gargs = NULL;
            size_t garg_count = 0;
            parse_generic_arg_list(p, true, &gargs, &garg_count, &end_span);
            res = alloc_type(p, OC_TYPE_INSTANCE, oc_span_merge(first.span, end_span));
            res->as.instance.segments = (OcIdent *)temp_commit(
                &segs, &p->mod->arena, _Alignof(OcIdent), &res->as.instance.segment_count);
            res->as.instance.args = gargs;
            res->as.instance.arg_count = garg_count;
            leave_depth(p);
            return res;
        }
        res = alloc_type(p, OC_TYPE_NAMED, oc_span_merge(first.span, end_span));
        res->as.named.segments = (OcIdent *)temp_commit(
            &segs, &p->mod->arena, _Alignof(OcIdent), &res->as.named.segment_count);
        leave_depth(p);
        return res;
    }

    error_expected(p, "type");
    leave_depth(p);
    return NULL;
}

static OcTypeNode *parse_type(OcParser *p) {
    OcTypeNode *base = parse_primary_type(p);
    if (base == NULL) {
        return NULL;
    }
    /* Suffix error union: T ! ErrType */
    if (match_tok(p, OC_TOK_BANG)) {
        OcTypeNode *err_ty = parse_primary_type(p);
        if (err_ty == NULL) {
            return base;
        }
        OcTypeNode *eu = alloc_type(p, OC_TYPE_ERROR_UNION, oc_span_merge(base->span, err_ty->span));
        eu->as.error_union.ok_type = base;
        eu->as.error_union.err_type = err_ty;
        return eu;
    }
    return base;
}

/* --- Expression Parsing (Pratt Parser) --- */

enum {
    BP_NONE         = 0,
    BP_ORELSE_CATCH = 10,
    BP_LOG_OR       = 20,
    BP_LOG_AND      = 30,
    BP_CMP          = 40,
    BP_RANGE        = 50,
    BP_BIT_OR       = 60,
    BP_BIT_XOR      = 70,
    BP_BIT_AND      = 80,
    BP_SHIFT        = 90,
    BP_ADD          = 100,
    BP_MUL          = 110,
    BP_CAST         = 120,
    BP_UNARY        = 130
};

static uint8_t infix_bp(OcTokenKind k) {
    switch (k) {
        case OC_TOK_KW_ORELSE:
        case OC_TOK_KW_CATCH:
            return BP_ORELSE_CATCH;
        case OC_TOK_KW_OR:
        case OC_TOK_PIPE_PIPE:
            return BP_LOG_OR;
        case OC_TOK_KW_AND:
        case OC_TOK_AMP_AMP:
            return BP_LOG_AND;
        case OC_TOK_EQ_EQ:
        case OC_TOK_BANG_EQ:
        case OC_TOK_LT:
        case OC_TOK_LT_EQ:
        case OC_TOK_GT:
        case OC_TOK_GT_EQ:
            return BP_CMP;
        case OC_TOK_DOT_DOT:
        case OC_TOK_DOT_DOT_EQ:
            return BP_RANGE;
        case OC_TOK_PIPE:
            return BP_BIT_OR;
        case OC_TOK_CARET:
            return BP_BIT_XOR;
        case OC_TOK_AMP:
            return BP_BIT_AND;
        case OC_TOK_LT_LT:
        case OC_TOK_GT_GT:
            return BP_SHIFT;
        case OC_TOK_PLUS:
        case OC_TOK_MINUS:
        case OC_TOK_PLUS_PERCENT:
        case OC_TOK_MINUS_PERCENT:
            return BP_ADD;
        case OC_TOK_STAR:
        case OC_TOK_SLASH:
        case OC_TOK_PERCENT:
        case OC_TOK_STAR_PERCENT:
            return BP_MUL;
        case OC_TOK_KW_AS:
            return BP_CAST;
        default:
            return BP_NONE;
    }
}

static OcBinaryOp token_to_binop(OcTokenKind k) {
    switch (k) {
        case OC_TOK_PLUS:          return OC_BIN_ADD;
        case OC_TOK_MINUS:         return OC_BIN_SUB;
        case OC_TOK_STAR:          return OC_BIN_MUL;
        case OC_TOK_SLASH:         return OC_BIN_DIV;
        case OC_TOK_PERCENT:       return OC_BIN_MOD;
        case OC_TOK_PLUS_PERCENT:  return OC_BIN_WRAP_ADD;
        case OC_TOK_MINUS_PERCENT: return OC_BIN_WRAP_SUB;
        case OC_TOK_STAR_PERCENT:  return OC_BIN_WRAP_MUL;
        case OC_TOK_LT_LT:         return OC_BIN_SHL;
        case OC_TOK_GT_GT:         return OC_BIN_SHR;
        case OC_TOK_AMP:           return OC_BIN_BIT_AND;
        case OC_TOK_CARET:         return OC_BIN_BIT_XOR;
        case OC_TOK_PIPE:          return OC_BIN_BIT_OR;
        case OC_TOK_EQ_EQ:         return OC_BIN_EQ;
        case OC_TOK_BANG_EQ:       return OC_BIN_NEQ;
        case OC_TOK_LT:            return OC_BIN_LT;
        case OC_TOK_LT_EQ:         return OC_BIN_LE;
        case OC_TOK_GT:            return OC_BIN_GT;
        case OC_TOK_GT_EQ:         return OC_BIN_GE;
        case OC_TOK_KW_AND:
        case OC_TOK_AMP_AMP:       return OC_BIN_LOG_AND;
        case OC_TOK_KW_OR:
        case OC_TOK_PIPE_PIPE:     return OC_BIN_LOG_OR;
        default:
            OC_UNREACHABLE();
    }
}

static OcExpr *alloc_expr(OcParser *p, OcExprKind kind, OcSpan span) {
    OcExpr *node = (OcExpr *)oc_arena_alloc_zero(&p->mod->arena, sizeof(OcExpr));
    OC_ASSERT(node != NULL);
    node->kind = kind;
    node->span = span;
    return node;
}

/* Checks if the current `{` starts a struct literal: `{}` or `{ ident : ... }`. */
static bool looks_like_struct_lit_body(const OcParser *p) {
    if (peek(p).kind != OC_TOK_LBRACE) {
        return false;
    }
    size_t i = 1u;
    while (peek_at(p, i).kind == OC_TOK_NEWLINE) {
        i++;
    }
    OcTokenKind first = peek_at(p, i).kind;
    if (first == OC_TOK_RBRACE) {
        return true;
    }
    if (first == OC_TOK_IDENT && peek_at(p, i + 1u).kind == OC_TOK_COLON) {
        return true;
    }
    return false;
}

/* Converts an Ident or Field-chain expression (`a.b.Vec2`) into an OcTypeNode path. */
static bool collect_path_segments(const OcExpr *expr, OcTempBuf *out_segs) {
    if (expr->kind == OC_EXPR_IDENT) {
        return temp_push(out_segs, &expr->as.ident);
    }
    if (expr->kind == OC_EXPR_FIELD) {
        if (!collect_path_segments(expr->as.field.target, out_segs)) {
            return false;
        }
        return temp_push(out_segs, &expr->as.field.field);
    }
    return false;
}

static OcExpr *parse_struct_lit(OcParser *p, OcExpr *path_expr) {
    OcTempBuf segs;
    temp_init(&segs, sizeof(OcIdent));
    OcTypeNode *type_path = NULL;

    if (path_expr->kind == OC_EXPR_INDEX || path_expr->kind == OC_EXPR_GENERIC_INST) {
        const OcExpr *base = path_expr->kind == OC_EXPR_INDEX
            ? path_expr->as.index.target
            : path_expr->as.generic_inst.target;
        if (!collect_path_segments(base, &segs)) {
            temp_free(&segs);
            return path_expr;
        }
        type_path = alloc_type(p, OC_TYPE_INSTANCE, path_expr->span);
        type_path->as.instance.segments = (OcIdent *)temp_commit(
            &segs, &p->mod->arena, _Alignof(OcIdent), &type_path->as.instance.segment_count);
        if (path_expr->kind == OC_EXPR_INDEX) {
            OcGenericArg *ga = OC_ARENA_NEW(&p->mod->arena, OcGenericArg);
            OC_ASSERT(ga != NULL);
            *ga = (OcGenericArg){
                .is_type = false,
                .type_node = NULL,
                .expr_node = path_expr->as.index.index,
                .span = path_expr->as.index.index != NULL ? path_expr->as.index.index->span : path_expr->span
            };
            type_path->as.instance.args = ga;
            type_path->as.instance.arg_count = 1u;
        } else {
            type_path->as.instance.args = path_expr->as.generic_inst.args;
            type_path->as.instance.arg_count = path_expr->as.generic_inst.arg_count;
        }
    } else {
        if (!collect_path_segments(path_expr, &segs)) {
            temp_free(&segs);
            return path_expr;
        }
        type_path = alloc_type(p, OC_TYPE_NAMED, path_expr->span);
        type_path->as.named.segments = (OcIdent *)temp_commit(
            &segs, &p->mod->arena, _Alignof(OcIdent), &type_path->as.named.segment_count);
    }

    expect_tok(p, OC_TOK_LBRACE, "'{'");
    skip_newlines(p);

    OcTempBuf fields;
    temp_init(&fields, sizeof(OcFieldInit));

    while (!is_eof(p) && peek(p).kind != OC_TOK_RBRACE) {
        OcIdent fname;
        if (!expect_ident(p, &fname)) {
            synchronize_stmt(p);
            break;
        }
        expect_tok(p, OC_TOK_COLON, "':'");
        skip_newlines(p);
        OcExpr *fval = parse_expr(p);
        OcFieldInit init = {
            .name = fname,
            .value = fval,
            .span = oc_span_merge(fname.span, fval != NULL ? fval->span : fname.span)
        };
        temp_push(&fields, &init);

        if (match_tok(p, OC_TOK_COMMA)) {
            skip_newlines(p);
        } else if (peek(p).kind == OC_TOK_NEWLINE) {
            skip_newlines(p);
        } else {
            break;
        }
    }

    expect_tok(p, OC_TOK_RBRACE, "'}'");
    OcExpr *lit = alloc_expr(p, OC_EXPR_STRUCT_LIT,
                             oc_span_merge(path_expr->span, prev_tok(p).span));
    lit->as.struct_lit.type_path = type_path;
    lit->as.struct_lit.fields = (OcFieldInit *)temp_commit(
        &fields, &p->mod->arena, _Alignof(OcFieldInit), &lit->as.struct_lit.field_count);
    return lit;
}

static OcItem *parse_fn_item(OcParser *p, bool is_pub, bool is_extern, OcStr abi, OcSpan start_span,
                             bool sig_only);
/* `fn(x: i32) -> i32 { return x * 2 }`: a function literal. It captures nothing, so it is
 * lifted to a hidden module-level function and the expression names it. Its body sees the
 * module's items, not the enclosing function's locals. */
static OcExpr *parse_fn_literal(OcParser *p) {
    OcToken t = peek(p);
    char buf[48];
    int n = snprintf(buf, sizeof(buf), "__oc_fnlit_%u", p->fn_lit_count++);
    OC_ASSERT(n > 0 && (size_t)n < sizeof(buf));
    char *name = oc_arena_strdup_n(&p->mod->arena, buf, (size_t)n);
    OC_ASSERT(name != NULL);
    p->synth_fn_name = oc_str_from_parts(name, (size_t)n);

    /* `break` / `continue` labels of enclosing loops do not reach into the literal */
    size_t saved_labels = p->label_count;
    p->label_count = 0;
    OcItem *item = parse_fn_item(p, false, false, OC_STR_LIT(""), t.span, false);
    p->label_count = saved_labels;
    p->synth_fn_name = OC_STR_LIT("");
    if (item == NULL) return NULL;
    if (item->as.fn_decl.generic_param_count > 0) {
        error_at(p, item->span, "a function literal cannot have generic parameters");
    }
    temp_push(&p->lifted_fns, &item);

    OcExpr *e = alloc_expr(p, OC_EXPR_IDENT, item->span);
    e->as.ident.name = item->as.fn_decl.name.name;
    e->as.ident.span = t.span;
    return e;
}

static OcExpr *parse_prefix_expr(OcParser *p, bool allow_struct_lit) {
    OcToken t = peek(p);

    switch (t.kind) {
        case OC_TOK_INT_LIT: {
            advance_tok(p);
            OcExpr *e = alloc_expr(p, OC_EXPR_INT_LIT, t.span);
            e->as.lit_text = tok_text(p, t);
            return e;
        }
        case OC_TOK_FLOAT_LIT: {
            advance_tok(p);
            OcExpr *e = alloc_expr(p, OC_EXPR_FLOAT_LIT, t.span);
            e->as.lit_text = tok_text(p, t);
            return e;
        }
        case OC_TOK_CHAR_LIT: {
            advance_tok(p);
            OcExpr *e = alloc_expr(p, OC_EXPR_CHAR_LIT, t.span);
            e->as.lit_text = tok_text(p, t);
            return e;
        }
        case OC_TOK_STRING_LIT: {
            advance_tok(p);
            OcExpr *e = alloc_expr(p, OC_EXPR_STRING_LIT, t.span);
            e->as.lit_text = tok_text(p, t);
            return e;
        }
        case OC_TOK_KW_TRUE:
        case OC_TOK_KW_FALSE: {
            advance_tok(p);
            OcExpr *e = alloc_expr(p, OC_EXPR_BOOL_LIT, t.span);
            e->as.bool_val = (t.kind == OC_TOK_KW_TRUE);
            return e;
        }
        case OC_TOK_KW_NULL:
            advance_tok(p);
            return alloc_expr(p, OC_EXPR_NULL_LIT, t.span);

        case OC_TOK_KW_SELF:
            advance_tok(p);
            return alloc_expr(p, OC_EXPR_SELF, t.span);

        case OC_TOK_KW_IF:
        case OC_TOK_KW_MATCH:
        case OC_TOK_KW_LOOP:
        case OC_TOK_KW_UNSAFE:
        case OC_TOK_LBRACE: {
            /* Control flow used as a value. A bare `{` block is not accepted where a `{`
             * would start the body of an enclosing `if` / `while` / `for` / `match`. */
            if (t.kind == OC_TOK_LBRACE && !allow_struct_lit) {
                error_expected(p, "expression");
                return NULL;
            }
            OcStmt *st = NULL;
            OcIdent no_label = { .name = OC_STR_LIT(""), .span = t.span };
            if (t.kind == OC_TOK_KW_IF) {
                st = parse_if_stmt(p);
            } else if (t.kind == OC_TOK_KW_MATCH) {
                st = parse_match_stmt(p);
            } else if (t.kind == OC_TOK_KW_LOOP) {
                st = parse_loop_stmt(p, no_label);
            } else if (t.kind == OC_TOK_KW_UNSAFE) {
                advance_tok(p);
                OcStmt *body = parse_block(p);
                st = alloc_stmt(p, OC_STMT_UNSAFE, oc_span_merge(t.span, body != NULL ? body->span : t.span));
                st->as.unsafe_stmt.body = body;
            } else {
                st = parse_block(p);
            }
            if (st == NULL) return NULL;
            OcExpr *e = alloc_expr(p, OC_EXPR_STMT, st->span);
            e->as.stmt_expr.stmt = st;
            return e;
        }

        case OC_TOK_KW_UNREACHABLE:
            advance_tok(p);
            return alloc_expr(p, OC_EXPR_UNREACHABLE, t.span);

        case OC_TOK_KW_FN:
            if (peek_at(p, 1u).kind == OC_TOK_LPAREN || peek_at(p, 1u).kind == OC_TOK_LBRACKET) {
                return parse_fn_literal(p);
            }
            error_expected(p, "an expression ('fn' starts a function literal: 'fn(x: i32) -> i32 { ... }')");
            return NULL;

        case OC_TOK_IDENT: {
            /* Labeled `loop` used as a value: `let x = outer: loop { ... }` */
            if (peek_at(p, 1u).kind == OC_TOK_COLON && peek_at(p, 2u).kind == OC_TOK_KW_LOOP) {
                OcIdent label = { .name = tok_text(p, t), .span = t.span };
                advance_tok(p); /* label */
                advance_tok(p); /* ':' */
                OcStmt *st = parse_loop_stmt(p, label);
                if (st == NULL) return NULL;
                OcExpr *e = alloc_expr(p, OC_EXPR_STMT, oc_span_merge(t.span, st->span));
                e->as.stmt_expr.stmt = st;
                return e;
            }
            advance_tok(p);
            OcExpr *e = alloc_expr(p, OC_EXPR_IDENT, t.span);
            e->as.ident.name = tok_text(p, t);
            e->as.ident.span = t.span;
            return e;
        }

        case OC_TOK_KW_SIZEOF:
        case OC_TOK_KW_ALIGNOF: {
            advance_tok(p);
            expect_tok(p, OC_TOK_LPAREN, "'('");
            OcTypeNode *ty = parse_type(p);
            expect_tok(p, OC_TOK_RPAREN, "')'");
            OcExpr *e = alloc_expr(p, t.kind == OC_TOK_KW_SIZEOF ? OC_EXPR_SIZEOF : OC_EXPR_ALIGNOF,
                                   oc_span_merge(t.span, prev_tok(p).span));
            e->as.type_query.type_arg = ty;
            return e;
        }

        case OC_TOK_KW_COMPTIME: {
            advance_tok(p);
            OcExpr *inner = parse_expr_bp(p, BP_UNARY, allow_struct_lit);
            OcSpan end_sp = inner != NULL ? inner->span : t.span;
            OcExpr *e = alloc_expr(p, OC_EXPR_COMPTIME, oc_span_merge(t.span, end_sp));
            e->as.comptime_expr.expr = inner;
            return e;
        }

        case OC_TOK_AT: {
            advance_tok(p);
            OcIdent bname;
            expect_ident(p, &bname);
            expect_tok(p, OC_TOK_LPAREN, "'('");
            bool takes_type =
                oc_str_eq_cstr(bname.name, "type_name") ||
                oc_str_eq_cstr(bname.name, "field_count") ||
                oc_str_eq_cstr(bname.name, "has_field") ||
                oc_str_eq_cstr(bname.name, "field_offset") ||
                oc_str_eq_cstr(bname.name, "field_size") ||
                oc_str_eq_cstr(bname.name, "has_method") ||
                oc_str_eq_cstr(bname.name, "is_int") ||
                oc_str_eq_cstr(bname.name, "is_float") ||
                oc_str_eq_cstr(bname.name, "is_struct") ||
                oc_str_eq_cstr(bname.name, "is_enum") ||
                oc_str_eq_cstr(bname.name, "is_ptr") ||
                oc_str_eq_cstr(bname.name, "is_slice") ||
                oc_str_eq_cstr(bname.name, "needs_deinit") ||
                oc_str_eq_cstr(bname.name, "bit_cast");
            OcTypeNode *type_arg = NULL;
            OcTempBuf args;
            temp_init(&args, sizeof(OcExpr *));
            if (takes_type && peek(p).kind != OC_TOK_RPAREN) {
                type_arg = parse_type(p);
                if (match_tok(p, OC_TOK_COMMA)) {
                    while (!is_eof(p) && peek(p).kind != OC_TOK_RPAREN) {
                        OcExpr *arg = parse_expr(p);
                        if (arg != NULL) temp_push(&args, &arg);
                        else break;
                        if (!match_tok(p, OC_TOK_COMMA)) break;
                    }
                }
            } else {
                while (!is_eof(p) && peek(p).kind != OC_TOK_RPAREN) {
                    OcExpr *arg = parse_expr(p);
                    if (arg != NULL) temp_push(&args, &arg);
                    else break;
                    if (!match_tok(p, OC_TOK_COMMA)) break;
                }
            }
            expect_tok(p, OC_TOK_RPAREN, "')'");
            OcExpr *e = alloc_expr(p, OC_EXPR_BUILTIN, oc_span_merge(t.span, prev_tok(p).span));
            e->as.builtin.name = bname;
            e->as.builtin.type_arg = type_arg;
            e->as.builtin.args = (OcExpr **)temp_commit(
                &args, &p->mod->arena, _Alignof(OcExpr *), &e->as.builtin.arg_count);
            return e;
        }

        case OC_TOK_LPAREN: {
            advance_tok(p);
            skip_newlines(p);
            if (peek(p).kind == OC_TOK_RPAREN) {
                /* `()`: the empty tuple (`fmt.print("hi\n", ())`) */
                advance_tok(p);
                OcExpr *tup = alloc_expr(p, OC_EXPR_TUPLE, oc_span_merge(t.span, prev_tok(p).span));
                tup->as.array_lit.elems = NULL;
                tup->as.array_lit.elem_count = 0;
                return tup;
            }
            OcExpr *inner = parse_expr(p);
            skip_newlines(p);
            if (peek(p).kind == OC_TOK_COMMA) {
                /* A tuple: `(a, b)` or `(a,)` */
                OcTempBuf elems;
                temp_init(&elems, sizeof(OcExpr *));
                if (inner != NULL) temp_push(&elems, &inner);
                while (match_tok(p, OC_TOK_COMMA)) {
                    skip_newlines(p);
                    if (peek(p).kind == OC_TOK_RPAREN) break;
                    OcExpr *e = parse_expr(p);
                    if (e == NULL) break;
                    temp_push(&elems, &e);
                    skip_newlines(p);
                }
                expect_tok(p, OC_TOK_RPAREN, "')'");
                OcExpr *tup = alloc_expr(p, OC_EXPR_TUPLE, oc_span_merge(t.span, prev_tok(p).span));
                tup->as.array_lit.elems = (OcExpr **)temp_commit(&elems, &p->mod->arena, _Alignof(OcExpr *),
                                                                  &tup->as.array_lit.elem_count);
                return tup;
            }
            expect_tok(p, OC_TOK_RPAREN, "')'");
            OcExpr *e = alloc_expr(p, OC_EXPR_GROUP, oc_span_merge(t.span, prev_tok(p).span));
            e->as.group.inner = inner;
            return e;
        }

        case OC_TOK_LBRACKET: {
            advance_tok(p);
            OcTempBuf elems;
            temp_init(&elems, sizeof(OcExpr *));
            while (!is_eof(p) && peek(p).kind != OC_TOK_RBRACKET) {
                OcExpr *el = parse_expr(p);
                if (el != NULL) {
                    temp_push(&elems, &el);
                } else {
                    break;
                }
                if (elems.count == 1u && peek(p).kind == OC_TOK_SEMI) {
                    advance_tok(p);
                    OcExpr *count = parse_expr(p);
                    expect_tok(p, OC_TOK_RBRACKET, "']'");
                    OcExpr *rep = alloc_expr(p, OC_EXPR_ARRAY_REPEAT, oc_span_merge(t.span, prev_tok(p).span));
                    rep->as.array_repeat.value = el;
                    rep->as.array_repeat.count = count;
                    temp_free(&elems);
                    return rep;
                }
                if (!match_tok(p, OC_TOK_COMMA)) {
                    break;
                }
            }
            expect_tok(p, OC_TOK_RBRACKET, "']'");
            OcExpr *e = alloc_expr(p, OC_EXPR_ARRAY_LIT, oc_span_merge(t.span, prev_tok(p).span));
            e->as.array_lit.elems = (OcExpr **)temp_commit(
                &elems, &p->mod->arena, _Alignof(OcExpr *), &e->as.array_lit.elem_count);
            return e;
        }

        /* Prefix unary operators */
        case OC_TOK_MINUS:
        case OC_TOK_PLUS:
        case OC_TOK_TILDE:
        case OC_TOK_BANG:
        case OC_TOK_KW_NOT:
        case OC_TOK_AMP:
        case OC_TOK_KW_TRY: {
            advance_tok(p);
            OcUnaryOp op;
            switch (t.kind) {
                case OC_TOK_MINUS:  op = OC_UNARY_NEG; break;
                case OC_TOK_PLUS:   op = OC_UNARY_POS; break;
                case OC_TOK_TILDE:  op = OC_UNARY_BIT_NOT; break;
                case OC_TOK_BANG:
                case OC_TOK_KW_NOT: op = OC_UNARY_LOG_NOT; break;
                case OC_TOK_AMP:
                    op = match_tok(p, OC_TOK_KW_MUT) ? OC_UNARY_ADDR_MUT : OC_UNARY_ADDR;
                    break;
                case OC_TOK_KW_TRY: op = OC_UNARY_TRY; break;
                default: OC_UNREACHABLE();
            }
            OcExpr *operand = parse_expr_bp(p, BP_UNARY, allow_struct_lit);
            OcSpan end_span = operand != NULL ? operand->span : t.span;
            OcExpr *e = alloc_expr(p, OC_EXPR_UNARY, oc_span_merge(t.span, end_span));
            e->as.unary.op = op;
            e->as.unary.operand = operand;
            return e;
        }

        default:
            error_expected(p, "expression");
            return NULL;
    }
}

static OcExpr *parse_postfix(OcParser *p, OcExpr *lhs, bool allow_struct_lit) {
    for (;;) {
        /* Fluent '.' chaining across newlines: `obj\n.method()` */
        if (peek(p).kind == OC_TOK_NEWLINE && peek_at(p, 1u).kind == OC_TOK_DOT) {
            advance_tok(p);
        }

        OcToken t = peek(p);
        if (t.kind == OC_TOK_LPAREN) {
            advance_tok(p);
            OcTempBuf args;
            temp_init(&args, sizeof(OcExpr *));
            while (!is_eof(p) && peek(p).kind != OC_TOK_RPAREN) {
                OcExpr *arg = parse_expr(p);
                if (arg != NULL) {
                    temp_push(&args, &arg);
                } else {
                    break;
                }
                if (!match_tok(p, OC_TOK_COMMA)) {
                    break;
                }
            }
            expect_tok(p, OC_TOK_RPAREN, "')'");
            OcExpr *call = alloc_expr(p, OC_EXPR_CALL, oc_span_merge(lhs->span, prev_tok(p).span));
            call->as.call.callee = lhs;
            call->as.call.args = (OcExpr **)temp_commit(
                &args, &p->mod->arena, _Alignof(OcExpr *), &call->as.call.arg_count);
            lhs = call;
            continue;
        }

        if (t.kind == OC_TOK_LBRACKET) {
            advance_tok(p);
            skip_newlines(p);
            if (peek(p).kind == OC_TOK_DOT_DOT || peek(p).kind == OC_TOK_DOT_DOT_EQ) {
                /* `a[..]` / `a[..end]` */
                OcToken dots = advance_tok(p);
                OcExpr *end = NULL;
                if (peek(p).kind != OC_TOK_RBRACKET) {
                    end = parse_expr(p);
                }
                expect_tok(p, OC_TOK_RBRACKET, "']'");
                OcExpr *rng = alloc_expr(p, OC_EXPR_RANGE, oc_span_merge(dots.span, end != NULL ? end->span : dots.span));
                rng->as.range.start = NULL;
                rng->as.range.end = end;
                rng->as.range.inclusive = (dots.kind == OC_TOK_DOT_DOT_EQ);
                OcExpr *node = alloc_expr(p, OC_EXPR_INDEX, oc_span_merge(lhs->span, prev_tok(p).span));
                node->as.index.target = lhs;
                node->as.index.index = rng;
                lhs = node;
                continue;
            }
            OcGenericArg first_arg = parse_generic_arg(p, false);
            skip_newlines(p);
            if (!first_arg.is_type && peek(p).kind == OC_TOK_RBRACKET) {
                advance_tok(p);
                OcExpr *node = alloc_expr(p, OC_EXPR_INDEX, oc_span_merge(lhs->span, prev_tok(p).span));
                node->as.index.target = lhs;
                node->as.index.index = first_arg.expr_node;
                lhs = node;
                continue;
            }
            OcTempBuf gargs;
            temp_init(&gargs, sizeof(OcGenericArg));
            temp_push(&gargs, &first_arg);
            while (match_tok(p, OC_TOK_COMMA)) {
                skip_newlines(p);
                if (peek(p).kind == OC_TOK_RBRACKET) break;
                OcGenericArg next_arg = parse_generic_arg(p, false);
                temp_push(&gargs, &next_arg);
                skip_newlines(p);
            }
            expect_tok(p, OC_TOK_RBRACKET, "']'");
            OcExpr *node = alloc_expr(p, OC_EXPR_GENERIC_INST, oc_span_merge(lhs->span, prev_tok(p).span));
            node->as.generic_inst.target = lhs;
            node->as.generic_inst.args = (OcGenericArg *)temp_commit(
                &gargs, &p->mod->arena, _Alignof(OcGenericArg), &node->as.generic_inst.arg_count);
            lhs = node;
            continue;
        }

        if (t.kind == OC_TOK_DOT &&
            (peek_at(p, 1u).kind == OC_TOK_INT_LIT || peek_at(p, 1u).kind == OC_TOK_FLOAT_LIT)) {
            /* Tuple element: `t.0`; `t.0.1` lexes its indices as one float literal */
            advance_tok(p);
            OcToken nt = advance_tok(p);
            OcStr text = tok_text(p, nt);
            size_t start = 0;
            for (size_t k = 0; k <= text.len; k++) {
                if (k < text.len && text.data[k] != '.') continue;
                OcStr part = oc_str_slice(text, start, k);
                bool digits = part.len > 0u;
                for (size_t d = 0; d < part.len; d++) {
                    if (part.data[d] < '0' || part.data[d] > '9') digits = false;
                }
                if (!digits) {
                    oc_diag_report(p->diag, OC_DIAG_ERROR, p->source, nt.span,
                                   "expected a tuple element index after '.'");
                    break;
                }
                OcIdent field = { part, nt.span };
                OcExpr *node = alloc_expr(p, OC_EXPR_FIELD, oc_span_merge(lhs->span, nt.span));
                node->as.field.target = lhs;
                node->as.field.field = field;
                lhs = node;
                start = k + 1u;
            }
            continue;
        }

        if (t.kind == OC_TOK_DOT) {
            advance_tok(p);
            OcIdent field;
            expect_ident(p, &field);
            OcExpr *node = alloc_expr(p, OC_EXPR_FIELD, oc_span_merge(lhs->span, field.span));
            node->as.field.target = lhs;
            node->as.field.field = field;
            lhs = node;
            continue;
        }

        if (t.kind == OC_TOK_DOT_STAR) {
            advance_tok(p);
            OcExpr *node = alloc_expr(p, OC_EXPR_DEREF, oc_span_merge(lhs->span, t.span));
            node->as.deref.target = lhs;
            lhs = node;
            continue;
        }

        if (allow_struct_lit &&
            (lhs->kind == OC_EXPR_IDENT || lhs->kind == OC_EXPR_FIELD ||
             lhs->kind == OC_EXPR_INDEX || lhs->kind == OC_EXPR_GENERIC_INST) &&
            looks_like_struct_lit_body(p)) {
            OcExpr *lit = parse_struct_lit(p, lhs);
            if (lit == lhs) {
                break; /* `f().g {`: not a type path, so the `{` does not start a literal */
            }
            lhs = lit;
            continue;
        }

        break;
    }

    return lhs;
}

static OcExpr *parse_expr_bp(OcParser *p, uint8_t min_bp, bool allow_struct_lit) {
    if (!enter_depth(p)) {
        return NULL;
    }

    OcExpr *lhs = parse_prefix_expr(p, allow_struct_lit);
    if (lhs == NULL) {
        leave_depth(p);
        return NULL;
    }
    lhs = parse_postfix(p, lhs, allow_struct_lit);

    for (;;) {
        OcToken op_tok = peek(p);
        uint8_t bp = infix_bp(op_tok.kind);
        if (bp == BP_NONE || bp < min_bp) {
            break;
        }

        advance_tok(p);
        /* `a..` ends at a line break (an open range, valid only in slicing) */
        bool range_at_end = (op_tok.kind == OC_TOK_DOT_DOT || op_tok.kind == OC_TOK_DOT_DOT_EQ) &&
                            at_stmt_end(p);
        if (!range_at_end) skip_newlines(p);

        /* Cast: expr as Type */
        if (op_tok.kind == OC_TOK_KW_AS) {
            OcTypeNode *ty = parse_type(p);
            OcSpan end_span = ty != NULL ? ty->span : op_tok.span;
            OcExpr *node = alloc_expr(p, OC_EXPR_CAST, oc_span_merge(lhs->span, end_span));
            node->as.cast_expr.expr = lhs;
            node->as.cast_expr.target_type = ty;
            lhs = node;
            continue;
        }

        /* Range: start..end or start..=end (non-associative); `start..` only in slicing */
        if (op_tok.kind == OC_TOK_DOT_DOT || op_tok.kind == OC_TOK_DOT_DOT_EQ) {
            OcExpr *rhs = NULL;
            if (peek(p).kind != OC_TOK_RBRACKET && !at_stmt_end(p)) {
                rhs = parse_expr_bp(p, (uint8_t)(bp + 1u), allow_struct_lit);
            }
            OcSpan end_span = rhs != NULL ? rhs->span : op_tok.span;
            OcExpr *node = alloc_expr(p, OC_EXPR_RANGE, oc_span_merge(lhs->span, end_span));
            node->as.range.start = lhs;
            node->as.range.end = rhs;
            node->as.range.inclusive = (op_tok.kind == OC_TOK_DOT_DOT_EQ);
            lhs = node;
            if (peek(p).kind == OC_TOK_DOT_DOT || peek(p).kind == OC_TOK_DOT_DOT_EQ) {
                error_at(p, peek(p).span, "range operators cannot be chained");
            }
            continue;
        }

        /* Optional fallback: expr orelse fallback */
        if (op_tok.kind == OC_TOK_KW_ORELSE) {
            OcExpr *rhs = parse_expr_bp(p, (uint8_t)(bp + 1u), allow_struct_lit);
            OcSpan end_span = rhs != NULL ? rhs->span : op_tok.span;
            OcExpr *node = alloc_expr(p, OC_EXPR_ORELSE, oc_span_merge(lhs->span, end_span));
            node->as.orelse_expr.lhs = lhs;
            node->as.orelse_expr.fallback = rhs;
            lhs = node;
            continue;
        }

        /* Error handler: expr catch [|err|] (block | expr) */
        if (op_tok.kind == OC_TOK_KW_CATCH) {
            bool has_binding = false;
            OcIdent binding = { .name = OC_STR_LIT(""), .span = op_tok.span };
            if (match_tok(p, OC_TOK_PIPE)) {
                has_binding = expect_ident(p, &binding);
                expect_tok(p, OC_TOK_PIPE, "'|'");
                skip_newlines(p);
            }
            OcStmt *handler_block = NULL;
            OcExpr *handler_expr = NULL;
            OcSpan end_span = op_tok.span;
            if (peek(p).kind == OC_TOK_LBRACE) {
                handler_block = parse_block(p);
                if (handler_block != NULL) end_span = handler_block->span;
            } else {
                handler_expr = parse_expr_bp(p, (uint8_t)(bp + 1u), allow_struct_lit);
                if (handler_expr != NULL) end_span = handler_expr->span;
            }
            OcExpr *node = alloc_expr(p, OC_EXPR_CATCH, oc_span_merge(lhs->span, end_span));
            node->as.catch_expr.lhs = lhs;
            node->as.catch_expr.has_binding = has_binding;
            node->as.catch_expr.err_binding = binding;
            node->as.catch_expr.handler_block = handler_block;
            node->as.catch_expr.handler_expr = handler_expr;
            lhs = node;
            continue;
        }

        /* Standard binary operator */
        OcExpr *rhs = parse_expr_bp(p, (uint8_t)(bp + 1u), allow_struct_lit);
        OcSpan end_span = rhs != NULL ? rhs->span : op_tok.span;
        OcExpr *bin = alloc_expr(p, OC_EXPR_BINARY, oc_span_merge(lhs->span, end_span));
        bin->as.binary.op = token_to_binop(op_tok.kind);
        bin->as.binary.lhs = lhs;
        bin->as.binary.rhs = rhs;
        lhs = bin;

        /* Comparisons are non-associative (reject `a < b < c`). */
        if (bp == BP_CMP && infix_bp(peek(p).kind) == BP_CMP) {
            error_at(p, peek(p).span, "comparison operators cannot be chained");
        }
    }

    leave_depth(p);
    return lhs;
}

/* --- Pattern Parsing (for match) --- */

static OcPattern *parse_pattern(OcParser *p) {
    OcToken t = peek(p);
    OcPattern *pat = (OcPattern *)oc_arena_alloc_zero(&p->mod->arena, sizeof(OcPattern));
    OC_ASSERT(pat != NULL);

    /* Literal patterns (including negative numeric literals like `-1`) */
    if (t.kind == OC_TOK_INT_LIT || t.kind == OC_TOK_FLOAT_LIT ||
        t.kind == OC_TOK_CHAR_LIT || t.kind == OC_TOK_STRING_LIT ||
        t.kind == OC_TOK_KW_TRUE || t.kind == OC_TOK_KW_FALSE ||
        t.kind == OC_TOK_KW_NULL || t.kind == OC_TOK_MINUS) {
        OcExpr *lit = parse_prefix_expr(p, false);
        pat->kind = OC_PAT_LIT;
        pat->span = lit != NULL ? lit->span : t.span;
        pat->as.lit_expr = lit;
        return pat;
    }

    if (t.kind == OC_TOK_IDENT) {
        OcStr lex = tok_text(p, t);
        if (oc_str_eq_cstr(lex, "_")) {
            advance_tok(p);
            pat->kind = OC_PAT_WILDCARD;
            pat->span = t.span;
            return pat;
        }

        OcTempBuf segs;
        temp_init(&segs, sizeof(OcIdent));
        OcIdent first;
        expect_ident(p, &first);
        temp_push(&segs, &first);
        OcSpan end_span = first.span;
        OcGenericArg *pat_gargs = NULL;
        size_t pat_garg_count = 0;

        if (match_tok(p, OC_TOK_LBRACKET)) {
            parse_generic_arg_list(p, true, &pat_gargs, &pat_garg_count, &end_span);
        }

        while (match_tok(p, OC_TOK_DOT)) {
            OcIdent seg;
            if (!expect_ident(p, &seg)) {
                break;
            }
            temp_push(&segs, &seg);
            end_span = seg.span;
            if (pat_gargs == NULL && match_tok(p, OC_TOK_LBRACKET)) {
                parse_generic_arg_list(p, true, &pat_gargs, &pat_garg_count, &end_span);
            }
        }

        OcTempBuf bindings;
        temp_init(&bindings, sizeof(OcIdent));
        if (match_tok(p, OC_TOK_LPAREN)) {
            while (!is_eof(p) && peek(p).kind != OC_TOK_RPAREN) {
                OcIdent b;
                if (!expect_ident(p, &b)) {
                    break;
                }
                temp_push(&bindings, &b);
                if (!match_tok(p, OC_TOK_COMMA)) {
                    break;
                }
            }
            expect_tok(p, OC_TOK_RPAREN, "')'");
            end_span = prev_tok(p).span;
        }

        pat->kind = OC_PAT_PATH;
        pat->span = oc_span_merge(first.span, end_span);
        pat->as.path.segments = (OcIdent *)temp_commit(
            &segs, &p->mod->arena, _Alignof(OcIdent), &pat->as.path.segment_count);
        pat->as.path.generic_args = pat_gargs;
        pat->as.path.generic_arg_count = pat_garg_count;
        pat->as.path.bindings = (OcIdent *)temp_commit(
            &bindings, &p->mod->arena, _Alignof(OcIdent), &pat->as.path.binding_count);
        return pat;
    }

    error_expected(p, "pattern");
    pat->kind = OC_PAT_WILDCARD;
    pat->span = t.span;
    return pat;
}

/* --- Statement Parsing --- */

static OcStmt *alloc_stmt(OcParser *p, OcStmtKind kind, OcSpan span) {
    OcStmt *node = (OcStmt *)oc_arena_alloc_zero(&p->mod->arena, sizeof(OcStmt));
    OC_ASSERT(node != NULL);
    node->kind = kind;
    node->span = span;
    return node;
}

static bool token_to_assign_op(OcTokenKind k, OcAssignOp *out) {
    switch (k) {
        case OC_TOK_EQ:         *out = OC_ASSIGN_EQ; return true;
        case OC_TOK_PLUS_EQ:    *out = OC_ASSIGN_ADD; return true;
        case OC_TOK_MINUS_EQ:   *out = OC_ASSIGN_SUB; return true;
        case OC_TOK_STAR_EQ:    *out = OC_ASSIGN_MUL; return true;
        case OC_TOK_SLASH_EQ:   *out = OC_ASSIGN_DIV; return true;
        case OC_TOK_PERCENT_EQ: *out = OC_ASSIGN_MOD; return true;
        case OC_TOK_AMP_EQ:     *out = OC_ASSIGN_BIT_AND; return true;
        case OC_TOK_PIPE_EQ:    *out = OC_ASSIGN_BIT_OR; return true;
        case OC_TOK_CARET_EQ:   *out = OC_ASSIGN_BIT_XOR; return true;
        case OC_TOK_LT_LT_EQ:   *out = OC_ASSIGN_SHL; return true;
        case OC_TOK_GT_GT_EQ:   *out = OC_ASSIGN_SHR; return true;
        default:                return false;
    }
}

static OcStmt *parse_block(OcParser *p) {
    if (!enter_depth(p)) {
        return NULL;
    }

    OcToken open = peek(p);
    if (!expect_tok(p, OC_TOK_LBRACE, "'{'")) {
        leave_depth(p);
        return NULL;
    }

    OcTempBuf stmts;
    temp_init(&stmts, sizeof(OcStmt *));

    skip_terminators(p);
    while (!is_eof(p) && peek(p).kind != OC_TOK_RBRACE) {
        size_t pos_before = p->pos;
        p->pending_count = 0;
        OcStmt *st = parse_stmt(p);
        if (st != NULL) {
            temp_push(&stmts, &st);
            for (size_t k = 0; k < p->pending_count; k++) temp_push(&stmts, &p->pending_stmts[k]);
            p->pending_count = 0;
        } else if (p->pos == pos_before) {
            synchronize_stmt(p);
        }
        skip_terminators(p);
    }

    expect_tok(p, OC_TOK_RBRACE, "'}'");
    OcStmt *blk = alloc_stmt(p, OC_STMT_BLOCK, oc_span_merge(open.span, prev_tok(p).span));
    blk->as.block.stmts = (OcStmt **)temp_commit(
        &stmts, &p->mod->arena, _Alignof(OcStmt *), &blk->as.block.stmt_count);
    leave_depth(p);
    return blk;
}

/* `let (a, b) = e` binds a hidden temporary and queues `let a = tmp.0` ... for the
 * enclosing block (parse_block appends `p->pending_stmts` after the statement) */
static OcStmt *parse_tuple_binding(OcParser *p, OcStmtKind kind, OcToken kw) {
    OcToken open = advance_tok(p);
    OcTempBuf names;
    temp_init(&names, sizeof(OcIdent));
    while (!is_eof(p) && peek(p).kind != OC_TOK_RPAREN) {
        OcIdent id;
        if (!expect_ident(p, &id)) break;
        temp_push(&names, &id);
        if (!match_tok(p, OC_TOK_COMMA)) break;
    }
    expect_tok(p, OC_TOK_RPAREN, "')'");
    OcTypeNode *type_ann = NULL;
    if (match_tok(p, OC_TOK_COLON)) type_ann = parse_type(p);
    OcExpr *init = NULL;
    if (expect_tok(p, OC_TOK_EQ, "'=' initializer")) {
        skip_newlines(p);
        init = parse_expr(p);
    }
    expect_term(p);
    if (kind == OC_STMT_CONST) {
        oc_diag_report(p->diag, OC_DIAG_ERROR, p->source, kw.span,
                       "'const' cannot destructure a tuple; use 'let'");
    }
    char tmp_name[48];
    snprintf(tmp_name, sizeof(tmp_name), "__oc_tuple_%u", p->tuple_tmp_count++);
    size_t tl = strlen(tmp_name);
    char *tmp_mem = oc_arena_strdup_n(&p->mod->arena, tmp_name, tl);
    OC_ASSERT(tmp_mem != NULL);
    OcIdent tmp = { oc_str_from_parts(tmp_mem, tl), open.span };

    OcSpan whole = oc_span_merge(kw.span, init != NULL ? init->span : open.span);
    OcStmt *st = alloc_stmt(p, OC_STMT_LET, whole);
    st->as.binding.name = tmp;
    st->as.binding.type_ann = type_ann;
    st->as.binding.init = init;
    st->as.binding.tuple_arity = (uint32_t)names.count;

    const OcIdent *ids = (const OcIdent *)names.data;
    for (size_t i = 0; i < names.count; i++) {
        if (oc_str_eq_cstr(ids[i].name, "_")) continue;
        if (p->pending_count >= OC_ARRAY_LEN(p->pending_stmts)) {
            oc_diag_report(p->diag, OC_DIAG_ERROR, p->source, ids[i].span,
                           "too many names in one tuple destructuring");
            break;
        }
        char idx[24];
        snprintf(idx, sizeof(idx), "%zu", i);
        size_t il = strlen(idx);
        char *idx_mem = oc_arena_strdup_n(&p->mod->arena, idx, il);
        OC_ASSERT(idx_mem != NULL);
        OcExpr *base = alloc_expr(p, OC_EXPR_IDENT, ids[i].span);
        base->as.ident.name = tmp.name;
        OcExpr *field = alloc_expr(p, OC_EXPR_FIELD, ids[i].span);
        field->as.field.target = base;
        field->as.field.field = (OcIdent){ oc_str_from_parts(idx_mem, il), ids[i].span };
        OcStmt *b = alloc_stmt(p, kind == OC_STMT_VAR ? OC_STMT_VAR : OC_STMT_LET, ids[i].span);
        b->as.binding.name = ids[i];
        b->as.binding.type_ann = NULL;
        b->as.binding.init = field;
        p->pending_stmts[p->pending_count++] = b;
    }
    temp_free(&names);
    return st;
}

static OcStmt *parse_binding_stmt(OcParser *p, OcStmtKind kind) {
    OcToken kw = advance_tok(p);
    if (peek(p).kind == OC_TOK_LPAREN) {
        return parse_tuple_binding(p, kind, kw);
    }
    OcIdent name;
    expect_ident(p, &name);

    OcTypeNode *type_ann = NULL;
    if (match_tok(p, OC_TOK_COLON)) {
        type_ann = parse_type(p);
    }

    OcExpr *init = NULL;
    if (match_tok(p, OC_TOK_EQ)) {
        skip_newlines(p);
        init = parse_expr(p);
    } else if (kind == OC_STMT_LET || kind == OC_STMT_CONST) {
        error_expected(p, "'=' initializer");
    }

    OcSpan end_span = init != NULL ? init->span : (type_ann != NULL ? type_ann->span : name.span);
    expect_term(p);

    OcStmt *st = alloc_stmt(p, kind, oc_span_merge(kw.span, end_span));
    st->as.binding.name = name;
    st->as.binding.type_ann = type_ann;
    st->as.binding.init = init;
    return st;
}

static bool parser_has_label(const OcParser *p, OcStr name) {
    for (size_t i = p->label_count; i > 0; i--) {
        if (oc_str_eq(p->labels[i - 1u], name)) return true;
    }
    return false;
}

/* True when the next token ends a statement (or a match arm / argument list) */
static bool at_stmt_end(const OcParser *p) {
    OcTokenKind k = peek(p).kind;
    return k == OC_TOK_NEWLINE || k == OC_TOK_SEMI || k == OC_TOK_RBRACE || k == OC_TOK_EOF ||
           k == OC_TOK_COMMA || k == OC_TOK_RPAREN;
}

/* Parses a loop body with `label` (possibly empty) visible to `break` / `continue` */
static OcStmt *parse_loop_body(OcParser *p, OcIdent label) {
    bool pushed = false;
    if (label.name.len > 0) {
        if (parser_has_label(p, label.name)) {
            error_at(p, label.span, "this label shadows an enclosing loop's label");
        }
        if (p->label_count < OC_ARRAY_LEN(p->labels)) {
            p->labels[p->label_count++] = label.name;
            pushed = true;
        }
    }
    OcStmt *body = parse_block(p);
    if (pushed) p->label_count--;
    return body;
}

static OcStmt *parse_loop_stmt(OcParser *p, OcIdent label) {
    OcToken kw = advance_tok(p); /* loop */
    OcStmt *body = parse_loop_body(p, label);
    OcSpan start = label.name.len > 0 ? label.span : kw.span;
    OcSpan end_sp = body != NULL ? body->span : prev_tok(p).span;
    OcStmt *st = alloc_stmt(p, OC_STMT_LOOP, oc_span_merge(start, end_sp));
    st->label = label;
    st->as.loop_stmt.body = body;
    return st;
}

/* `for` and `while` (with an optional label already consumed) */
static OcStmt *parse_labeled_loop(OcParser *p, OcIdent label) {
    OcToken kw = advance_tok(p);
    OcSpan start = label.name.len > 0 ? label.span : kw.span;
    if (kw.kind == OC_TOK_KW_WHILE) {
        bool is_let = false;
        OcIdent binding = { .name = OC_STR_LIT(""), .span = kw.span };
        if (match_tok(p, OC_TOK_KW_LET)) {
            is_let = true;
            expect_ident(p, &binding);
            expect_tok(p, OC_TOK_EQ, "'='");
            skip_newlines(p);
        }
        OcExpr *cond = parse_expr_no_struct(p);
        OcStmt *body = parse_loop_body(p, label);
        OcSpan end_sp = body != NULL ? body->span : prev_tok(p).span;
        OcStmt *st = alloc_stmt(p, OC_STMT_WHILE, oc_span_merge(start, end_sp));
        st->label = label;
        st->as.while_stmt.is_while_let = is_let;
        st->as.while_stmt.binding_name = binding;
        st->as.while_stmt.cond = cond;
        st->as.while_stmt.body = body;
        return st;
    }

    OcIdent first;
    expect_ident(p, &first);
    OcIdent index_var = first;
    OcIdent iter_var = first;
    bool has_index = false;
    if (match_tok(p, OC_TOK_COMMA)) {
        has_index = true;
        expect_ident(p, &iter_var);
    }
    expect_tok(p, OC_TOK_KW_IN, "'in'");
    OcExpr *iterable = parse_expr_no_struct(p);
    OcStmt *body = parse_loop_body(p, label);
    OcSpan end_sp = body != NULL ? body->span : prev_tok(p).span;
    OcStmt *st = alloc_stmt(p, OC_STMT_FOR, oc_span_merge(start, end_sp));
    st->label = label;
    st->as.for_stmt.has_index = has_index;
    st->as.for_stmt.index_var = index_var;
    st->as.for_stmt.iter_var = iter_var;
    st->as.for_stmt.iterable = iterable;
    st->as.for_stmt.body = body;
    return st;
}

static OcStmt *parse_if_stmt(OcParser *p) {
    OcToken kw = advance_tok(p);
    bool is_if_let = false;
    OcIdent binding = { .name = OC_STR_LIT(""), .span = kw.span };
    OcExpr *cond = NULL;

    if (match_tok(p, OC_TOK_KW_LET)) {
        is_if_let = true;
        expect_ident(p, &binding);
        expect_tok(p, OC_TOK_EQ, "'='");
        skip_newlines(p);
        cond = parse_expr_no_struct(p);
    } else {
        cond = parse_expr_no_struct(p);
    }

    OcStmt *then_blk = parse_block(p);
    OcStmt *else_branch = NULL;
    OcSpan end_span = then_blk != NULL ? then_blk->span : prev_tok(p).span;

    if (match_tok(p, OC_TOK_KW_ELSE)) {
        if (peek(p).kind == OC_TOK_KW_IF) {
            else_branch = parse_if_stmt(p);
        } else {
            else_branch = parse_block(p);
        }
        if (else_branch != NULL) {
            end_span = else_branch->span;
        }
    }

    OcStmt *st = alloc_stmt(p, OC_STMT_IF, oc_span_merge(kw.span, end_span));
    st->as.if_stmt.is_if_let = is_if_let;
    st->as.if_stmt.binding_name = binding;
    st->as.if_stmt.cond = cond;
    st->as.if_stmt.then_block = then_blk;
    st->as.if_stmt.else_branch = else_branch;
    return st;
}

static OcStmt *parse_match_stmt(OcParser *p) {
    OcToken kw = advance_tok(p);
    OcExpr *subject = parse_expr_no_struct(p);
    expect_tok(p, OC_TOK_LBRACE, "'{'");

    OcTempBuf arms;
    temp_init(&arms, sizeof(OcMatchArm));

    skip_terminators(p);
    while (!is_eof(p) && peek(p).kind != OC_TOK_RBRACE) {
        size_t pos_before = p->pos;
        OcPattern *pat = parse_pattern(p);
        expect_tok(p, OC_TOK_FAT_ARROW, "'=>'");
        skip_newlines(p);

        OcMatchArm arm = {
            .pattern = pat,
            .body_block = NULL,
            .body_expr = NULL,
            .body_stmt = NULL,
            .span = pat->span
        };

        OcTokenKind next_k = peek(p).kind;
        if (next_k == OC_TOK_LBRACE) {
            arm.body_block = parse_block(p);
            if (arm.body_block != NULL) {
                arm.span = oc_span_merge(pat->span, arm.body_block->span);
            }
        } else if (next_k == OC_TOK_KW_RETURN || next_k == OC_TOK_KW_BREAK ||
                   next_k == OC_TOK_KW_CONTINUE) {
            arm.body_stmt = parse_stmt(p);
            if (arm.body_stmt != NULL) {
                arm.span = oc_span_merge(pat->span, arm.body_stmt->span);
            }
        } else {
            OcExpr *e = parse_expr(p);
            OcAssignOp aop;
            if (e != NULL && token_to_assign_op(peek(p).kind, &aop)) {
                advance_tok(p);
                skip_newlines(p);
                OcExpr *rhs = parse_expr(p);
                OcSpan end_sp = rhs != NULL ? rhs->span : e->span;
                OcStmt *as = alloc_stmt(p, OC_STMT_ASSIGN, oc_span_merge(e->span, end_sp));
                as->as.assign.op = aop;
                as->as.assign.lhs = e;
                as->as.assign.rhs = rhs;
                arm.body_stmt = as;
                arm.span = oc_span_merge(pat->span, as->span);
            } else {
                arm.body_expr = e;
                if (e != NULL) {
                    arm.span = oc_span_merge(pat->span, e->span);
                }
            }
        }

        temp_push(&arms, &arm);

        match_tok(p, OC_TOK_COMMA);
        skip_terminators(p);
        if (p->pos == pos_before) {
            synchronize_stmt(p);
        }
    }

    expect_tok(p, OC_TOK_RBRACE, "'}'");
    OcStmt *st = alloc_stmt(p, OC_STMT_MATCH, oc_span_merge(kw.span, prev_tok(p).span));
    st->as.match_stmt.subject = subject;
    st->as.match_stmt.arms = (OcMatchArm *)temp_commit(
        &arms, &p->mod->arena, _Alignof(OcMatchArm), &st->as.match_stmt.arm_count);
    return st;
}

static OcStmt *parse_stmt(OcParser *p) {
    OcToken t = peek(p);

    switch (t.kind) {
        case OC_TOK_KW_LET:
            return parse_binding_stmt(p, OC_STMT_LET);
        case OC_TOK_KW_VAR:
            return parse_binding_stmt(p, OC_STMT_VAR);
        case OC_TOK_KW_CONST:
            return parse_binding_stmt(p, OC_STMT_CONST);

        case OC_TOK_KW_RETURN: {
            advance_tok(p);
            OcExpr *val = NULL;
            OcTokenKind nk = peek(p).kind;
            if (nk != OC_TOK_NEWLINE && nk != OC_TOK_SEMI && nk != OC_TOK_RBRACE && nk != OC_TOK_EOF) {
                val = parse_expr(p);
            }
            OcSpan end_sp = val != NULL ? val->span : t.span;
            expect_term(p);
            OcStmt *st = alloc_stmt(p, OC_STMT_RETURN, oc_span_merge(t.span, end_sp));
            st->as.ret.value = val;
            return st;
        }

        case OC_TOK_KW_DEFER:
        case OC_TOK_KW_ERRDEFER: {
            advance_tok(p);
            OcStmt *body = peek(p).kind == OC_TOK_LBRACE ? parse_block(p) : parse_stmt(p);
            OcSpan end_sp = body != NULL ? body->span : t.span;
            OcStmt *st = alloc_stmt(p, t.kind == OC_TOK_KW_DEFER ? OC_STMT_DEFER : OC_STMT_ERRDEFER,
                                    oc_span_merge(t.span, end_sp));
            st->as.defer_stmt.body = body;
            return st;
        }

        case OC_TOK_KW_BREAK:
        case OC_TOK_KW_CONTINUE: {
            advance_tok(p);
            OcIdent label = { .name = OC_STR_LIT(""), .span = t.span };
            OcExpr *value = NULL;
            OcSpan end_sp = t.span;
            if (peek(p).kind == OC_TOK_IDENT &&
                (parser_has_label(p, tok_text(p, peek(p))) || t.kind == OC_TOK_KW_CONTINUE)) {
                OcToken lt = advance_tok(p);
                label.name = tok_text(p, lt);
                label.span = lt.span;
                end_sp = lt.span;
                if (!parser_has_label(p, label.name)) {
                    p->had_error = true;
                    if (p->diag != NULL) {
                        oc_diag_report(p->diag, OC_DIAG_ERROR, p->source, lt.span,
                                       "no enclosing loop is labeled '" OC_STR_FMT "'", OC_STR_ARG(label.name));
                    }
                }
            }
            if (t.kind == OC_TOK_KW_BREAK && !at_stmt_end(p)) {
                value = parse_expr(p);
                if (value != NULL) end_sp = value->span;
            }
            expect_term(p);
            OcStmt *st = alloc_stmt(p, t.kind == OC_TOK_KW_BREAK ? OC_STMT_BREAK : OC_STMT_CONTINUE,
                                    oc_span_merge(t.span, end_sp));
            st->as.jump.label = label;
            st->as.jump.value = value;
            return st;
        }

        case OC_TOK_KW_ASSERT: {
            advance_tok(p);
            expect_tok(p, OC_TOK_LPAREN, "'('");
            skip_newlines(p);
            OcExpr *cond = parse_expr(p);
            OcExpr *msg = NULL;
            if (match_tok(p, OC_TOK_COMMA)) {
                skip_newlines(p);
                msg = parse_expr(p);
            }
            skip_newlines(p);
            expect_tok(p, OC_TOK_RPAREN, "')'");
            OcSpan end_sp = prev_tok(p).span;
            expect_term(p);
            OcStmt *st = alloc_stmt(p, OC_STMT_ASSERT, oc_span_merge(t.span, end_sp));
            st->as.assert_stmt.cond = cond;
            st->as.assert_stmt.msg = msg;
            return st;
        }

        case OC_TOK_KW_IF:
            return parse_if_stmt(p);

        case OC_TOK_KW_WHILE:
        case OC_TOK_KW_FOR: {
            OcIdent no_label = { .name = OC_STR_LIT(""), .span = t.span };
            return parse_labeled_loop(p, no_label);
        }

        case OC_TOK_KW_LOOP: {
            OcIdent no_label = { .name = OC_STR_LIT(""), .span = t.span };
            return parse_loop_stmt(p, no_label);
        }

        case OC_TOK_KW_MATCH:
            return parse_match_stmt(p);

        case OC_TOK_KW_UNSAFE: {
            advance_tok(p);
            OcStmt *body = parse_block(p);
            OcSpan end_sp = body != NULL ? body->span : prev_tok(p).span;
            OcStmt *st = alloc_stmt(p, OC_STMT_UNSAFE, oc_span_merge(t.span, end_sp));
            st->as.unsafe_stmt.body = body;
            return st;
        }

        case OC_TOK_KW_WITH: {
            advance_tok(p);
            OcIdent binding;
            expect_ident(p, &binding);
            expect_tok(p, OC_TOK_EQ, "'='");
            skip_newlines(p);
            OcExpr *init = parse_expr_no_struct(p);
            OcStmt *body = parse_block(p);
            OcSpan end_sp = body != NULL ? body->span : prev_tok(p).span;
            OcStmt *st = alloc_stmt(p, OC_STMT_WITH, oc_span_merge(t.span, end_sp));
            st->as.with_stmt.binding_name = binding;
            st->as.with_stmt.init = init;
            st->as.with_stmt.body = body;
            return st;
        }

        case OC_TOK_KW_COMPTIME: {
            OcToken next = peek_at(p, 1u);
            if (next.kind == OC_TOK_KW_IF) {
                advance_tok(p); /* comptime */
                advance_tok(p); /* if */
                OcExpr *cond = parse_expr_no_struct(p);
                OcStmt *then_blk = parse_block(p);
                OcStmt *else_br = NULL;
                if (match_tok(p, OC_TOK_KW_ELSE)) {
                    skip_newlines(p);
                    if (peek(p).kind == OC_TOK_KW_COMPTIME || peek(p).kind == OC_TOK_KW_IF) {
                        else_br = parse_stmt(p);
                    } else {
                        else_br = parse_block(p);
                    }
                }
                OcSpan end_sp = else_br != NULL ? else_br->span : (then_blk != NULL ? then_blk->span : prev_tok(p).span);
                OcStmt *st = alloc_stmt(p, OC_STMT_COMPTIME_IF, oc_span_merge(t.span, end_sp));
                st->as.comptime_if.cond = cond;
                st->as.comptime_if.then_block = then_blk;
                st->as.comptime_if.else_branch = else_br;
                return st;
            }
            if (next.kind == OC_TOK_KW_ASSERT) {
                advance_tok(p); /* comptime */
                advance_tok(p); /* assert */
                expect_tok(p, OC_TOK_LPAREN, "'('");
                OcExpr *cond = parse_expr(p);
                OcStr msg = { 0 };
                bool has_msg = false;
                if (match_tok(p, OC_TOK_COMMA)) {
                    skip_newlines(p);
                    if (peek(p).kind == OC_TOK_STRING_LIT) {
                        msg = tok_text(p, advance_tok(p));
                        has_msg = true;
                    }
                }
                expect_tok(p, OC_TOK_RPAREN, "')'");
                OcSpan end_sp = prev_tok(p).span;
                expect_term(p);
                OcStmt *st = alloc_stmt(p, OC_STMT_COMPTIME_ASSERT, oc_span_merge(t.span, end_sp));
                st->as.comptime_assert.cond = cond;
                st->as.comptime_assert.msg = msg;
                st->as.comptime_assert.has_msg = has_msg;
                return st;
            }
            /* Otherwise fall through to expression statement (`comptime expr`) */
            goto parse_default_expr_stmt;
        }

        case OC_TOK_LBRACE:
            return parse_block(p);

        case OC_TOK_IDENT:
            if (peek_at(p, 1u).kind == OC_TOK_COLON) {
                OcTokenKind k2 = peek_at(p, 2u).kind;
                OcIdent label = { .name = tok_text(p, t), .span = t.span };
                advance_tok(p); /* label */
                advance_tok(p); /* ':' */
                if (k2 == OC_TOK_KW_LOOP) {
                    return parse_loop_stmt(p, label);
                }
                if (k2 == OC_TOK_KW_FOR || k2 == OC_TOK_KW_WHILE) {
                    return parse_labeled_loop(p, label);
                }
                error_at(p, t.span, "a label must be followed by 'for', 'while' or 'loop'");
                return parse_stmt(p); /* parse what follows the label as usual */
            }
            goto parse_default_expr_stmt;

        default:
        parse_default_expr_stmt: {
            OcExpr *expr = parse_expr(p);
            if (expr == NULL) {
                synchronize_stmt(p);
                return NULL;
            }
            OcAssignOp aop;
            if (token_to_assign_op(peek(p).kind, &aop)) {
                advance_tok(p);
                skip_newlines(p);
                OcExpr *rhs = parse_expr(p);
                OcSpan end_sp = rhs != NULL ? rhs->span : expr->span;
                expect_term(p);
                OcStmt *st = alloc_stmt(p, OC_STMT_ASSIGN, oc_span_merge(expr->span, end_sp));
                st->as.assign.op = aop;
                st->as.assign.lhs = expr;
                st->as.assign.rhs = rhs;
                return st;
            }
            expect_term(p);
            OcStmt *st = alloc_stmt(p, OC_STMT_EXPR, expr->span);
            st->as.expr_stmt.expr = expr;
            return st;
        }
    }
}

/* --- Top-Level & Struct Item Parsing --- */

static OcItem *alloc_item(OcParser *p, OcItemKind kind, bool is_pub, OcSpan span) {
    OcItem *item = (OcItem *)oc_arena_alloc_zero(&p->mod->arena, sizeof(OcItem));
    OC_ASSERT(item != NULL);
    item->kind = kind;
    item->is_pub = is_pub;
    item->span = span;
    return item;
}

static void parse_attr_list(OcParser *p, OcTempBuf *attrs) {
    while (peek(p).kind == OC_TOK_AT) {
        OcToken at = advance_tok(p);
        OcIdent name;
        expect_ident(p, &name);
        OcSpan end_sp = name.span;

        OcTempBuf args;
        temp_init(&args, sizeof(OcExpr *));
        if (match_tok(p, OC_TOK_LPAREN)) {
            while (!is_eof(p) && peek(p).kind != OC_TOK_RPAREN) {
                OcExpr *arg = parse_expr(p);
                if (arg != NULL) {
                    temp_push(&args, &arg);
                } else {
                    break;
                }
                if (!match_tok(p, OC_TOK_COMMA)) {
                    break;
                }
            }
            expect_tok(p, OC_TOK_RPAREN, "')'");
            end_sp = prev_tok(p).span;
        }

        OcAttr attr = {
            .name = name,
            .args = NULL,
            .arg_count = 0,
            .span = oc_span_merge(at.span, end_sp)
        };
        attr.args = (OcExpr **)temp_commit(&args, &p->mod->arena, _Alignof(OcExpr *), &attr.arg_count);
        temp_push(attrs, &attr);
        skip_newlines(p);
    }
}

static OcItem *parse_fn_item(OcParser *p, bool is_pub, bool is_extern, OcStr abi, OcSpan start_span,
                             bool sig_only) {
    OcToken fn_tok = peek(p);
    expect_tok(p, OC_TOK_KW_FN, "'fn'");
    OcIdent name;
    if (p->synth_fn_name.len > 0) {
        name = (OcIdent){ .name = p->synth_fn_name, .span = fn_tok.span };
        p->synth_fn_name = OC_STR_LIT("");
    } else {
        expect_ident(p, &name);
    }

    OcGenericParam *gparams = NULL;
    size_t gparam_count = 0;
    parse_generic_params(p, &gparams, &gparam_count);

    expect_tok(p, OC_TOK_LPAREN, "'('");
    OcTempBuf params;
    temp_init(&params, sizeof(OcParam));
    bool is_variadic = false;

    while (!is_eof(p) && peek(p).kind != OC_TOK_RPAREN) {
        OcToken pt = peek(p);
        OcParam param = { 0 };

        if (pt.kind == OC_TOK_KW_SELF) {
            advance_tok(p);
            param.is_self = true;
            param.is_mut = false;
            param.self_kind = OC_SELF_REF;
            param.name = (OcIdent){ .name = OC_STR_LIT("self"), .span = pt.span };
            param.span = pt.span;
        } else if (pt.kind == OC_TOK_KW_MUT && peek_at(p, 1u).kind == OC_TOK_KW_SELF) {
            advance_tok(p);
            OcToken st = advance_tok(p);
            param.is_self = true;
            param.is_mut = true;
            param.self_kind = OC_SELF_MUT_REF;
            param.name = (OcIdent){ .name = OC_STR_LIT("self"), .span = st.span };
            param.span = oc_span_merge(pt.span, st.span);
        } else if (pt.kind == OC_TOK_IDENT &&
                   oc_str_eq_cstr(oc_token_lexeme(pt, p->source), "take") &&
                   peek_at(p, 1u).kind == OC_TOK_KW_SELF) {
            advance_tok(p);
            OcToken st = advance_tok(p);
            param.is_self = true;
            param.is_mut = false;
            param.self_kind = OC_SELF_TAKE;
            param.name = (OcIdent){ .name = OC_STR_LIT("self"), .span = st.span };
            param.span = oc_span_merge(pt.span, st.span);
        } else if (pt.kind == OC_TOK_DOT_DOT && peek_at(p, 1u).kind == OC_TOK_DOT) {
            /* `...`: C variadic arguments (extern "C" declarations only; must be last) */
            advance_tok(p);
            advance_tok(p);
            is_variadic = true;
            if (peek(p).kind != OC_TOK_RPAREN) {
                error_at(p, peek(p).span, "'...' must be the last parameter");
            }
            break;
        } else {
            if (!expect_ident(p, &param.name)) {
                break;
            }
            expect_tok(p, OC_TOK_COLON, "':'");
            param.type = parse_type(p);
            param.span = oc_span_merge(param.name.span,
                                       param.type != NULL ? param.type->span : param.name.span);
        }

        temp_push(&params, &param);
        if (!match_tok(p, OC_TOK_COMMA)) {
            break;
        }
    }

    expect_tok(p, OC_TOK_RPAREN, "')'");

    OcTypeNode *ret_type = NULL;
    OcSpan end_sp = prev_tok(p).span;
    if (match_tok(p, OC_TOK_ARROW)) {
        ret_type = parse_type(p);
        if (ret_type != NULL) {
            end_sp = ret_type->span;
        }
    }

    OcStmt *body = NULL;
    if (sig_only) {
        if (peek(p).kind == OC_TOK_LBRACE) {
            error_at(p, peek(p).span,
                     "interface methods cannot have a body; write the body in an 'impl' block");
            OcStmt *ignored = parse_block(p);
            OC_UNUSED(ignored);
        } else {
            expect_term(p);
        }
    } else if (is_extern) {
        expect_term(p);
    } else {
        body = parse_block(p);
        if (body != NULL) {
            end_sp = body->span;
        }
    }

    OcItem *item = alloc_item(p, is_extern ? OC_ITEM_EXTERN_FN : OC_ITEM_FN,
                              is_pub, oc_span_merge(start_span, end_sp));
    item->as.fn_decl.name = name;
    item->as.fn_decl.generic_params = gparams;
    item->as.fn_decl.generic_param_count = gparam_count;
    item->as.fn_decl.params = (OcParam *)temp_commit(
        &params, &p->mod->arena, _Alignof(OcParam), &item->as.fn_decl.param_count);
    item->as.fn_decl.ret_type = ret_type;
    item->as.fn_decl.body = body;
    item->as.fn_decl.abi = abi;
    item->as.fn_decl.is_variadic = is_variadic;
    if (is_variadic && !is_extern) {
        error_at(p, name.span, "only 'extern \"C\"' declarations can take variadic arguments ('...')");
    }
    return item;
}

static OcItem *parse_struct_item(OcParser *p, bool is_pub, bool is_extern, OcSpan start_span) {
    bool is_union = false;
    if (peek(p).kind == OC_TOK_IDENT && oc_str_eq_cstr(tok_text(p, peek(p)), "union")) {
        advance_tok(p);
        is_union = true;
    } else {
        expect_tok(p, OC_TOK_KW_STRUCT, "'struct'");
    }
    OcIdent name;
    expect_ident(p, &name);
    OcGenericParam *gparams = NULL;
    size_t gparam_count = 0;
    parse_generic_params(p, &gparams, &gparam_count);
    expect_tok(p, OC_TOK_LBRACE, "'{'");

    OcTempBuf fields;
    OcTempBuf methods;
    temp_init(&fields, sizeof(OcStructField));
    temp_init(&methods, sizeof(OcItem *));

    skip_terminators(p);
    while (!is_eof(p) && peek(p).kind != OC_TOK_RBRACE) {
        size_t pos_before = p->pos;

        OcTempBuf member_docs;
        temp_init(&member_docs, sizeof(OcStr));
        while (peek(p).kind == OC_TOK_DOC_COMMENT) {
            OcStr doc = tok_text(p, advance_tok(p));
            temp_push(&member_docs, &doc);
            skip_newlines(p);
        }

        bool member_pub = match_tok(p, OC_TOK_KW_PUB);
        if (peek(p).kind == OC_TOK_KW_FN) {
            OcItem *method = parse_fn_item(p, member_pub, false, OC_STR_LIT(""), peek(p).span, false);
            if (method != NULL) {
                method->doc_comments = (OcStr *)temp_commit(
                    &member_docs, &p->mod->arena, _Alignof(OcStr), &method->doc_count);
                temp_push(&methods, &method);
            } else {
                temp_free(&member_docs);
            }
        } else if (peek(p).kind == OC_TOK_IDENT) {
            temp_free(&member_docs);
            OcIdent fname;
            expect_ident(p, &fname);
            expect_tok(p, OC_TOK_COLON, "':'");
            OcTypeNode *ftype = parse_type(p);
            OcExpr *fdefault = NULL;
            if (match_tok(p, OC_TOK_EQ)) {
                skip_newlines(p);
                fdefault = parse_expr(p);
            }
            OcSpan fend = fdefault != NULL ? fdefault->span : (ftype != NULL ? ftype->span : fname.span);
            OcStructField f = {
                .name = fname,
                .is_pub = member_pub,
                .type = ftype,
                .default_value = fdefault,
                .span = oc_span_merge(fname.span, fend)
            };
            temp_push(&fields, &f);
            if (!match_tok(p, OC_TOK_COMMA)) {
                expect_term(p);
            }
        } else {
            temp_free(&member_docs);
            error_expected(p, "struct field or method");
            synchronize_stmt(p);
        }

        skip_terminators(p);
        if (p->pos == pos_before) {
            advance_tok(p);
        }
    }

    expect_tok(p, OC_TOK_RBRACE, "'}'");
    OcItem *item = alloc_item(p, OC_ITEM_STRUCT, is_pub, oc_span_merge(start_span, prev_tok(p).span));
    item->as.struct_decl.is_extern = is_extern;
    item->as.struct_decl.name = name;
    item->as.struct_decl.generic_params = gparams;
    item->as.struct_decl.generic_param_count = gparam_count;
    item->as.struct_decl.fields = (OcStructField *)temp_commit(
        &fields, &p->mod->arena, _Alignof(OcStructField), &item->as.struct_decl.field_count);
    item->as.struct_decl.methods = (OcItem **)temp_commit(
        &methods, &p->mod->arena, _Alignof(OcItem *), &item->as.struct_decl.method_count);
    item->as.struct_decl.is_union = is_union;
    return item;
}

static OcItem *parse_enum_item(OcParser *p, bool is_pub, OcSpan start_span) {
    expect_tok(p, OC_TOK_KW_ENUM, "'enum'");
    OcIdent name;
    expect_ident(p, &name);
    OcGenericParam *gparams = NULL;
    size_t gparam_count = 0;
    parse_generic_params(p, &gparams, &gparam_count);
    OcTypeNode *backing = NULL;
    if (match_tok(p, OC_TOK_COLON)) {
        backing = parse_type(p);
    }
    expect_tok(p, OC_TOK_LBRACE, "'{'");

    OcTempBuf variants;
    temp_init(&variants, sizeof(OcEnumVariant));

    skip_terminators(p);
    while (!is_eof(p) && peek(p).kind != OC_TOK_RBRACE) {
        OcIdent vname;
        if (!expect_ident(p, &vname)) {
            synchronize_stmt(p);
            skip_terminators(p);
            continue;
        }
        OcSpan end_sp = vname.span;

        OcTempBuf payloads;
        temp_init(&payloads, sizeof(OcTypeNode *));
        if (match_tok(p, OC_TOK_LPAREN)) {
            while (!is_eof(p) && peek(p).kind != OC_TOK_RPAREN) {
                OcTypeNode *pt = parse_type(p);
                if (pt != NULL) {
                    temp_push(&payloads, &pt);
                } else {
                    break;
                }
                if (!match_tok(p, OC_TOK_COMMA)) {
                    break;
                }
            }
            expect_tok(p, OC_TOK_RPAREN, "')'");
            end_sp = prev_tok(p).span;
        }

        OcExpr *value = NULL;
        if (match_tok(p, OC_TOK_EQ)) {
            value = parse_expr(p);
            if (value != NULL) end_sp = value->span;
        }

        OcEnumVariant v = {
            .name = vname,
            .payload_types = NULL,
            .payload_count = 0,
            .value = value,
            .span = oc_span_merge(vname.span, end_sp)
        };
        v.payload_types = (OcTypeNode **)temp_commit(
            &payloads, &p->mod->arena, _Alignof(OcTypeNode *), &v.payload_count);
        temp_push(&variants, &v);

        match_tok(p, OC_TOK_COMMA);
        skip_terminators(p);
    }

    expect_tok(p, OC_TOK_RBRACE, "'}'");
    OcItem *item = alloc_item(p, OC_ITEM_ENUM, is_pub, oc_span_merge(start_span, prev_tok(p).span));
    item->as.enum_decl.name = name;
    item->as.enum_decl.generic_params = gparams;
    item->as.enum_decl.generic_param_count = gparam_count;
    item->as.enum_decl.variants = (OcEnumVariant *)temp_commit(
        &variants, &p->mod->arena, _Alignof(OcEnumVariant), &item->as.enum_decl.variant_count);
    item->as.enum_decl.backing_type = backing;
    return item;
}

static OcItem *parse_error_item(OcParser *p, bool is_pub, OcSpan start_span) {
    expect_tok(p, OC_TOK_KW_ERROR, "'error'");
    OcIdent name;
    expect_ident(p, &name);
    expect_tok(p, OC_TOK_LBRACE, "'{'");

    OcTempBuf variants;
    temp_init(&variants, sizeof(OcIdent));

    skip_terminators(p);
    while (!is_eof(p) && peek(p).kind != OC_TOK_RBRACE) {
        OcIdent vname;
        if (!expect_ident(p, &vname)) {
            synchronize_stmt(p);
            skip_terminators(p);
            continue;
        }
        temp_push(&variants, &vname);
        match_tok(p, OC_TOK_COMMA);
        skip_terminators(p);
    }

    expect_tok(p, OC_TOK_RBRACE, "'}'");
    OcItem *item = alloc_item(p, OC_ITEM_ERROR, is_pub, oc_span_merge(start_span, prev_tok(p).span));
    item->as.error_decl.name = name;
    item->as.error_decl.variants = (OcIdent *)temp_commit(
        &variants, &p->mod->arena, _Alignof(OcIdent), &item->as.error_decl.variant_count);
    return item;
}

/* Members of an `interface` (signatures) or `impl` (methods with bodies) block */
static void parse_member_fns(OcParser *p, bool sig_only, OcTempBuf *methods) {
    expect_tok(p, OC_TOK_LBRACE, "'{'");
    skip_terminators(p);
    while (!is_eof(p) && peek(p).kind != OC_TOK_RBRACE) {
        size_t pos_before = p->pos;
        OcTempBuf member_docs;
        temp_init(&member_docs, sizeof(OcStr));
        while (peek(p).kind == OC_TOK_DOC_COMMENT) {
            OcStr doc = tok_text(p, advance_tok(p));
            temp_push(&member_docs, &doc);
            skip_newlines(p);
        }
        if (peek(p).kind == OC_TOK_KW_PUB) {
            error_at(p, peek(p).span,
                     sig_only ? "interface methods take the interface's visibility; remove 'pub'"
                              : "impl methods take the interface's visibility; remove 'pub'");
            advance_tok(p);
        }
        if (peek(p).kind == OC_TOK_KW_FN) {
            OcItem *method = parse_fn_item(p, false, false, OC_STR_LIT(""), peek(p).span, sig_only);
            if (method != NULL) {
                method->doc_comments = (OcStr *)temp_commit(
                    &member_docs, &p->mod->arena, _Alignof(OcStr), &method->doc_count);
                temp_push(methods, &method);
            } else {
                temp_free(&member_docs);
            }
        } else {
            temp_free(&member_docs);
            error_expected(p, sig_only ? "method signature ('fn ...')" : "method ('fn ...')");
            synchronize_stmt(p);
        }
        skip_terminators(p);
        if (p->pos == pos_before) {
            advance_tok(p);
        }
    }
    expect_tok(p, OC_TOK_RBRACE, "'}'");
}

static OcItem *parse_interface_item(OcParser *p, bool is_pub, OcSpan start_span) {
    advance_tok(p); /* contextual `interface` */
    OcIdent name;
    expect_ident(p, &name);
    OcGenericParam *gparams = NULL;
    size_t gparam_count = 0;
    parse_generic_params(p, &gparams, &gparam_count);
    OcTempBuf methods;
    temp_init(&methods, sizeof(OcItem *));
    parse_member_fns(p, true, &methods);
    OcItem *item = alloc_item(p, OC_ITEM_INTERFACE, is_pub, oc_span_merge(start_span, prev_tok(p).span));
    item->as.interface_decl.name = name;
    item->as.interface_decl.generic_params = gparams;
    item->as.interface_decl.generic_param_count = gparam_count;
    item->as.interface_decl.methods = (OcItem **)temp_commit(
        &methods, &p->mod->arena, _Alignof(OcItem *), &item->as.interface_decl.method_count);
    return item;
}

static OcItem *parse_impl_item(OcParser *p, bool is_pub, OcSpan start_span) {
    OcToken kw = advance_tok(p); /* contextual `impl` */
    if (is_pub) {
        error_at(p, kw.span, "'impl' blocks cannot be 'pub'; their methods take the interface's visibility");
    }
    OcGenericParam *gparams = NULL;
    size_t gparam_count = 0;
    parse_generic_params(p, &gparams, &gparam_count);
    OcTypeNode *iface = parse_primary_type(p);
    OcTypeNode *target = NULL;
    if (peek(p).kind == OC_TOK_KW_FOR) {
        advance_tok(p);
        target = parse_type(p);
    } else {
        error_expected(p, "'for' (impl Interface for Type)");
    }
    OcTempBuf methods;
    temp_init(&methods, sizeof(OcItem *));
    parse_member_fns(p, false, &methods);
    OcItem *item = alloc_item(p, OC_ITEM_IMPL, false, oc_span_merge(start_span, prev_tok(p).span));
    item->as.impl_decl.generic_params = gparams;
    item->as.impl_decl.generic_param_count = gparam_count;
    item->as.impl_decl.iface = iface;
    item->as.impl_decl.target = target;
    item->as.impl_decl.methods = (OcItem **)temp_commit(
        &methods, &p->mod->arena, _Alignof(OcItem *), &item->as.impl_decl.method_count);
    return item;
}

static OcItem *parse_import_item(OcParser *p, bool is_pub, OcSpan start_span) {
    expect_tok(p, OC_TOK_KW_IMPORT, "'import'");
    OcTempBuf segs;
    temp_init(&segs, sizeof(OcIdent));

    OcIdent first;
    expect_ident(p, &first);
    temp_push(&segs, &first);
    OcSpan end_sp = first.span;

    while (match_tok(p, OC_TOK_DOT)) {
        OcIdent seg;
        if (!expect_ident(p, &seg)) {
            break;
        }
        temp_push(&segs, &seg);
        end_sp = seg.span;
    }

    bool has_alias = false;
    OcIdent alias = { .name = OC_STR_LIT(""), .span = end_sp };
    if (match_tok(p, OC_TOK_KW_AS)) {
        has_alias = expect_ident(p, &alias);
        end_sp = alias.span;
    }

    expect_term(p);
    OcItem *item = alloc_item(p, OC_ITEM_IMPORT, is_pub, oc_span_merge(start_span, end_sp));
    item->as.import_decl.path = (OcIdent *)temp_commit(
        &segs, &p->mod->arena, _Alignof(OcIdent), &item->as.import_decl.path_count);
    item->as.import_decl.has_alias = has_alias;
    item->as.import_decl.alias = alias;
    return item;
}

static OcItem *parse_top_item(OcParser *p) {
    OcTempBuf docs;
    OcTempBuf attrs;
    temp_init(&docs, sizeof(OcStr));
    temp_init(&attrs, sizeof(OcAttr));

    while (peek(p).kind == OC_TOK_DOC_COMMENT) {
        OcStr d = tok_text(p, advance_tok(p));
        temp_push(&docs, &d);
        skip_newlines(p);
    }

    parse_attr_list(p, &attrs);

    OcSpan start_sp = peek(p).span;
    bool is_pub = match_tok(p, OC_TOK_KW_PUB);
    OcItem *item = NULL;

    switch (peek(p).kind) {
        case OC_TOK_KW_IMPORT:
            item = parse_import_item(p, is_pub, start_sp);
            break;
        case OC_TOK_KW_FN:
            item = parse_fn_item(p, is_pub, false, OC_STR_LIT(""), start_sp, false);
            break;
        case OC_TOK_KW_EXTERN: {
            advance_tok(p);
            OcStr abi = OC_STR_LIT("");
            if (peek(p).kind == OC_TOK_STRING_LIT) {
                abi = tok_text(p, advance_tok(p));
            }
            if (peek(p).kind == OC_TOK_KW_FN) {
                item = parse_fn_item(p, is_pub, true, abi, start_sp, false);
            } else if (peek(p).kind == OC_TOK_KW_STRUCT ||
                       (peek(p).kind == OC_TOK_IDENT && oc_str_eq_cstr(tok_text(p, peek(p)), "union"))) {
                item = parse_struct_item(p, is_pub, true, start_sp);
            } else {
                error_expected(p, "'fn', 'struct' or 'union' after 'extern'");
                synchronize_item(p);
            }
            break;
        }
        case OC_TOK_KW_STRUCT:
            item = parse_struct_item(p, is_pub, false, start_sp);
            break;
        case OC_TOK_KW_ENUM:
            item = parse_enum_item(p, is_pub, start_sp);
            break;
        case OC_TOK_KW_ERROR:
            item = parse_error_item(p, is_pub, start_sp);
            break;
        case OC_TOK_KW_CONST:
        case OC_TOK_KW_VAR: {
            bool is_var = peek(p).kind == OC_TOK_KW_VAR;
            advance_tok(p);
            OcIdent name;
            expect_ident(p, &name);
            OcTypeNode *ty = NULL;
            if (match_tok(p, OC_TOK_COLON)) {
                ty = parse_type(p);
            }
            expect_tok(p, OC_TOK_EQ, "'='");
            skip_newlines(p);
            OcExpr *val = parse_expr(p);
            OcSpan end_sp = val != NULL ? val->span : name.span;
            expect_term(p);
            item = alloc_item(p, is_var ? OC_ITEM_VAR : OC_ITEM_CONST, is_pub,
                              oc_span_merge(start_sp, end_sp));
            item->as.const_decl.name = name;
            item->as.const_decl.type_ann = ty;
            item->as.const_decl.value = val;
            break;
        }
        case OC_TOK_KW_TYPE: {
            advance_tok(p);
            OcIdent name;
            expect_ident(p, &name);
            expect_tok(p, OC_TOK_EQ, "'='");
            OcTypeNode *target = parse_type(p);
            OcSpan end_sp = target != NULL ? target->span : name.span;
            expect_term(p);
            item = alloc_item(p, OC_ITEM_TYPE_ALIAS, is_pub, oc_span_merge(start_sp, end_sp));
            item->as.type_alias.name = name;
            item->as.type_alias.target = target;
            break;
        }
        case OC_TOK_IDENT: {
            OcStr kw = tok_text(p, peek(p));
            OcTokenKind next = peek_at(p, 1u).kind;
            if (oc_str_eq_cstr(kw, "export") && next == OC_TOK_KW_FN) {
                /* `export fn`: an Octopus function callable from C under its own name */
                advance_tok(p);
                item = parse_fn_item(p, is_pub, false, OC_STR_LIT("C"), start_sp, false);
                if (item != NULL) item->as.fn_decl.is_export = true;
                break;
            }
            if (oc_str_eq_cstr(kw, "interface") && next == OC_TOK_IDENT) {
                item = parse_interface_item(p, is_pub, start_sp);
                break;
            }
            if (oc_str_eq_cstr(kw, "impl") && (next == OC_TOK_IDENT || next == OC_TOK_LBRACKET)) {
                item = parse_impl_item(p, is_pub, start_sp);
                break;
            }
            error_expected(p, "top-level declaration");
            synchronize_item(p);
            break;
        }
        default:
            error_expected(p, "top-level declaration");
            synchronize_item(p);
            break;
    }

    if (item != NULL) {
        item->doc_comments = (OcStr *)temp_commit(
            &docs, &p->mod->arena, _Alignof(OcStr), &item->doc_count);
        item->attrs = (OcAttr *)temp_commit(
            &attrs, &p->mod->arena, _Alignof(OcAttr), &item->attr_count);
    } else {
        temp_free(&docs);
        temp_free(&attrs);
    }

    return item;
}

bool oc_parse_module(const OcSourceFile *source, const OcTokenList *tokens,
                     OcDiagEngine *diag, OcModule *out_module) {
    OC_ASSERT(source != NULL);
    OC_ASSERT(tokens != NULL);
    OC_ASSERT(tokens->count > 0);
    OC_ASSERT(out_module != NULL);

    oc_module_init(out_module, source);

    OcParser parser = {
        .source = source,
        .tokens = tokens->items,
        .token_count = tokens->count,
        .pos = 0,
        .diag = diag,
        .mod = out_module,
        .depth = 0,
        .had_error = false
    };

    OcTempBuf items;
    temp_init(&items, sizeof(OcItem *));
    temp_init(&parser.lifted_fns, sizeof(OcItem *));

    skip_terminators(&parser);
    while (!is_eof(&parser)) {
        size_t pos_before = parser.pos;
        OcItem *it = parse_top_item(&parser);
        if (it != NULL) {
            temp_push(&items, &it);
        } else if (parser.pos == pos_before) {
            synchronize_item(&parser);
        }
        skip_terminators(&parser);
    }

    /* Function literals come after the items they appear in */
    for (size_t i = 0; i < parser.lifted_fns.count; i++) {
        OcItem *it = ((OcItem **)parser.lifted_fns.data)[i];
        temp_push(&items, &it);
    }
    temp_free(&parser.lifted_fns);

    out_module->items = (OcItem **)temp_commit(
        &items, &out_module->arena, _Alignof(OcItem *), &out_module->item_count);

    return !parser.had_error;
}
