#include "tools/fmt.h"

#include "frontend/ast.h"
#include "frontend/lexer.h"
#include "frontend/parser.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif

/*
 * `oc fmt` prints a module from its AST. Layout is decided per construct: an expression is
 * first rendered on one line ("flat"); if that is impossible (it holds a statement block, a
 * `match` or a comment) or does not fit in the line, the construct breaks (arguments and
 * fields one per line, operator chains wrapped after an operator) and its parts get the same
 * treatment. Comments are not in the AST: they are collected from the source, and each one
 * is printed at the first statement, item, member, field, arm or list element boundary that
 * follows it, or before the closing delimiter of the construct holding it. Blank lines
 * between statements and declarations are kept (at most one).
 */

#define FMT_WIDTH ((size_t)OC_FMT_MAX_WIDTH)
#define FMT_INDENT ((size_t)OC_FMT_INDENT_WIDTH)

/* Names the parser gives to the code it desugars (see parse_fn_literal and
 * parse_tuple_binding); the formatter prints the original syntax back */
#define FNLIT_PREFIX "__oc_fnlit_"
#define TUPLE_PREFIX "__oc_tuple_"

/* --- Comments --- */

typedef struct {
    uint32_t start;
    uint32_t end;      /* exclusive; trailing whitespace excluded */
    bool is_line;      /* a line comment (otherwise a block comment) */
    bool trailing;     /* code (or another comment) comes before it on its line */
} FmtComment;

typedef struct {
    FmtComment *items;
    size_t count;
    size_t cap;
} FmtComments;

static void comments_free(FmtComments *list) {
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

static uint32_t bom_len(const OcSourceFile *src) {
    if (src->len >= 3u && (unsigned char)src->content[0] == 0xEFu &&
        (unsigned char)src->content[1] == 0xBBu && (unsigned char)src->content[2] == 0xBFu) {
        return 3u;
    }
    return 0u;
}

static bool is_hspace(char c) {
    return c == ' ' || c == '\t' || c == '\v' || c == '\f';
}

static bool comments_add(FmtComments *list, const OcSourceFile *src, uint32_t start, uint32_t end,
                         bool is_line) {
    const char *s = src->content;
    while (end > start && (is_hspace(s[end - 1u]) || s[end - 1u] == '\r')) end--;
    bool trailing = false;
    uint32_t first = bom_len(src);
    for (uint32_t i = start; i > first; i--) {
        char c = s[i - 1u];
        if (c == '\n' || c == '\r') break;
        if (!is_hspace(c)) {
            trailing = true;
            break;
        }
    }
    if (list->count == list->cap) {
        size_t nc = list->cap == 0 ? 32u : list->cap * 2u;
        FmtComment *grown = (FmtComment *)realloc(list->items, nc * sizeof(FmtComment));
        if (grown == NULL) return false;
        list->items = grown;
        list->cap = nc;
    }
    list->items[list->count++] = (FmtComment){ start, end, is_line, trailing };
    return true;
}

/* Finds the comments in [from, to), a stretch the lexer produced no token for */
static bool scan_gap(FmtComments *list, const OcSourceFile *src, uint32_t from, uint32_t to) {
    const char *s = src->content;
    uint32_t i = from;
    while (i < to) {
        if (s[i] == '/' && i + 1u < to && s[i + 1u] == '/') {
            uint32_t st = i;
            while (i < to && s[i] != '\n' && s[i] != '\r') i++;
            if (!comments_add(list, src, st, i, true)) return false;
        } else if (s[i] == '/' && i + 1u < to && s[i + 1u] == '*') {
            uint32_t st = i;
            uint32_t depth = 1u;
            i += 2u;
            while (i < to && depth > 0u) {
                if (s[i] == '/' && i + 1u < to && s[i + 1u] == '*') {
                    depth++;
                    i += 2u;
                } else if (s[i] == '*' && i + 1u < to && s[i + 1u] == '/') {
                    depth--;
                    i += 2u;
                } else {
                    i++;
                }
            }
            if (!comments_add(list, src, st, i, false)) return false;
        } else {
            i++;
        }
    }
    return true;
}

static bool collect_comments(const OcSourceFile *src, const OcTokenList *toks, FmtComments *out) {
    uint32_t pos = bom_len(src);
    for (size_t i = 0; i < toks->count; i++) {
        OcToken t = toks->items[i];
        if (t.span.start > pos && !scan_gap(out, src, pos, t.span.start)) return false;
        if (t.kind == OC_TOK_DOC_COMMENT && !comments_add(out, src, t.span.start, t.span.end, true)) {
            return false;
        }
        if (t.span.end > pos) pos = t.span.end;
    }
    if (src->len > pos && !scan_gap(out, src, pos, src->len)) return false;
    return true;
}

/* --- Printer --- */

typedef struct {
    const OcSourceFile *src;
    const FmtComment *comments;
    size_t comment_count;
    size_t next_comment;          /* comments are printed in source order */
    const OcItem **fnlits;        /* lifted function literals, looked up by name */
    size_t fnlit_count;
} FmtCtx;

typedef struct {
    FmtCtx *ctx;
    OcStrBuf *out;
    size_t indent;                /* in levels */
    size_t col;
    bool line_empty;              /* nothing on the current line yet (indentation is lazy) */
    bool flat;                    /* rendering on one line: a line break fails the attempt */
    bool failed;
    unsigned paren;               /* inside `(` / `[`: the lexer drops line breaks there */
    bool block_start;             /* no blank line before the next element */
    uint32_t last_end;            /* source end of the last element or comment printed */
    const OcExpr *deep_chain;     /* a condition: its wrapped lines are indented twice */
} Pr;

static void put_n(Pr *p, const char *s, size_t n) {
    if (n == 0u) return;
    if (p->line_empty) {
        size_t w = p->indent * FMT_INDENT;
        for (size_t i = 0; i < w; i++) oc_strbuf_push_char(p->out, ' ');
        p->col = w;
        p->line_empty = false;
    }
    oc_strbuf_push_str(p->out, oc_str_from_parts(s, n));
    size_t i = n;
    while (i > 0 && s[i - 1u] != '\n') i--;
    p->col = i == 0 ? p->col + n : n - i;
}

static void put(Pr *p, const char *s) {
    put_n(p, s, strlen(s));
}

static void put_str(Pr *p, OcStr s) {
    put_n(p, s.data, s.len);
}

static void nl(Pr *p) {
    if (p->flat) {
        p->failed = true;
        return;
    }
    while (p->out->len > 0 && p->out->data[p->out->len - 1u] == ' ') p->out->len--;
    oc_strbuf_push_char(p->out, '\n');
    p->col = 0;
    p->line_empty = true;
}

static size_t cur_col(const Pr *p) {
    return p->line_empty ? p->indent * FMT_INDENT : p->col;
}

static bool fits(const Pr *p, size_t len) {
    return cur_col(p) + len <= FMT_WIDTH;
}

/* A printer that renders into `buf` on one line, to measure or try a layout */
static Pr flat_printer(const Pr *p, OcStrBuf *buf) {
    Pr s = *p;
    s.out = buf;
    s.flat = true;
    s.failed = false;
    s.line_empty = false;
    s.col = 0;
    return s;
}

static void put_buf(Pr *p, const OcStrBuf *buf) {
    if (buf->len > 0) put_n(p, buf->data, buf->len);
}

static uint32_t src_line(const FmtCtx *c, uint32_t off) {
    return oc_source_line_col(c->src, off).line;
}

/* True if a comment starts in [start, end) */
static bool comment_within(const FmtCtx *c, uint32_t start, uint32_t end) {
    size_t lo = 0;
    size_t hi = c->comment_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (c->comments[mid].start < start) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo < c->comment_count && c->comments[lo].start < end;
}

static bool comment_in_span(const Pr *p, OcSpan sp) {
    return comment_within(p->ctx, sp.start, sp.end);
}

static bool blank_before(const Pr *p, uint32_t pos) {
    return !p->block_start && src_line(p->ctx, pos) >= src_line(p->ctx, p->last_end) + 2u;
}

static void end_elem(Pr *p, uint32_t end) {
    if (end > p->last_end) p->last_end = end;
}

static void put_comment(Pr *p, const FmtComment *cm) {
    const char *s = p->ctx->src->content;
    uint32_t i = cm->start;
    while (i < cm->end) {
        uint32_t j = i;
        while (j < cm->end && s[j] != '\r') j++;
        put_n(p, s + i, (size_t)(j - i));
        i = j + 1u;
    }
}

/* Prints the comments that start before `pos`: one that followed code on its line goes at
 * the end of the current line, the others on lines of their own */
static void flush_comments(Pr *p, uint32_t pos) {
    FmtCtx *c = p->ctx;
    if (p->flat) return;
    while (c->next_comment < c->comment_count && c->comments[c->next_comment].start < pos) {
        const FmtComment *cm = &c->comments[c->next_comment++];
        if (cm->trailing && !p->line_empty) {
            put(p, " ");
        } else {
            if (!p->line_empty) nl(p);
            if (blank_before(p, cm->start)) nl(p);
        }
        put_comment(p, cm);
        p->block_start = false;
        end_elem(p, cm->end);
    }
}

/* Starts a line-level element (statement, declaration, member, arm, list element) */
static void begin_elem(Pr *p, uint32_t start, bool keep_blank) {
    flush_comments(p, start);
    if (!p->line_empty) nl(p);
    if (keep_blank && blank_before(p, start)) nl(p);
    p->block_start = false;
}

static void open_body(Pr *p, const char *open, uint32_t open_end) {
    put(p, open);
    p->indent++;
    p->block_start = true;
    end_elem(p, open_end);
}

static void close_body(Pr *p, uint32_t close_pos, const char *close) {
    flush_comments(p, close_pos);
    if (!p->line_empty) nl(p);
    p->indent--;
    put(p, close);
    p->block_start = false;
    end_elem(p, close_pos + 1u);
}

/* --- Forward declarations --- */

static void print_expr(Pr *p, const OcExpr *e, size_t reserve);
static void emit_expr(Pr *p, const OcExpr *e, size_t reserve);
static void print_type(Pr *p, const OcTypeNode *t);
static void print_block(Pr *p, const OcStmt *blk, bool try_inline, size_t reserve, bool value);
static void print_stmt_core(Pr *p, const OcStmt *s, size_t reserve);
static void print_fn(Pr *p, const OcItem *it, bool literal, size_t reserve);

/* --- Names --- */

static const OcItem *fnlit_lookup(const FmtCtx *c, OcStr name) {
    if (!oc_str_starts_with(name, OC_STR_LIT(FNLIT_PREFIX))) return NULL;
    for (size_t i = 0; i < c->fnlit_count; i++) {
        if (oc_str_eq(c->fnlits[i]->as.fn_decl.name.name, name)) return c->fnlits[i];
    }
    return NULL;
}

static bool is_fnlit_item(const OcItem *it) {
    return it->kind == OC_ITEM_FN && oc_str_starts_with(it->as.fn_decl.name.name, OC_STR_LIT(FNLIT_PREFIX));
}

static void print_path(Pr *p, const OcIdent *segs, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (i > 0) put(p, ".");
        put_str(p, segs[i].name);
    }
}

/* --- Types --- */

static void print_generic_args(Pr *p, const OcGenericArg *args, size_t n) {
    put(p, "[");
    p->paren++;
    for (size_t i = 0; i < n; i++) {
        if (i > 0) put(p, ", ");
        if (args[i].is_type) {
            print_type(p, args[i].type_node);
        } else {
            print_expr(p, args[i].expr_node, 0);
        }
    }
    p->paren--;
    put(p, "]");
}

/* A type whose last part is parsed as a full type, which would take a `! E` after it */
static bool type_takes_suffix(const OcTypeNode *t) {
    switch (t->kind) {
        case OC_TYPE_OPTIONAL:
        case OC_TYPE_PTR:
        case OC_TYPE_MANY_PTR:
        case OC_TYPE_SLICE:
        case OC_TYPE_ARRAY:
        case OC_TYPE_FN:
        case OC_TYPE_ERROR_UNION:
            return true;
        default:
            return false;
    }
}

static void print_type(Pr *p, const OcTypeNode *t) {
    if (t == NULL) {
        p->failed = true;
        return;
    }
    switch (t->kind) {
        case OC_TYPE_NAMED:
            print_path(p, t->as.named.segments, t->as.named.segment_count);
            break;
        case OC_TYPE_INSTANCE:
            print_path(p, t->as.instance.segments, t->as.instance.segment_count);
            print_generic_args(p, t->as.instance.args, t->as.instance.arg_count);
            break;
        case OC_TYPE_PTR:
            put(p, t->as.ptr.is_mut ? "*mut " : "*");
            print_type(p, t->as.ptr.elem);
            break;
        case OC_TYPE_MANY_PTR:
            put(p, t->as.ptr.is_mut ? "[*]mut " : "[*]");
            print_type(p, t->as.ptr.elem);
            break;
        case OC_TYPE_SLICE:
            put(p, t->as.ptr.is_mut ? "[]mut " : "[]");
            print_type(p, t->as.ptr.elem);
            break;
        case OC_TYPE_ARRAY:
            put(p, "[");
            p->paren++;
            print_expr(p, t->as.array.len_expr, 0);
            p->paren--;
            put(p, "]");
            print_type(p, t->as.array.elem);
            break;
        case OC_TYPE_OPTIONAL:
            put(p, "?");
            print_type(p, t->as.optional.inner);
            break;
        case OC_TYPE_ERROR_UNION:
            if (t->as.error_union.err_type == NULL) {
                put(p, "!");
                print_type(p, t->as.error_union.ok_type);
            } else {
                bool par = t->as.error_union.ok_type != NULL && type_takes_suffix(t->as.error_union.ok_type);
                if (par) put(p, "(");
                print_type(p, t->as.error_union.ok_type);
                if (par) put(p, ")");
                put(p, " ! ");
                print_type(p, t->as.error_union.err_type);
            }
            break;
        case OC_TYPE_FN:
            put(p, t->as.fn_type.is_c_abi ? "extern \"C\" fn(" : "fn(");
            p->paren++;
            for (size_t i = 0; i < t->as.fn_type.param_count; i++) {
                if (i > 0) put(p, ", ");
                print_type(p, t->as.fn_type.params[i]);
            }
            p->paren--;
            put(p, ")");
            if (t->as.fn_type.ret_type != NULL) {
                put(p, " -> ");
                print_type(p, t->as.fn_type.ret_type);
            }
            break;
        case OC_TYPE_DYN:
            put(p, "dyn ");
            print_type(p, t->as.dyn_type.iface);
            break;
        case OC_TYPE_TUPLE:
            put(p, "(");
            p->paren++;
            for (size_t i = 0; i < t->as.tuple.count; i++) {
                if (i > 0) put(p, ", ");
                print_type(p, t->as.tuple.elems[i]);
            }
            if (t->as.tuple.count == 1u) put(p, ",");
            p->paren--;
            put(p, ")");
            break;
    }
}

static size_t type_width(const Pr *p, const OcTypeNode *t) {
    OcStrBuf buf;
    oc_strbuf_init(&buf);
    Pr s = flat_printer(p, &buf);
    print_type(&s, t);
    size_t w = buf.len;
    oc_strbuf_free(&buf);
    return w;
}

/* --- Patterns --- */

static void print_pattern(Pr *p, const OcPattern *pat) {
    if (pat == NULL) {
        p->failed = true;
        return;
    }
    switch (pat->kind) {
        case OC_PAT_WILDCARD:
            put(p, "_");
            break;
        case OC_PAT_LIT:
            print_expr(p, pat->as.lit_expr, 0);
            break;
        case OC_PAT_PATH: {
            size_t n = pat->as.path.segment_count;
            /* `Opt[i64].Some(x)`: the arguments follow the enum's name */
            size_t gpos = n >= 2u ? n - 2u : 0u;
            for (size_t i = 0; i < n; i++) {
                if (i > 0) put(p, ".");
                put_str(p, pat->as.path.segments[i].name);
                if (i == gpos && pat->as.path.generic_arg_count > 0) {
                    print_generic_args(p, pat->as.path.generic_args, pat->as.path.generic_arg_count);
                }
            }
            if (pat->as.path.binding_count > 0) {
                put(p, "(");
                for (size_t i = 0; i < pat->as.path.binding_count; i++) {
                    if (i > 0) put(p, ", ");
                    put_str(p, pat->as.path.bindings[i].name);
                }
                put(p, ")");
            }
            break;
        }
    }
}

/* --- Expressions --- */

static bool is_leaf_expr(const OcExpr *e) {
    switch (e->kind) {
        case OC_EXPR_INT_LIT:
        case OC_EXPR_FLOAT_LIT:
        case OC_EXPR_CHAR_LIT:
        case OC_EXPR_STRING_LIT:
        case OC_EXPR_BOOL_LIT:
        case OC_EXPR_NULL_LIT:
        case OC_EXPR_SELF:
        case OC_EXPR_UNREACHABLE:
            return true;
        case OC_EXPR_IDENT:
            return !oc_str_starts_with(e->as.ident.name, OC_STR_LIT(FNLIT_PREFIX));
        default:
            return false;
    }
}

static bool is_simple_literal(const OcExpr *e) {
    if (e->kind == OC_EXPR_UNARY && (e->as.unary.op == OC_UNARY_NEG || e->as.unary.op == OC_UNARY_POS)) {
        e = e->as.unary.operand;
    }
    switch (e->kind) {
        case OC_EXPR_INT_LIT:
        case OC_EXPR_FLOAT_LIT:
        case OC_EXPR_CHAR_LIT:
        case OC_EXPR_STRING_LIT:
        case OC_EXPR_BOOL_LIT:
        case OC_EXPR_NULL_LIT:
            return true;
        default:
            return false;
    }
}

/* Renders `e` on one line into `buf`; false if it cannot be (or holds a comment) */
static bool flat_expr(const Pr *p, const OcExpr *e, OcStrBuf *buf) {
    if (comment_in_span(p, e->span)) return false;
    Pr s = flat_printer(p, buf);
    emit_expr(&s, e, 0);
    return !s.failed;
}

/* Prints `e` on the current line if it fits there with `reserve` columns to spare after
 * it, and in its broken layout otherwise */
static void print_expr(Pr *p, const OcExpr *e, size_t reserve) {
    if (e == NULL) {
        p->failed = true;
        return;
    }
    if (p->flat || is_leaf_expr(e)) {
        emit_expr(p, e, reserve);
        return;
    }
    OcStrBuf buf;
    oc_strbuf_init(&buf);
    if (flat_expr(p, e, &buf) && fits(p, buf.len + reserve)) {
        put_buf(p, &buf);
    } else {
        emit_expr(p, e, reserve);
    }
    oc_strbuf_free(&buf);
}

/* `( a, b )` / `[ a, b ]`: on one line in flat mode, else one element per line (or, for
 * literals only, filled lines) with a trailing comma */
static void print_expr_list(Pr *p, const char *open, const char *close, OcExpr *const *xs, size_t n,
                            OcSpan span, bool one_comma, bool allow_fill) {
    if (p->flat || n == 0u) {
        put(p, open);
        p->paren++;
        for (size_t i = 0; i < n; i++) {
            if (i > 0) put(p, ", ");
            print_expr(p, xs[i], 0);
        }
        if (one_comma && n == 1u) put(p, ",");
        p->paren--;
        put(p, close);
        return;
    }
    open_body(p, open, span.start);
    p->paren++;
    bool fill = allow_fill && n > 1u && !comment_in_span(p, span);
    for (size_t i = 0; fill && i < n; i++) {
        if (!is_simple_literal(xs[i])) fill = false;
    }
    if (fill) {
        nl(p);
        for (size_t i = 0; i < n; i++) {
            OcStrBuf buf;
            oc_strbuf_init(&buf);
            Pr s = flat_printer(p, &buf);
            emit_expr(&s, xs[i], 0);
            if (!p->line_empty) {
                if (fits(p, buf.len + 2u)) {
                    put(p, " ");
                } else {
                    nl(p);
                }
            }
            put_buf(p, &buf);
            put(p, ",");
            oc_strbuf_free(&buf);
        }
        end_elem(p, xs[n - 1u]->span.end);
    } else {
        for (size_t i = 0; i < n; i++) {
            begin_elem(p, xs[i]->span.start, false);
            print_expr(p, xs[i], 1u);
            put(p, ",");
            end_elem(p, xs[i]->span.end);
        }
    }
    close_body(p, span.end - 1u, close);
    p->paren--;
}

/* A list of arguments on one line when it fits, else broken */
static void print_args_auto(Pr *p, const char *open, const char *close, OcExpr *const *xs, size_t n,
                            OcSpan span, size_t reserve) {
    if (!p->flat && !comment_in_span(p, span)) {
        OcStrBuf buf;
        oc_strbuf_init(&buf);
        Pr s = flat_printer(p, &buf);
        print_expr_list(&s, open, close, xs, n, span, false, false);
        bool ok = !s.failed && fits(p, buf.len + reserve);
        if (ok) put_buf(p, &buf);
        oc_strbuf_free(&buf);
        if (ok) return;
    }
    print_expr_list(p, open, close, xs, n, span, false, false);
}

static const char *unary_text(OcUnaryOp op) {
    switch (op) {
        case OC_UNARY_NEG:      return "-";
        case OC_UNARY_POS:      return "+";
        case OC_UNARY_BIT_NOT:  return "~";
        case OC_UNARY_LOG_NOT:  return "not ";
        case OC_UNARY_ADDR:     return "&";
        case OC_UNARY_ADDR_MUT: return "&mut ";
        case OC_UNARY_TRY:      return "try ";
    }
    return "?";
}

static const char *binary_text(OcBinaryOp op) {
    switch (op) {
        case OC_BIN_ADD:      return "+";
        case OC_BIN_SUB:      return "-";
        case OC_BIN_MUL:      return "*";
        case OC_BIN_DIV:      return "/";
        case OC_BIN_MOD:      return "%";
        case OC_BIN_WRAP_ADD: return "+%";
        case OC_BIN_WRAP_SUB: return "-%";
        case OC_BIN_WRAP_MUL: return "*%";
        case OC_BIN_SHL:      return "<<";
        case OC_BIN_SHR:      return ">>";
        case OC_BIN_BIT_AND:  return "&";
        case OC_BIN_BIT_XOR:  return "^";
        case OC_BIN_BIT_OR:   return "|";
        case OC_BIN_EQ:       return "==";
        case OC_BIN_NEQ:      return "!=";
        case OC_BIN_LT:       return "<";
        case OC_BIN_LE:       return "<=";
        case OC_BIN_GT:       return ">";
        case OC_BIN_GE:       return ">=";
        case OC_BIN_LOG_AND:  return "and";
        case OC_BIN_LOG_OR:   return "or";
    }
    return "?";
}

/* Binding power of a binary operator node (as in the parser), or 0 for other nodes */
static int chain_prec(const OcExpr *e) {
    if (e->kind == OC_EXPR_ORELSE) return 10;
    if (e->kind != OC_EXPR_BINARY) return 0;
    switch (e->as.binary.op) {
        case OC_BIN_LOG_OR:   return 20;
        case OC_BIN_LOG_AND:  return 30;
        case OC_BIN_EQ:
        case OC_BIN_NEQ:
        case OC_BIN_LT:
        case OC_BIN_LE:
        case OC_BIN_GT:
        case OC_BIN_GE:       return 40;
        case OC_BIN_BIT_OR:   return 60;
        case OC_BIN_BIT_XOR:  return 70;
        case OC_BIN_BIT_AND:  return 80;
        case OC_BIN_SHL:
        case OC_BIN_SHR:      return 90;
        case OC_BIN_ADD:
        case OC_BIN_SUB:
        case OC_BIN_WRAP_ADD:
        case OC_BIN_WRAP_SUB: return 100;
        case OC_BIN_MUL:
        case OC_BIN_DIV:
        case OC_BIN_MOD:
        case OC_BIN_WRAP_MUL: return 110;
    }
    return 0;
}

static const OcExpr *chain_lhs(const OcExpr *e) {
    return e->kind == OC_EXPR_ORELSE ? e->as.orelse_expr.lhs : e->as.binary.lhs;
}

static const OcExpr *chain_rhs(const OcExpr *e) {
    return e->kind == OC_EXPR_ORELSE ? e->as.orelse_expr.fallback : e->as.binary.rhs;
}

static const char *chain_op(const OcExpr *e) {
    return e->kind == OC_EXPR_ORELSE ? "orelse" : binary_text(e->as.binary.op);
}

/* Expressions that break inside themselves (`{ ... }`) rather than onto a new line */
static bool is_blocky(const OcExpr *e) {
    return e->kind == OC_EXPR_STMT || e->kind == OC_EXPR_STRUCT_LIT ||
           (e->kind == OC_EXPR_IDENT && oc_str_starts_with(e->as.ident.name, OC_STR_LIT(FNLIT_PREFIX)));
}

/* `a + b - c`: operands of one precedence level, filled into lines that wrap after an
 * operator (a line break after a binary operator continues the expression) */
static void print_chain(Pr *p, const OcExpr *e, size_t reserve) {
    int prec = chain_prec(e);
    size_t n = 1u;
    for (const OcExpr *x = e; x != NULL && chain_prec(x) == prec; x = chain_lhs(x)) n++;
    const OcExpr **xs = (const OcExpr **)malloc(n * sizeof(const OcExpr *));
    const char **ops = (const char **)malloc(n * sizeof(const char *));
    OC_ASSERT(xs != NULL && ops != NULL);
    size_t idx = n - 1u;
    const OcExpr *cur = e;
    while (cur != NULL && chain_prec(cur) == prec) {
        xs[idx] = chain_rhs(cur);
        ops[idx - 1u] = chain_op(cur);
        idx--;
        cur = chain_lhs(cur);
    }
    xs[0] = cur;
    for (size_t i = 0; i < n; i++) {
        if (xs[i] == NULL) p->failed = true;
    }
    if (p->failed) {
        free(xs);
        free(ops);
        return;
    }

    if (p->flat) {
        print_expr(p, xs[0], 0);
        for (size_t i = 1; i < n; i++) {
            put(p, " ");
            put(p, ops[i - 1u]);
            put(p, " ");
            print_expr(p, xs[i], 0);
        }
    } else {
        size_t base = p->indent;
        size_t cont = base + (e == p->deep_chain ? 2u : 1u);
        bool wrapped = false;
        print_expr(p, xs[0], strlen(ops[0]) + 1u);
        for (size_t i = 1; i < n; i++) {
            const char *op = ops[i - 1u];
            size_t r = i + 1u < n ? strlen(ops[i]) + 1u : reserve;
            if (is_blocky(xs[i])) {
                put(p, " ");
                put(p, op);
                put(p, " ");
                print_expr(p, xs[i], r);
                continue;
            }
            OcStrBuf buf;
            oc_strbuf_init(&buf);
            bool ok = flat_expr(p, xs[i], &buf);
            if (ok && fits(p, strlen(op) + 2u + buf.len + r)) {
                put(p, " ");
                put(p, op);
                put(p, " ");
                put_buf(p, &buf);
            } else {
                put(p, " ");
                put(p, op);
                if (!wrapped) {
                    p->indent = cont;
                    wrapped = true;
                }
                nl(p);
                if (ok && fits(p, buf.len + r)) {
                    put_buf(p, &buf);
                } else {
                    emit_expr(p, xs[i], r);
                }
            }
            oc_strbuf_free(&buf);
        }
        p->indent = base;
    }
    free(xs);
    free(ops);
}

static void print_struct_lit(Pr *p, const OcExpr *e) {
    print_type(p, e->as.struct_lit.type_path);
    size_t n = e->as.struct_lit.field_count;
    const OcFieldInit *fs = e->as.struct_lit.fields;
    if (n == 0u && (p->flat || !comment_in_span(p, e->span))) {
        put(p, " {}");
        return;
    }
    if (p->flat) {
        put(p, " { ");
        for (size_t i = 0; i < n; i++) {
            if (i > 0) put(p, ", ");
            put_str(p, fs[i].name.name);
            put(p, ": ");
            print_expr(p, fs[i].value, 0);
        }
        put(p, " }");
        return;
    }
    put(p, " ");
    open_body(p, "{", e->span.start);
    for (size_t i = 0; i < n; i++) {
        begin_elem(p, fs[i].span.start, false);
        put_str(p, fs[i].name.name);
        put(p, ": ");
        print_expr(p, fs[i].value, 1u);
        put(p, ",");
        end_elem(p, fs[i].span.end);
    }
    close_body(p, e->span.end - 1u, "}");
}

static void print_label(Pr *p, const OcStmt *s) {
    if (s->label.name.len > 0) {
        put_str(p, s->label.name);
        put(p, ": ");
    }
}

static void print_if(Pr *p, const OcStmt *s, size_t reserve, bool value);
static void print_match(Pr *p, const OcStmt *s);

/* `if` / `match` / `loop` / `unsafe` / a block, used as a value */
static void print_stmt_expr(Pr *p, const OcStmt *st, size_t reserve) {
    if (st == NULL) {
        p->failed = true;
        return;
    }
    switch (st->kind) {
        case OC_STMT_IF:
            print_if(p, st, reserve, true);
            break;
        case OC_STMT_MATCH:
            print_match(p, st);
            break;
        case OC_STMT_LOOP:
            print_label(p, st);
            put(p, "loop ");
            print_block(p, st->as.loop_stmt.body, false, reserve, false);
            break;
        case OC_STMT_UNSAFE:
            put(p, "unsafe ");
            print_block(p, st->as.unsafe_stmt.body, false, reserve, true);
            break;
        case OC_STMT_BLOCK:
            print_block(p, st, false, reserve, true);
            break;
        default:
            print_stmt_core(p, st, reserve);
            break;
    }
}

static void emit_expr(Pr *p, const OcExpr *e, size_t reserve) {
    if (e == NULL || p->failed) {
        p->failed = true;
        return;
    }
    switch (e->kind) {
        case OC_EXPR_INT_LIT:
        case OC_EXPR_FLOAT_LIT:
        case OC_EXPR_CHAR_LIT:
        case OC_EXPR_STRING_LIT:
            put_str(p, e->as.lit_text);
            break;
        case OC_EXPR_BOOL_LIT:
            put(p, e->as.bool_val ? "true" : "false");
            break;
        case OC_EXPR_NULL_LIT:
            put(p, "null");
            break;
        case OC_EXPR_SELF:
            put(p, "self");
            break;
        case OC_EXPR_UNREACHABLE:
            put(p, "unreachable");
            break;
        case OC_EXPR_IDENT: {
            const OcItem *fn = fnlit_lookup(p->ctx, e->as.ident.name);
            if (fn != NULL) {
                print_fn(p, fn, true, reserve);
            } else {
                put_str(p, e->as.ident.name);
            }
            break;
        }
        case OC_EXPR_UNARY: {
            const OcExpr *x = e->as.unary.operand;
            put(p, unary_text(e->as.unary.op));
            /* `& &x`, not `&&x` (which lexes as one token) */
            if (e->as.unary.op == OC_UNARY_ADDR && x != NULL && x->kind == OC_EXPR_UNARY &&
                (x->as.unary.op == OC_UNARY_ADDR || x->as.unary.op == OC_UNARY_ADDR_MUT)) {
                put(p, " ");
            }
            print_expr(p, x, reserve);
            break;
        }
        case OC_EXPR_BINARY:
        case OC_EXPR_ORELSE:
            print_chain(p, e, reserve);
            break;
        case OC_EXPR_CAST:
            print_expr(p, e->as.cast_expr.expr, reserve + 4u + type_width(p, e->as.cast_expr.target_type));
            put(p, " as ");
            print_type(p, e->as.cast_expr.target_type);
            break;
        case OC_EXPR_CALL:
            print_expr(p, e->as.call.callee, 1u);
            print_expr_list(p, "(", ")", e->as.call.args, e->as.call.arg_count, e->span, false, false);
            break;
        case OC_EXPR_INDEX:
            print_expr(p, e->as.index.target, 1u);
            put(p, "[");
            p->paren++;
            print_expr(p, e->as.index.index, reserve + 1u);
            p->paren--;
            put(p, "]");
            break;
        case OC_EXPR_GENERIC_INST:
            print_expr(p, e->as.generic_inst.target, 1u);
            print_generic_args(p, e->as.generic_inst.args, e->as.generic_inst.arg_count);
            break;
        case OC_EXPR_FIELD:
            print_expr(p, e->as.field.target, reserve + 1u + e->as.field.field.name.len);
            put(p, ".");
            put_str(p, e->as.field.field.name);
            break;
        case OC_EXPR_DEREF:
            print_expr(p, e->as.deref.target, reserve + 2u);
            put(p, ".*");
            break;
        case OC_EXPR_RANGE:
            if (e->as.range.start != NULL) print_expr(p, e->as.range.start, 3u);
            put(p, e->as.range.inclusive ? "..=" : "..");
            if (e->as.range.end != NULL) print_expr(p, e->as.range.end, reserve);
            break;
        case OC_EXPR_ARRAY_LIT:
            print_expr_list(p, "[", "]", e->as.array_lit.elems, e->as.array_lit.elem_count, e->span, false, true);
            break;
        case OC_EXPR_TUPLE:
            print_expr_list(p, "(", ")", e->as.array_lit.elems, e->as.array_lit.elem_count, e->span, true, false);
            break;
        case OC_EXPR_STRUCT_LIT:
            print_struct_lit(p, e);
            break;
        case OC_EXPR_CATCH:
            print_expr(p, e->as.catch_expr.lhs, 7u);
            put(p, " catch");
            if (e->as.catch_expr.has_binding) {
                put(p, " |");
                put_str(p, e->as.catch_expr.err_binding.name);
                put(p, "|");
            }
            put(p, " ");
            if (e->as.catch_expr.handler_block != NULL) {
                print_block(p, e->as.catch_expr.handler_block, true, reserve, true);
            } else {
                print_expr(p, e->as.catch_expr.handler_expr, reserve);
            }
            break;
        case OC_EXPR_SIZEOF:
        case OC_EXPR_ALIGNOF:
            put(p, e->kind == OC_EXPR_SIZEOF ? "sizeof(" : "alignof(");
            p->paren++;
            print_type(p, e->as.type_query.type_arg);
            p->paren--;
            put(p, ")");
            break;
        case OC_EXPR_COMPTIME:
            put(p, "comptime ");
            print_expr(p, e->as.comptime_expr.expr, reserve);
            break;
        case OC_EXPR_BUILTIN: {
            put(p, "@");
            put_str(p, e->as.builtin.name.name);
            put(p, "(");
            p->paren++;
            bool first = true;
            if (e->as.builtin.type_arg != NULL) {
                print_type(p, e->as.builtin.type_arg);
                first = false;
            }
            for (size_t i = 0; i < e->as.builtin.arg_count; i++) {
                if (!first) put(p, ", ");
                first = false;
                print_expr(p, e->as.builtin.args[i], 1u);
            }
            p->paren--;
            put(p, ")");
            break;
        }
        case OC_EXPR_GROUP:
            put(p, "(");
            p->paren++;
            print_expr(p, e->as.group.inner, reserve + 1u);
            p->paren--;
            put(p, ")");
            break;
        case OC_EXPR_STMT:
            print_stmt_expr(p, e->as.stmt_expr.stmt, reserve);
            break;
        case OC_EXPR_ARRAY_REPEAT:
            put(p, "[");
            p->paren++;
            print_expr(p, e->as.array_repeat.value, 2u);
            put(p, "; ");
            print_expr(p, e->as.array_repeat.count, reserve + 1u);
            p->paren--;
            put(p, "]");
            break;
    }
}

/* --- Statements --- */

static bool stmt_is_simple(const OcStmt *s) {
    switch (s->kind) {
        case OC_STMT_EXPR:
        case OC_STMT_RETURN:
        case OC_STMT_BREAK:
        case OC_STMT_CONTINUE:
        case OC_STMT_ASSIGN:
            return true;
        default:
            return false;
    }
}

/* The statements that end a block used as a value and yield it: they may stay on one line
 * (`if c { a } else { b }`, `unsafe { p[i] }`) */
static bool stmt_yields_value(const OcStmt *s) {
    return s->kind == OC_STMT_UNSAFE || s->kind == OC_STMT_BLOCK ||
           (s->kind == OC_STMT_IF && s->as.if_stmt.else_branch != NULL);
}

/* Prints a statement that yields the value of its block */
static void print_value_stmt(Pr *p, const OcStmt *s, size_t reserve) {
    switch (s->kind) {
        case OC_STMT_UNSAFE:
            put(p, "unsafe ");
            print_block(p, s->as.unsafe_stmt.body, false, reserve, true);
            break;
        case OC_STMT_BLOCK:
            print_block(p, s, false, reserve, true);
            break;
        case OC_STMT_IF:
            print_if(p, s, reserve, true);
            break;
        default:
            print_stmt_core(p, s, reserve);
            break;
    }
}

static bool is_tuple_binding(const OcStmt *s) {
    return (s->kind == OC_STMT_LET || s->kind == OC_STMT_VAR || s->kind == OC_STMT_CONST) &&
           oc_str_starts_with(s->as.binding.name.name, OC_STR_LIT(TUPLE_PREFIX));
}

/* `let (a, _, c) = e` parses as `let __oc_tuple_N = e` followed by `let a = __oc_tuple_N.0`
 * and `let c = __oc_tuple_N.2`: how many statements, from `ss[i]`, the destructuring took */
static size_t tuple_binding_len(OcStmt *const *ss, size_t i, size_t n) {
    OcStr tmp = ss[i]->as.binding.name.name;
    size_t k = i + 1u;
    while (k < n) {
        const OcStmt *b = ss[k];
        if ((b->kind != OC_STMT_LET && b->kind != OC_STMT_VAR) || b->as.binding.type_ann != NULL) break;
        const OcExpr *init = b->as.binding.init;
        if (init == NULL || init->kind != OC_EXPR_FIELD || init->as.field.target == NULL ||
            init->as.field.target->kind != OC_EXPR_IDENT ||
            !oc_str_eq(init->as.field.target->as.ident.name, tmp)) {
            break;
        }
        k++;
    }
    return k - i;
}

static void print_tuple_binding(Pr *p, OcStmt *const *ss, size_t take, size_t reserve) {
    const OcStmt *s = ss[0];
    size_t arity = s->as.binding.tuple_arity;
    const OcIdent **names = (const OcIdent **)calloc(arity > 0 ? arity : 1u, sizeof(const OcIdent *));
    OC_ASSERT(names != NULL);
    bool is_var = false;
    for (size_t k = 1; k < take; k++) {
        const OcStmt *b = ss[k];
        if (b->kind == OC_STMT_VAR) is_var = true;
        OcStr idx = b->as.binding.init->as.field.field.name;
        size_t v = 0;
        bool digits = idx.len > 0;
        for (size_t d = 0; d < idx.len; d++) {
            if (idx.data[d] < '0' || idx.data[d] > '9') {
                digits = false;
                break;
            }
            v = v * 10u + (size_t)(idx.data[d] - '0');
        }
        if (digits && v < arity) {
            names[v] = &b->as.binding.name;
        } else {
            p->failed = true;
        }
    }
    put(p, is_var ? "var (" : "let (");
    for (size_t i = 0; i < arity; i++) {
        if (i > 0) put(p, ", ");
        if (names[i] != NULL) {
            put_str(p, names[i]->name);
        } else {
            put(p, "_");
        }
    }
    if (arity == 1u) put(p, ",");
    put(p, ")");
    free((void *)names);
    if (s->as.binding.type_ann != NULL) {
        put(p, ": ");
        print_type(p, s->as.binding.type_ann);
    }
    put(p, " = ");
    print_expr(p, s->as.binding.init, reserve);
}

static void print_stmts(Pr *p, const OcStmt *blk, bool value) {
    OcStmt *const *ss = blk->as.block.stmts;
    size_t n = blk->as.block.stmt_count;
    size_t i = 0;
    while (i < n) {
        const OcStmt *s = ss[i];
        bool tuple = is_tuple_binding(s);
        size_t take = tuple ? tuple_binding_len(ss, i, n) : 1u;
        bool last = i + take >= n;
        /* Inside `(` / `[` line breaks are not tokens, so statements need `;` */
        bool semi = p->paren > 0 && !last;
        size_t r = semi ? 1u : 0u;
        begin_elem(p, s->span.start, true);
        if (tuple) {
            print_tuple_binding(p, ss + i, take, r);
        } else if (value && last && stmt_yields_value(s)) {
            OcStrBuf buf;
            oc_strbuf_init(&buf);
            bool ok = false;
            if (!comment_in_span(p, s->span)) {
                Pr f = flat_printer(p, &buf);
                print_value_stmt(&f, s, 0);
                ok = !f.failed && fits(p, buf.len + r);
            }
            if (ok) {
                put_buf(p, &buf);
            } else {
                print_value_stmt(p, s, r);
            }
            oc_strbuf_free(&buf);
        } else {
            print_stmt_core(p, s, r);
        }
        if (semi) put(p, ";");
        end_elem(p, s->span.end);
        i += take;
    }
}

static bool block_inlinable(const OcStmt *blk, bool value) {
    size_t n = blk->as.block.stmt_count;
    if (n == 0u) return true;
    if (n != 1u) return false;
    const OcStmt *s = blk->as.block.stmts[0];
    return stmt_is_simple(s) || (value && stmt_yields_value(s));
}

/* `{ ... }`. With `try_inline`, a block of one simple statement stays on one line
 * (`orelse { return false }`) when it fits */
static void print_block(Pr *p, const OcStmt *blk, bool try_inline, size_t reserve, bool value) {
    if (blk == NULL || blk->kind != OC_STMT_BLOCK) {
        p->failed = true;
        return;
    }
    size_t n = blk->as.block.stmt_count;
    bool has_comment = comment_in_span(p, blk->span);
    if (p->flat) {
        if (has_comment || !block_inlinable(blk, value)) {
            p->failed = true;
            return;
        }
        if (n == 0u) {
            put(p, "{}");
            return;
        }
        put(p, "{ ");
        if (value) {
            print_value_stmt(p, blk->as.block.stmts[0], 0);
        } else {
            print_stmt_core(p, blk->as.block.stmts[0], 0);
        }
        put(p, " }");
        return;
    }
    if (n == 0u && !has_comment) {
        put(p, "{}");
        end_elem(p, blk->span.end);
        return;
    }
    if (try_inline && !has_comment && block_inlinable(blk, value)) {
        OcStrBuf buf;
        oc_strbuf_init(&buf);
        Pr s = flat_printer(p, &buf);
        print_block(&s, blk, true, 0, value);
        bool ok = !s.failed && fits(p, buf.len + reserve);
        if (ok) {
            put_buf(p, &buf);
            end_elem(p, blk->span.end);
        }
        oc_strbuf_free(&buf);
        if (ok) return;
    }
    open_body(p, "{", blk->span.start + 1u);
    print_stmts(p, blk, value);
    close_body(p, blk->span.end - 1u, "}");
}

/* The condition of `if` / `while` / `for` / `match` / `with`, followed by ` {` */
static void print_cond(Pr *p, const OcExpr *e) {
    const OcExpr *saved = p->deep_chain;
    p->deep_chain = e;
    print_expr(p, e, 2u);
    p->deep_chain = saved;
}

static void print_if(Pr *p, const OcStmt *s, size_t reserve, bool value) {
    put(p, "if ");
    if (s->as.if_stmt.is_if_let) {
        put(p, "let ");
        put_str(p, s->as.if_stmt.binding_name.name);
        put(p, " = ");
    }
    print_cond(p, s->as.if_stmt.cond);
    put(p, " ");
    const OcStmt *els = s->as.if_stmt.else_branch;
    print_block(p, s->as.if_stmt.then_block, false, els != NULL ? 7u : reserve, value);
    if (els != NULL) {
        put(p, " else ");
        if (els->kind == OC_STMT_IF) {
            print_if(p, els, reserve, value);
        } else {
            print_block(p, els, false, reserve, value);
        }
    }
}

static void print_comptime_if(Pr *p, const OcStmt *s, size_t reserve) {
    put(p, "comptime if ");
    print_cond(p, s->as.comptime_if.cond);
    put(p, " ");
    const OcStmt *els = s->as.comptime_if.else_branch;
    print_block(p, s->as.comptime_if.then_block, false, els != NULL ? 7u : reserve, false);
    if (els != NULL) {
        put(p, " else ");
        if (els->kind == OC_STMT_COMPTIME_IF) {
            print_comptime_if(p, els, reserve);
        } else if (els->kind == OC_STMT_IF) {
            print_if(p, els, reserve, false);
        } else {
            print_block(p, els, false, reserve, false);
        }
    }
}

static void print_match(Pr *p, const OcStmt *s) {
    if (p->flat) {
        p->failed = true;
        return;
    }
    put(p, "match ");
    print_cond(p, s->as.match_stmt.subject);
    put(p, " ");
    size_t n = s->as.match_stmt.arm_count;
    if (n == 0u && !comment_in_span(p, s->span)) {
        put(p, "{}");
        return;
    }
    open_body(p, "{", s->as.match_stmt.subject != NULL ? s->as.match_stmt.subject->span.end : s->span.start);
    for (size_t i = 0; i < n; i++) {
        const OcMatchArm *arm = &s->as.match_stmt.arms[i];
        /* Inside `(` / `[` line breaks are not tokens, so arms need `,` */
        size_t r = p->paren > 0 ? 1u : 0u;
        begin_elem(p, arm->span.start, true);
        print_pattern(p, arm->pattern);
        put(p, " => ");
        if (arm->body_block != NULL) {
            print_block(p, arm->body_block, true, r, true);
        } else if (arm->body_stmt != NULL) {
            print_stmt_core(p, arm->body_stmt, r);
        } else {
            print_expr(p, arm->body_expr, r);
        }
        if (r > 0) put(p, ",");
        end_elem(p, arm->span.end);
    }
    close_body(p, s->span.end - 1u, "}");
}

static void print_binding(Pr *p, const char *kw, const OcStmt *s, size_t reserve) {
    put(p, kw);
    put_str(p, s->as.binding.name.name);
    if (s->as.binding.type_ann != NULL) {
        put(p, ": ");
        print_type(p, s->as.binding.type_ann);
    }
    if (s->as.binding.init != NULL) {
        put(p, " = ");
        print_expr(p, s->as.binding.init, reserve);
    }
}

static void print_stmt_core(Pr *p, const OcStmt *s, size_t reserve) {
    if (s == NULL) {
        p->failed = true;
        return;
    }
    switch (s->kind) {
        case OC_STMT_BLOCK:
            print_block(p, s, false, reserve, false);
            break;
        case OC_STMT_LET:
            print_binding(p, "let ", s, reserve);
            break;
        case OC_STMT_VAR:
            print_binding(p, "var ", s, reserve);
            break;
        case OC_STMT_CONST:
            print_binding(p, "const ", s, reserve);
            break;
        case OC_STMT_RETURN:
            put(p, "return");
            if (s->as.ret.value != NULL) {
                put(p, " ");
                print_expr(p, s->as.ret.value, reserve);
            }
            break;
        case OC_STMT_DEFER:
        case OC_STMT_ERRDEFER: {
            const OcStmt *body = s->as.defer_stmt.body;
            put(p, s->kind == OC_STMT_DEFER ? "defer " : "errdefer ");
            if (body != NULL && body->kind == OC_STMT_BLOCK) {
                print_block(p, body, false, reserve, false);
            } else {
                print_stmt_core(p, body, reserve);
            }
            break;
        }
        case OC_STMT_BREAK:
        case OC_STMT_CONTINUE:
            put(p, s->kind == OC_STMT_BREAK ? "break" : "continue");
            if (s->as.jump.label.name.len > 0) {
                put(p, " ");
                put_str(p, s->as.jump.label.name);
            }
            if (s->as.jump.value != NULL) {
                put(p, " ");
                print_expr(p, s->as.jump.value, reserve);
            }
            break;
        case OC_STMT_ASSERT: {
            OcExpr *args[2] = { s->as.assert_stmt.cond, s->as.assert_stmt.msg };
            put(p, "assert");
            print_args_auto(p, "(", ")", args, args[1] != NULL ? 2u : 1u, s->span, reserve);
            break;
        }
        case OC_STMT_IF:
            print_if(p, s, reserve, false);
            break;
        case OC_STMT_WHILE:
            print_label(p, s);
            put(p, "while ");
            if (s->as.while_stmt.is_while_let) {
                put(p, "let ");
                put_str(p, s->as.while_stmt.binding_name.name);
                put(p, " = ");
            }
            print_cond(p, s->as.while_stmt.cond);
            put(p, " ");
            print_block(p, s->as.while_stmt.body, false, reserve, false);
            break;
        case OC_STMT_FOR:
            print_label(p, s);
            put(p, "for ");
            if (s->as.for_stmt.has_index) {
                put_str(p, s->as.for_stmt.index_var.name);
                put(p, ", ");
            }
            put_str(p, s->as.for_stmt.iter_var.name);
            put(p, " in ");
            print_cond(p, s->as.for_stmt.iterable);
            put(p, " ");
            print_block(p, s->as.for_stmt.body, false, reserve, false);
            break;
        case OC_STMT_LOOP:
            print_label(p, s);
            put(p, "loop ");
            print_block(p, s->as.loop_stmt.body, false, reserve, false);
            break;
        case OC_STMT_MATCH:
            print_match(p, s);
            break;
        case OC_STMT_UNSAFE:
            put(p, "unsafe ");
            print_block(p, s->as.unsafe_stmt.body, false, reserve, false);
            break;
        case OC_STMT_WITH:
            put(p, "with ");
            put_str(p, s->as.with_stmt.binding_name.name);
            put(p, " = ");
            print_cond(p, s->as.with_stmt.init);
            put(p, " ");
            print_block(p, s->as.with_stmt.body, false, reserve, false);
            break;
        case OC_STMT_COMPTIME_IF:
            print_comptime_if(p, s, reserve);
            break;
        case OC_STMT_COMPTIME_ASSERT:
            put(p, "comptime assert(");
            p->paren++;
            print_expr(p, s->as.comptime_assert.cond, 1u);
            if (s->as.comptime_assert.has_msg) {
                put(p, ", ");
                put_str(p, s->as.comptime_assert.msg);
            }
            p->paren--;
            put(p, ")");
            break;
        case OC_STMT_ASSIGN: {
            const char *op = oc_assign_op_str(s->as.assign.op);
            print_expr(p, s->as.assign.lhs, strlen(op) + 2u);
            put(p, " ");
            put(p, op);
            put(p, " ");
            print_expr(p, s->as.assign.rhs, reserve);
            break;
        }
        case OC_STMT_EXPR:
            print_expr(p, s->as.expr_stmt.expr, reserve);
            break;
    }
}

/* --- Declarations --- */

static bool is_primitive_value_type(const OcTypeNode *t) {
    static const char *const names[] = {
        "i8", "i16", "i32", "i64", "isize", "u8", "u16", "u32", "u64", "usize", "bool"
    };
    if (t == NULL || t->kind != OC_TYPE_NAMED || t->as.named.segment_count != 1u) return false;
    for (size_t i = 0; i < OC_ARRAY_LEN(names); i++) {
        if (oc_str_eq_cstr(t->as.named.segments[0].name, names[i])) return true;
    }
    return false;
}

static void print_generic_params(Pr *p, const OcGenericParam *gp, size_t n) {
    if (n == 0u) return;
    put(p, "[");
    p->paren++;
    for (size_t i = 0; i < n; i++) {
        if (i > 0) put(p, ", ");
        if (gp[i].kind == OC_GPARAM_CONST) {
            /* `N: usize` is a constant parameter; other types need `const N: T` */
            if (!is_primitive_value_type(gp[i].value_type)) put(p, "const ");
            put_str(p, gp[i].name.name);
            put(p, ": ");
            print_type(p, gp[i].value_type);
        } else {
            put_str(p, gp[i].name.name);
            for (size_t b = 0; b < gp[i].bound_count; b++) {
                put(p, b == 0 ? ": " : " + ");
                print_type(p, gp[i].bounds[b]);
            }
        }
    }
    p->paren--;
    put(p, "]");
}

static void print_param(Pr *p, const OcParam *pr) {
    if (pr->is_self) {
        put(p, pr->self_kind == OC_SELF_TAKE ? "take self"
                : pr->self_kind == OC_SELF_MUT_REF ? "mut self" : "self");
        return;
    }
    put_str(p, pr->name.name);
    put(p, ": ");
    print_type(p, pr->type);
}

static void print_fn_head(Pr *p, const OcItem *it, bool literal) {
    if (literal) {
        put(p, "fn");
    } else {
        if (it->is_pub) put(p, "pub ");
        if (it->as.fn_decl.is_export) {
            put(p, "export ");
        } else if (it->kind == OC_ITEM_EXTERN_FN) {
            put(p, "extern ");
            if (it->as.fn_decl.abi.len > 0) {
                put_str(p, it->as.fn_decl.abi);
                put(p, " ");
            }
        }
        put(p, "fn ");
        put_str(p, it->as.fn_decl.name.name);
    }
    print_generic_params(p, it->as.fn_decl.generic_params, it->as.fn_decl.generic_param_count);
}

static void print_params(Pr *p, const OcItem *it, bool broken, uint32_t close_pos) {
    const OcParam *ps = it->as.fn_decl.params;
    size_t n = it->as.fn_decl.param_count;
    bool variadic = it->as.fn_decl.is_variadic;
    if (!broken) {
        put(p, "(");
        p->paren++;
        for (size_t i = 0; i < n; i++) {
            if (i > 0) put(p, ", ");
            print_param(p, &ps[i]);
        }
        if (variadic) put(p, n > 0 ? ", ..." : "...");
        p->paren--;
        put(p, ")");
        return;
    }
    open_body(p, "(", n > 0 ? ps[0].span.start : close_pos);
    p->paren++;
    for (size_t i = 0; i < n; i++) {
        begin_elem(p, ps[i].span.start, false);
        print_param(p, &ps[i]);
        put(p, ",");
        end_elem(p, ps[i].span.end);
    }
    if (variadic) {
        if (!p->line_empty) nl(p);
        put(p, "...");
    }
    close_body(p, close_pos, ")");
    p->paren--;
}

static void print_ret(Pr *p, const OcItem *it) {
    if (it->as.fn_decl.ret_type != NULL) {
        put(p, " -> ");
        print_type(p, it->as.fn_decl.ret_type);
    }
}

/* A function declaration, method, interface signature or (`literal`) function literal */
static void print_fn(Pr *p, const OcItem *it, bool literal, size_t reserve) {
    const OcStmt *body = it->as.fn_decl.body;
    uint32_t close_pos = it->as.fn_decl.ret_type != NULL ? it->as.fn_decl.ret_type->span.start
                       : body != NULL ? body->span.start : it->span.end;
    bool broken = false;
    if (!p->flat) {
        size_t n = it->as.fn_decl.param_count;
        bool comment = n > 0 && comment_within(p->ctx, it->as.fn_decl.params[0].span.start, close_pos);
        OcStrBuf buf;
        oc_strbuf_init(&buf);
        Pr s = flat_printer(p, &buf);
        print_fn_head(&s, it, literal);
        print_params(&s, it, false, close_pos);
        print_ret(&s, it);
        broken = comment || s.failed || !fits(p, buf.len + (body != NULL ? 2u : reserve));
        oc_strbuf_free(&buf);
    }
    print_fn_head(p, it, literal);
    print_params(p, it, broken, close_pos);
    print_ret(p, it);
    if (body != NULL) {
        put(p, " ");
        print_block(p, body, literal, reserve, false);
    }
}

static void print_item(Pr *p, const OcItem *it);

static void print_attrs(Pr *p, const OcItem *it) {
    for (size_t i = 0; i < it->attr_count; i++) {
        const OcAttr *a = &it->attrs[i];
        put(p, "@");
        put_str(p, a->name.name);
        if (a->arg_count > 0) {
            print_args_auto(p, "(", ")", a->args, a->arg_count, a->span, 0);
        }
        nl(p);
    }
}

/* Declarations inside `{ }`: methods, interface signatures and impl methods */
static void print_methods(Pr *p, OcItem *const *ms, size_t n, OcSpan span) {
    if (n == 0u && !comment_in_span(p, span)) {
        put(p, "{}");
        return;
    }
    open_body(p, "{", span.start);
    for (size_t i = 0; i < n; i++) {
        begin_elem(p, ms[i]->span.start, true);
        print_item(p, ms[i]);
        end_elem(p, ms[i]->span.end);
    }
    close_body(p, span.end - 1u, "}");
}

static void print_struct(Pr *p, const OcItem *it) {
    if (it->is_pub) put(p, "pub ");
    if (it->as.struct_decl.is_extern) put(p, "extern ");
    put(p, it->as.struct_decl.is_union ? "union " : "struct ");
    put_str(p, it->as.struct_decl.name.name);
    print_generic_params(p, it->as.struct_decl.generic_params, it->as.struct_decl.generic_param_count);
    put(p, " ");
    const OcStructField *fs = it->as.struct_decl.fields;
    OcItem *const *ms = it->as.struct_decl.methods;
    size_t nf = it->as.struct_decl.field_count;
    size_t nm = it->as.struct_decl.method_count;
    if (nf + nm == 0u && !comment_in_span(p, it->span)) {
        put(p, "{}");
        return;
    }
    open_body(p, "{", it->span.start);
    /* Fields and methods are kept apart in the AST: print them in source order */
    size_t fi = 0;
    size_t mi = 0;
    while (fi < nf || mi < nm) {
        bool field = mi >= nm || (fi < nf && fs[fi].span.start < ms[mi]->span.start);
        if (field) {
            const OcStructField *f = &fs[fi++];
            begin_elem(p, f->span.start, true);
            if (f->is_pub) put(p, "pub ");
            put_str(p, f->name.name);
            put(p, ": ");
            print_type(p, f->type);
            if (f->default_value != NULL) {
                put(p, " = ");
                print_expr(p, f->default_value, 1u);
            }
            put(p, ",");
            end_elem(p, f->span.end);
        } else {
            const OcItem *m = ms[mi++];
            begin_elem(p, m->span.start, true);
            print_item(p, m);
            end_elem(p, m->span.end);
        }
    }
    close_body(p, it->span.end - 1u, "}");
}

static void print_enum(Pr *p, const OcItem *it) {
    if (it->is_pub) put(p, "pub ");
    put(p, "enum ");
    put_str(p, it->as.enum_decl.name.name);
    print_generic_params(p, it->as.enum_decl.generic_params, it->as.enum_decl.generic_param_count);
    if (it->as.enum_decl.backing_type != NULL) {
        put(p, ": ");
        print_type(p, it->as.enum_decl.backing_type);
    }
    put(p, " ");
    size_t n = it->as.enum_decl.variant_count;
    if (n == 0u && !comment_in_span(p, it->span)) {
        put(p, "{}");
        return;
    }
    open_body(p, "{", it->span.start);
    for (size_t i = 0; i < n; i++) {
        const OcEnumVariant *v = &it->as.enum_decl.variants[i];
        begin_elem(p, v->span.start, true);
        put_str(p, v->name.name);
        if (v->payload_count > 0) {
            put(p, "(");
            p->paren++;
            for (size_t k = 0; k < v->payload_count; k++) {
                if (k > 0) put(p, ", ");
                print_type(p, v->payload_types[k]);
            }
            p->paren--;
            put(p, ")");
        }
        if (v->value != NULL) {
            put(p, " = ");
            print_expr(p, v->value, 1u);
        }
        put(p, ",");
        end_elem(p, v->span.end);
    }
    close_body(p, it->span.end - 1u, "}");
}

static void print_error_decl(Pr *p, const OcItem *it) {
    if (it->is_pub) put(p, "pub ");
    put(p, "error ");
    put_str(p, it->as.error_decl.name.name);
    put(p, " ");
    size_t n = it->as.error_decl.variant_count;
    if (n == 0u && !comment_in_span(p, it->span)) {
        put(p, "{}");
        return;
    }
    open_body(p, "{", it->span.start);
    for (size_t i = 0; i < n; i++) {
        const OcIdent *v = &it->as.error_decl.variants[i];
        begin_elem(p, v->span.start, true);
        put_str(p, v->name);
        put(p, ",");
        end_elem(p, v->span.end);
    }
    close_body(p, it->span.end - 1u, "}");
}

static void print_item(Pr *p, const OcItem *it) {
    print_attrs(p, it);
    switch (it->kind) {
        case OC_ITEM_IMPORT:
            if (it->is_pub) put(p, "pub ");
            put(p, "import ");
            print_path(p, it->as.import_decl.path, it->as.import_decl.path_count);
            if (it->as.import_decl.has_alias) {
                put(p, " as ");
                put_str(p, it->as.import_decl.alias.name);
            }
            break;
        case OC_ITEM_FN:
        case OC_ITEM_EXTERN_FN:
            print_fn(p, it, false, 0);
            break;
        case OC_ITEM_STRUCT:
            print_struct(p, it);
            break;
        case OC_ITEM_ENUM:
            print_enum(p, it);
            break;
        case OC_ITEM_ERROR:
            print_error_decl(p, it);
            break;
        case OC_ITEM_CONST:
        case OC_ITEM_VAR:
            if (it->is_pub) put(p, "pub ");
            put(p, it->kind == OC_ITEM_VAR ? "var " : "const ");
            put_str(p, it->as.const_decl.name.name);
            if (it->as.const_decl.type_ann != NULL) {
                put(p, ": ");
                print_type(p, it->as.const_decl.type_ann);
            }
            put(p, " = ");
            print_expr(p, it->as.const_decl.value, 0);
            break;
        case OC_ITEM_TYPE_ALIAS:
            if (it->is_pub) put(p, "pub ");
            put(p, "type ");
            put_str(p, it->as.type_alias.name.name);
            put(p, " = ");
            print_type(p, it->as.type_alias.target);
            break;
        case OC_ITEM_INTERFACE:
            if (it->is_pub) put(p, "pub ");
            put(p, "interface ");
            put_str(p, it->as.interface_decl.name.name);
            print_generic_params(p, it->as.interface_decl.generic_params,
                                 it->as.interface_decl.generic_param_count);
            put(p, " ");
            print_methods(p, it->as.interface_decl.methods, it->as.interface_decl.method_count, it->span);
            break;
        case OC_ITEM_IMPL:
            put(p, "impl");
            print_generic_params(p, it->as.impl_decl.generic_params, it->as.impl_decl.generic_param_count);
            put(p, " ");
            print_type(p, it->as.impl_decl.iface);
            put(p, " for ");
            print_type(p, it->as.impl_decl.target);
            put(p, " ");
            print_methods(p, it->as.impl_decl.methods, it->as.impl_decl.method_count, it->span);
            break;
    }
}

static void print_module(Pr *p, const OcModule *mod) {
    for (size_t i = 0; i < mod->item_count; i++) {
        const OcItem *it = mod->items[i];
        if (is_fnlit_item(it)) continue; /* printed where the literal is used */
        uint32_t lead = it->span.start;
        for (size_t a = 0; a < it->attr_count; a++) {
            if (it->attrs[a].span.start < lead) lead = it->attrs[a].span.start;
        }
        begin_elem(p, lead, true);
        print_item(p, it);
        end_elem(p, it->span.end);
    }
    flush_comments(p, UINT32_MAX);
    if (!p->line_empty) nl(p);
}

/* --- Driver --- */

typedef struct {
    OcTokenList tokens;
    OcModule mod;
    bool has_mod;
} FmtParsed;

static void parsed_free(FmtParsed *fp) {
    if (fp->has_mod) oc_module_destroy(&fp->mod);
    oc_token_list_free(&fp->tokens);
    fp->has_mod = false;
}

/* Lexes and parses `src`; false if there were errors (reported into `diag`) */
static bool parse_for_fmt(const OcSourceFile *src, OcDiagEngine *diag, FmtParsed *fp) {
    memset(fp, 0, sizeof(*fp));
    oc_token_list_init(&fp->tokens);
    OcLexer lex;
    oc_lexer_init(&lex, src, diag);
    if (!oc_lexer_tokenize_all(&lex, &fp->tokens)) {
        oc_diag_report(diag, OC_DIAG_ERROR, src, oc_span_make(0, 0), "out of memory while tokenizing");
        return false;
    }
    bool ok = oc_parse_module(src, &fp->tokens, diag, &fp->mod);
    fp->has_mod = true;
    return ok && !oc_diag_has_errors(diag);
}

static bool comment_text_eq(const OcSourceFile *a, const FmtComment *ca,
                            const OcSourceFile *b, const FmtComment *cb) {
    uint32_t i = ca->start;
    uint32_t j = cb->start;
    for (;;) {
        while (i < ca->end && a->content[i] == '\r') i++;
        while (j < cb->end && b->content[j] == '\r') j++;
        if (i >= ca->end || j >= cb->end) return i >= ca->end && j >= cb->end;
        if (a->content[i] != b->content[j]) return false;
        i++;
        j++;
    }
}

/* Parses the output again: NULL if it has the same AST and comments, else the reason */
static const char *verify_output(const OcSourceFile *src, const OcModule *mod, const FmtComments *comments,
                                 const OcStrBuf *out) {
    OcSourceFile again;
    if (oc_source_from_memory(src->path, oc_strbuf_as_str(out), &again) != OC_FILE_OK) {
        return "could not be read back";
    }
    OcDiagEngine diag;
    oc_diag_init(&diag);
    FmtParsed fp;
    const char *why = NULL;
    if (!parse_for_fmt(&again, &diag, &fp)) {
        why = "does not parse";
    } else if (!oc_ast_module_equal(mod, &fp.mod)) {
        why = "has a different syntax tree";
    } else {
        FmtComments got = { NULL, 0, 0 };
        if (!collect_comments(&again, &fp.tokens, &got) || got.count != comments->count) {
            why = "lost a comment";
        } else {
            for (size_t i = 0; i < got.count && why == NULL; i++) {
                if (!comment_text_eq(src, &comments->items[i], &again, &got.items[i])) {
                    why = "changed a comment";
                }
            }
        }
        comments_free(&got);
    }
    parsed_free(&fp);
    oc_diag_destroy(&diag);
    oc_source_free(&again);
    return why;
}

/* A file whose first line ends in `\r\n` keeps that line ending */
static bool uses_crlf(const OcSourceFile *src) {
    for (uint32_t i = 0; i < src->len; i++) {
        if (src->content[i] == '\n') return i > 0 && src->content[i - 1u] == '\r';
    }
    return false;
}

static void to_crlf(OcStrBuf *out) {
    OcStrBuf conv;
    oc_strbuf_init(&conv);
    for (size_t i = 0; i < out->len; i++) {
        if (out->data[i] == '\n' && (i == 0 || out->data[i - 1u] != '\r')) {
            oc_strbuf_push_char(&conv, '\r');
        }
        oc_strbuf_push_char(&conv, out->data[i]);
    }
    oc_strbuf_free(out);
    *out = conv;
}

OcFmtStatus oc_fmt_source(const OcSourceFile *src, OcDiagEngine *diag, OcStrBuf *out) {
    OC_ASSERT(src != NULL && diag != NULL && out != NULL);
    oc_strbuf_clear(out);

    FmtParsed fp;
    if (!parse_for_fmt(src, diag, &fp)) {
        parsed_free(&fp);
        return OC_FMT_PARSE_ERROR;
    }

    FmtComments comments = { NULL, 0, 0 };
    const OcItem **fnlits = (const OcItem **)calloc(fp.mod.item_count + 1u, sizeof(const OcItem *));
    OC_ASSERT(fnlits != NULL);
    size_t fnlit_count = 0;
    for (size_t i = 0; i < fp.mod.item_count; i++) {
        if (is_fnlit_item(fp.mod.items[i])) fnlits[fnlit_count++] = fp.mod.items[i];
    }

    const char *why = NULL;
    if (!collect_comments(src, &fp.tokens, &comments)) {
        why = "ran out of memory";
    } else {
        FmtCtx ctx = {
            .src = src,
            .comments = comments.items,
            .comment_count = comments.count,
            .next_comment = 0,
            .fnlits = fnlits,
            .fnlit_count = fnlit_count
        };
        Pr pr = {
            .ctx = &ctx,
            .out = out,
            .indent = 0,
            .col = 0,
            .line_empty = true,
            .flat = false,
            .failed = false,
            .paren = 0,
            .block_start = true,
            .last_end = 0,
            .deep_chain = NULL
        };
        print_module(&pr, &fp.mod);
        why = pr.failed ? "could not be printed" : verify_output(src, &fp.mod, &comments, out);
    }

    free((void *)fnlits);
    comments_free(&comments);
    parsed_free(&fp);
    if (why == NULL && uses_crlf(src)) to_crlf(out);
    if (why != NULL) {
        oc_diag_report(diag, OC_DIAG_ERROR, src, oc_span_make(0, 0),
                       "internal formatter error: the formatted program %s; the file was not changed",
                       why);
        oc_strbuf_clear(out);
        return OC_FMT_INTERNAL_ERROR;
    }
    return OC_FMT_OK;
}

/* --- `oc fmt` --- */

typedef struct {
    bool check;      /* report unformatted files instead of rewriting them */
    bool to_stdout;  /* print the formatted source instead of rewriting files */
    size_t changed;
    size_t failed;
} FmtRun;

static void set_stdout_binary(void) {
#if defined(_WIN32)
    /* Keep `\n` line endings when printing to standard output */
    (void)_setmode(_fileno(stdout), _O_BINARY);
#endif
}

static bool read_stdin(OcStrBuf *buf) {
    char chunk[4096];
    size_t n;
    while ((n = fread(chunk, 1u, sizeof(chunk), stdin)) > 0) {
        if (!oc_strbuf_push_str(buf, oc_str_from_parts(chunk, n))) return false;
    }
    return !ferror(stdin);
}

static bool write_file(const char *path, OcStr content) {
    FILE *f = fopen(path, "wb");
    if (f == NULL) return false;
    bool ok = content.len == 0 || fwrite(content.data, 1u, content.len, f) == content.len;
    if (fclose(f) != 0) ok = false;
    return ok;
}

static void fmt_file(FmtRun *run, const char *path) {
    bool from_stdin = strcmp(path, "-") == 0;
    OcSourceFile src;
    OcFileError err;
    if (from_stdin) {
        OcStrBuf in;
        oc_strbuf_init(&in);
        if (!read_stdin(&in)) {
            fprintf(stderr, "oc fmt: could not read standard input\n");
            oc_strbuf_free(&in);
            run->failed++;
            return;
        }
        err = oc_source_from_memory("<stdin>", oc_strbuf_as_str(&in), &src);
        oc_strbuf_free(&in);
    } else {
        err = oc_source_load(path, &src);
    }
    if (err != OC_FILE_OK) {
        fprintf(stderr, "oc fmt: could not open '%s': %s\n", path, oc_file_error_str(err));
        run->failed++;
        return;
    }

    OcDiagEngine diag;
    oc_diag_init(&diag);
    OcStrBuf out;
    oc_strbuf_init(&out);
    OcFmtStatus st = oc_fmt_source(&src, &diag, &out);
    oc_diag_print_all(&diag, stderr);
    if (st != OC_FMT_OK) {
        run->failed++;
    } else {
        OcStr text = oc_strbuf_as_str(&out);
        bool same = text.len == src.len && (text.len == 0 || memcmp(text.data, src.content, text.len) == 0);
        if (run->check) {
            if (!same) {
                printf("%s\n", path);
                run->changed++;
            }
        } else if (run->to_stdout || from_stdin) {
            set_stdout_binary();
            if (text.len > 0) fwrite(text.data, 1u, text.len, stdout);
            fflush(stdout);
        } else if (!same) {
            if (write_file(path, text)) {
                printf("%s\n", path);
                run->changed++;
            } else {
                fprintf(stderr, "oc fmt: could not write '%s'\n", path);
                run->failed++;
            }
        }
    }
    oc_strbuf_free(&out);
    oc_diag_destroy(&diag);
    oc_source_free(&src);
}

static void fmt_path(FmtRun *run, const char *path);

typedef struct {
    FmtRun *run;
    const char *dir;
} FmtDirVisit;

static void fmt_dir_entry(const char *name, bool is_dir, void *user) {
    const FmtDirVisit *v = (const FmtDirVisit *)user;
    if (name[0] == '.') return; /* hidden files and directories */
    size_t name_len = strlen(name);
    if (!is_dir && (name_len < 4u || strcmp(name + name_len - 4u, ".oct") != 0)) return;
    size_t dl = strlen(v->dir);
    char *full = (char *)malloc(dl + name_len + 2u);
    OC_ASSERT(full != NULL);
    memcpy(full, v->dir, dl);
    size_t k = dl;
    if (k > 0 && full[k - 1u] != '/' && full[k - 1u] != '\\') full[k++] = '/';
    memcpy(full + k, name, name_len + 1u);
    if (is_dir) {
        fmt_path(v->run, full);
    } else {
        fmt_file(v->run, full);
    }
    free(full);
}

static void fmt_path(FmtRun *run, const char *path) {
    if (strcmp(path, "-") != 0 && oc_fs_is_dir(path)) {
        FmtDirVisit v = { run, path };
        if (!oc_fs_list_dir(path, fmt_dir_entry, &v)) {
            fprintf(stderr, "oc fmt: could not read directory '%s'\n", path);
            run->failed++;
        }
        return;
    }
    fmt_file(run, path);
}

static void print_fmt_usage(FILE *stream) {
    fprintf(stream,
            "Usage: oc fmt [--check | --stdout] <path>...\n"
            "\n"
            "Formats Octopus source files in place. A directory is searched for '.oct'\n"
            "files recursively; '-' reads standard input and prints to standard output.\n"
            "Rewritten files are listed on standard output.\n"
            "\n"
            "Options:\n"
            "  --check     Change nothing; list the files that are not formatted and exit 1\n"
            "              if there are any\n"
            "  --stdout    Print the formatted source instead of rewriting the files\n"
            "  -h, --help  Show this help message\n");
}

int oc_cmd_fmt(int argc, char **argv) {
    FmtRun run = { false, false, 0, 0 };
    const char *paths[256];
    size_t path_count = 0;
    for (int i = 0; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_fmt_usage(stdout);
            return 0;
        }
        if (strcmp(arg, "--check") == 0) {
            run.check = true;
        } else if (strcmp(arg, "--stdout") == 0) {
            run.to_stdout = true;
        } else if (arg[0] == '-' && arg[1] != '\0') {
            fprintf(stderr, "oc fmt: unknown option '%s'\n", arg);
            print_fmt_usage(stderr);
            return 2;
        } else if (path_count < OC_ARRAY_LEN(paths)) {
            paths[path_count++] = arg;
        } else {
            fprintf(stderr, "oc fmt: too many paths (maximum 256)\n");
            return 2;
        }
    }
    if (run.check && run.to_stdout) {
        fprintf(stderr, "oc fmt: '--check' and '--stdout' cannot be combined\n");
        return 2;
    }
    if (path_count == 0) {
        print_fmt_usage(stderr);
        return 2;
    }
    for (size_t i = 0; i < path_count; i++) {
        fmt_path(&run, paths[i]);
    }
    fflush(stdout);
    if (run.failed > 0) return 1;
    return run.check && run.changed > 0 ? 1 : 0;
}
