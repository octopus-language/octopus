#include "tools/fmt.h"
#include "common/diag.h"
#include "common/fs.h"
#include "backend/driver.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static bool is_ident_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

static bool is_word_before_unary(OcStr prev_tok) {
    if (prev_tok.len == 0) return true;
    char last = prev_tok.data[prev_tok.len - 1u];
    if (last == '(' || last == '[' || last == '{' || last == ',' ||
        last == ';' || last == ':' || last == '=' || last == '+' ||
        last == '-' || last == '*' || last == '/' || last == '%' ||
        last == '&' || last == '|' || last == '^' || last == '!' ||
        last == '~' || last == '<' || last == '>' || last == '?') {
        return true;
    }
    return oc_str_eq_cstr(prev_tok, "return") || oc_str_eq_cstr(prev_tok, "if") ||
           oc_str_eq_cstr(prev_tok, "while") || oc_str_eq_cstr(prev_tok, "in") ||
           oc_str_eq_cstr(prev_tok, "and") || oc_str_eq_cstr(prev_tok, "or") ||
           oc_str_eq_cstr(prev_tok, "not") || oc_str_eq_cstr(prev_tok, "orelse") ||
           oc_str_eq_cstr(prev_tok, "try") || oc_str_eq_cstr(prev_tok, "comptime");
}

static void push_indent(OcStrBuf *out, int level) {
    for (int i = 0; i < level; i++) {
        oc_strbuf_push_cstr(out, "    ");
    }
}

static void format_code_line(OcStr line, OcStrBuf *out) {
    size_t i = 0;
    size_t n = line.len;
    OcStr prev_tok = { NULL, 0 };
    bool prev_was_space = true;

    while (i < n) {
        char c = line.data[i];

        /* Skip horizontal whitespace */
        if (c == ' ' || c == '\t' || c == '\r') {
            i++;
            continue;
        }

        /* Line comment */
        if (c == '/' && i + 1u < n && line.data[i + 1u] == '/') {
            if (!prev_was_space && out->len > 0 && out->data[out->len - 1u] != '\n') {
                oc_strbuf_push_char(out, ' ');
            }
            OcStr rest = oc_str_slice(line, i, n);
            while (rest.len > 0 && (rest.data[rest.len - 1u] == ' ' || rest.data[rest.len - 1u] == '\t' || rest.data[rest.len - 1u] == '\r')) {
                rest.len--;
            }
            oc_strbuf_push_str(out, rest);
            return;
        }

        /* String or char literal */
        if (c == '"' || c == '\'') {
            if (!prev_was_space && prev_tok.len > 0) {
                char pl = prev_tok.data[prev_tok.len - 1u];
                if (is_ident_char(pl) || pl == ',' || pl == ':') {
                    oc_strbuf_push_char(out, ' ');
                }
            }
            size_t start = i++;
            while (i < n) {
                if (line.data[i] == '\\' && i + 1u < n) {
                    i += 2u;
                    continue;
                }
                if (line.data[i] == c) {
                    i++;
                    break;
                }
                i++;
            }
            OcStr lit = oc_str_slice(line, start, i);
            oc_strbuf_push_str(out, lit);
            prev_tok = lit;
            prev_was_space = false;
            continue;
        }

        /* Identifier or number */
        if (is_ident_char(c)) {
            size_t start = i;
            while (i < n && (is_ident_char(line.data[i]) ||
                             (line.data[i] == '.' && isdigit((unsigned char)c) &&
                              i + 1u < n && isdigit((unsigned char)line.data[i + 1u])))) {
                i++;
            }
            OcStr tok = oc_str_slice(line, start, i);
            if (!prev_was_space && prev_tok.len > 0) {
                char pl = prev_tok.data[prev_tok.len - 1u];
                if (is_ident_char(pl) || pl == ',' || pl == ':' || pl == ';' ||
                    pl == ')' || pl == '}' ||
                    (pl == ']' && !oc_str_eq_cstr(prev_tok, "[]") && !oc_str_eq_cstr(prev_tok, "[*]"))) {
                    oc_strbuf_push_char(out, ' ');
                }
            }
            oc_strbuf_push_str(out, tok);
            prev_tok = tok;
            prev_was_space = false;
            continue;
        }

        /* Multi-character operators & punctuation */
        if (i + 2u < n && memcmp(line.data + i, "..=", 3u) == 0) {
            oc_strbuf_push_cstr(out, "..=");
            prev_tok = oc_str_slice(line, i, i + 3u);
            prev_was_space = false;
            i += 3u;
            continue;
        }
        if (i + 2u < n && (memcmp(line.data + i, "<<=", 3u) == 0 || memcmp(line.data + i, ">>=", 3u) == 0)) {
            if (!prev_was_space) oc_strbuf_push_char(out, ' ');
            oc_strbuf_push_str(out, oc_str_slice(line, i, i + 3u));
            oc_strbuf_push_char(out, ' ');
            prev_tok = oc_str_slice(line, i, i + 3u);
            prev_was_space = true;
            i += 3u;
            continue;
        }
        if (i + 2u < n && memcmp(line.data + i, "[*]", 3u) == 0) {
            if (!prev_was_space && prev_tok.len > 0 && (prev_tok.data[prev_tok.len - 1u] == ':' || prev_tok.data[prev_tok.len - 1u] == ',')) {
                oc_strbuf_push_char(out, ' ');
            }
            oc_strbuf_push_cstr(out, "[*]");
            prev_tok = oc_str_slice(line, i, i + 3u);
            prev_was_space = false;
            i += 3u;
            continue;
        }
        if (i + 1u < n) {
            OcStr two = oc_str_slice(line, i, i + 2u);
            if (oc_str_eq_cstr(two, "..") || oc_str_eq_cstr(two, ".*")) {
                oc_strbuf_push_str(out, two);
                prev_tok = two;
                prev_was_space = false;
                i += 2u;
                continue;
            }
            if (oc_str_eq_cstr(two, "[]")) {
                if (!prev_was_space && prev_tok.len > 0 && (prev_tok.data[prev_tok.len - 1u] == ':' || prev_tok.data[prev_tok.len - 1u] == ',')) {
                    oc_strbuf_push_char(out, ' ');
                }
                oc_strbuf_push_cstr(out, "[]");
                prev_tok = two;
                prev_was_space = false;
                i += 2u;
                continue;
            }
            if (oc_str_eq_cstr(two, "->") || oc_str_eq_cstr(two, "=>") ||
                oc_str_eq_cstr(two, "==") || oc_str_eq_cstr(two, "!=") ||
                oc_str_eq_cstr(two, "<=") || oc_str_eq_cstr(two, ">=") ||
                oc_str_eq_cstr(two, "+=") || oc_str_eq_cstr(two, "-=") ||
                oc_str_eq_cstr(two, "*=") || oc_str_eq_cstr(two, "/=") ||
                oc_str_eq_cstr(two, "%=") || oc_str_eq_cstr(two, "&=") ||
                oc_str_eq_cstr(two, "|=") || oc_str_eq_cstr(two, "^=") ||
                oc_str_eq_cstr(two, "+%") || oc_str_eq_cstr(two, "-%") ||
                oc_str_eq_cstr(two, "*%") || oc_str_eq_cstr(two, "<<") ||
                oc_str_eq_cstr(two, ">>") || oc_str_eq_cstr(two, "&&") ||
                oc_str_eq_cstr(two, "||")) {
                if (!prev_was_space) oc_strbuf_push_char(out, ' ');
                oc_strbuf_push_str(out, two);
                oc_strbuf_push_char(out, ' ');
                prev_tok = two;
                prev_was_space = true;
                i += 2u;
                continue;
            }
        }

        /* Single-character tokens */
        OcStr one = oc_str_slice(line, i, i + 1u);
        if (c == ',') {
            oc_strbuf_push_cstr(out, ", ");
            prev_tok = one;
            prev_was_space = true;
            i++;
            continue;
        }
        if (c == ':') {
            oc_strbuf_push_cstr(out, ": ");
            prev_tok = one;
            prev_was_space = true;
            i++;
            continue;
        }
        if (c == '{') {
            if (!prev_was_space && prev_tok.len > 0 && prev_tok.data[0] != '(' && prev_tok.data[0] != '[') {
                oc_strbuf_push_char(out, ' ');
            }
            oc_strbuf_push_char(out, '{');
            /* Space after `{` if inline struct literal / single-line block has more tokens */
            size_t look = i + 1u;
            while (look < n && (line.data[look] == ' ' || line.data[look] == '\t')) look++;
            if (look < n && line.data[look] != '}' && line.data[look] != '\r') {
                oc_strbuf_push_char(out, ' ');
                prev_was_space = true;
            } else {
                prev_was_space = false;
            }
            prev_tok = one;
            i++;
            continue;
        }
        if (c == '}') {
            if (!prev_was_space && out->len > 0 && out->data[out->len - 1u] != '{' && out->data[out->len - 1u] != ' ') {
                oc_strbuf_push_char(out, ' ');
            }
            oc_strbuf_push_char(out, '}');
            prev_tok = one;
            prev_was_space = false;
            i++;
            continue;
        }
        if (c == '=' || c == '+' || c == '/' || c == '%' || c == '^' || c == '|' || c == '<' || c == '>') {
            if (!prev_was_space) oc_strbuf_push_char(out, ' ');
            oc_strbuf_push_char(out, c);
            oc_strbuf_push_char(out, ' ');
            prev_tok = one;
            prev_was_space = true;
            i++;
            continue;
        }
        if (c == '-' || c == '*' || c == '&') {
            if (is_word_before_unary(prev_tok)) {
                if (!prev_was_space && prev_tok.len > 0 &&
                    (is_ident_char(prev_tok.data[prev_tok.len - 1u]) || prev_tok.data[prev_tok.len - 1u] == ',')) {
                    oc_strbuf_push_char(out, ' ');
                }
                oc_strbuf_push_char(out, c);
                prev_was_space = false;
            } else {
                if (!prev_was_space) oc_strbuf_push_char(out, ' ');
                oc_strbuf_push_char(out, c);
                oc_strbuf_push_char(out, ' ');
                prev_was_space = true;
            }
            prev_tok = one;
            i++;
            continue;
        }

        /* Default punctuation: (, ), [, ], ., ?, !, ~, @, ; */
        oc_strbuf_push_char(out, c);
        prev_tok = one;
        prev_was_space = (c == ';');
        if (c == ';' && i + 1u < n) {
            size_t look = i + 1u;
            while (look < n && (line.data[look] == ' ' || line.data[look] == '\t')) look++;
            if (look < n && line.data[look] != '\r') {
                oc_strbuf_push_char(out, ' ');
            }
        }
        i++;
    }

    /* Strip trailing spaces on this line */
    while (out->len > 0 && out->data[out->len - 1u] == ' ') {
        out->len--;
        out->data[out->len] = '\0';
    }
}

void oc_format_source(OcStr src, OcStrBuf *out) {
    OC_ASSERT(out != NULL);

    int indent = 0;
    int blank_run = 0;
    bool in_block_comment = false;

    const char *p = src.data;
    const char *end = src.data + src.len;

    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t len = nl != NULL ? (size_t)(nl - p) : (size_t)(end - p);
        OcStr raw = oc_str_from_parts(p, len);
        p = nl != NULL ? (nl + 1) : end;

        /* Trim leading/trailing whitespace */
        while (raw.len > 0 && (raw.data[0] == ' ' || raw.data[0] == '\t' || raw.data[0] == '\r')) {
            raw.data++;
            raw.len--;
        }
        while (raw.len > 0 && (raw.data[raw.len - 1u] == ' ' || raw.data[raw.len - 1u] == '\t' || raw.data[raw.len - 1u] == '\r')) {
            raw.len--;
        }

        if (raw.len == 0) {
            if (out->len > 0 && blank_run == 0) {
                oc_strbuf_push_char(out, '\n');
                blank_run++;
            }
            continue;
        }
        blank_run = 0;

        if (in_block_comment) {
            push_indent(out, indent);
            oc_strbuf_push_str(out, raw);
            oc_strbuf_push_char(out, '\n');
            if (strstr(raw.data, "*/") != NULL &&
                (const char *)strstr(raw.data, "*/") < raw.data + raw.len) {
                in_block_comment = false;
            }
            continue;
        }

        if (raw.len >= 2u && raw.data[0] == '/' && raw.data[1] == '*') {
            push_indent(out, indent);
            oc_strbuf_push_str(out, raw);
            oc_strbuf_push_char(out, '\n');
            bool closed = false;
            for (size_t k = 2u; k + 1u < raw.len; k++) {
                if (raw.data[k] == '*' && raw.data[k + 1u] == '/') {
                    closed = true;
                    break;
                }
            }
            if (!closed) in_block_comment = true;
            continue;
        }

        /* Count leading closing braces to dedent before printing */
        size_t leading_close = 0;
        while (leading_close < raw.len && raw.data[leading_close] == '}') leading_close++;
        int line_indent = indent - (int)leading_close;
        if (line_indent < 0) line_indent = 0;

        push_indent(out, line_indent);
        format_code_line(raw, out);
        oc_strbuf_push_char(out, '\n');

        /* Update brace nesting for next line (ignoring strings, chars, and `//` comments) */
        bool in_str = false, in_chr = false;
        for (size_t k = 0; k < raw.len; k++) {
            char c = raw.data[k];
            if (in_str) {
                if (c == '\\' && k + 1u < raw.len) { k++; continue; }
                if (c == '"') in_str = false;
                continue;
            }
            if (in_chr) {
                if (c == '\\' && k + 1u < raw.len) { k++; continue; }
                if (c == '\'') in_chr = false;
                continue;
            }
            if (c == '/' && k + 1u < raw.len && raw.data[k + 1u] == '/') break;
            if (c == '"') { in_str = true; continue; }
            if (c == '\'') { in_chr = true; continue; }
            if (c == '{') indent++;
            else if (c == '}' && indent > 0) indent--;
        }
    }

    /* Trim extra trailing blank lines, keep exactly one trailing newline if non-empty */
    while (out->len >= 2u && out->data[out->len - 1u] == '\n' && out->data[out->len - 2u] == '\n') {
        out->len--;
        out->data[out->len] = '\0';
    }
}

int oc_cmd_fmt(int argc, char **argv) {
    bool write_inplace = false;
    bool check_only = false;
    const char *path = NULL;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--write") == 0 || strcmp(argv[i], "-w") == 0) {
            write_inplace = true;
        } else if (strcmp(argv[i], "--check") == 0) {
            check_only = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            fprintf(stdout,
                    "Usage: oc fmt [options] <file.oct>\n"
                    "\n"
                    "Options:\n"
                    "  -w, --write   Rewrite file in place\n"
                    "  --check       Exit with status 1 if file is not formatted\n");
            return 0;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "oc fmt: unknown option '%s'\n", argv[i]);
            return 1;
        } else {
            path = argv[i];
        }
    }

    if (path == NULL) {
        fprintf(stderr, "oc fmt: missing input file\n");
        return 1;
    }

    OcSourceFile src;
    OcFileError err = oc_source_load(path, &src);
    if (err != OC_FILE_OK) {
        fprintf(stderr, "oc fmt: could not open '%s': %s\n", path, oc_file_error_str(err));
        return 1;
    }

    OcStrBuf formatted;
    oc_strbuf_init(&formatted);
    oc_format_source(oc_str_from_parts(src.content, src.len), &formatted);

    int rc = 0;
    bool differs = !oc_str_eq(oc_str_from_parts(src.content, src.len), oc_strbuf_as_str(&formatted));

    if (check_only) {
        if (differs) {
            fprintf(stderr, "oc fmt: '%s' needs formatting\n", path);
            rc = 1;
        }
    } else if (write_inplace) {
        if (differs) {
            OcDiagEngine diag;
            oc_diag_init(&diag);
            if (!oc_write_text_file(path, oc_strbuf_as_str(&formatted), &diag)) {
                oc_diag_print_all(&diag, stderr);
                rc = 1;
            }
            oc_diag_destroy(&diag);
        }
    } else {
        fwrite(oc_strbuf_cstr(&formatted), 1u, formatted.len, stdout);
    }

    oc_strbuf_free(&formatted);
    oc_source_free(&src);
    return rc;
}
