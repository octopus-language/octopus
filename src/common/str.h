#ifndef OC_COMMON_STR_H
#define OC_COMMON_STR_H

#include "common/common.h"
#include <stdarg.h>

/* Non-owning immutable string view (not guaranteed NUL-terminated) */
typedef struct {
    const char *data;
    size_t len;
} OcStr;

#define OC_STR_LIT(lit) ((OcStr){ .data = (lit), .len = sizeof(lit) - 1u })
#define OC_STR_FMT "%.*s"
#define OC_STR_ARG(s) (int)(s).len, ((s).data != NULL ? (s).data : "")

OcStr oc_str_from_cstr(const char *cstr);
OcStr oc_str_from_parts(const char *data, size_t len);
bool oc_str_eq(OcStr a, OcStr b);
bool oc_str_eq_cstr(OcStr a, const char *b);
bool oc_str_starts_with(OcStr s, OcStr prefix);
bool oc_str_ends_with(OcStr s, OcStr suffix);
OcStr oc_str_slice(OcStr s, size_t start, size_t end);
uint64_t oc_str_hash(OcStr s);

/* Owned dynamic string buffer (always NUL-terminated when data != NULL) */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} OcStrBuf;

void oc_strbuf_init(OcStrBuf *buf);
void oc_strbuf_free(OcStrBuf *buf);
void oc_strbuf_clear(OcStrBuf *buf);
bool oc_strbuf_reserve(OcStrBuf *buf, size_t additional);
bool oc_strbuf_push_char(OcStrBuf *buf, char c);
bool oc_strbuf_push_str(OcStrBuf *buf, OcStr s);
bool oc_strbuf_push_cstr(OcStrBuf *buf, const char *cstr);
bool oc_strbuf_push_vfmt(OcStrBuf *buf, const char *fmt, va_list args);
bool oc_strbuf_push_fmt(OcStrBuf *buf, const char *fmt, ...);
OcStr oc_strbuf_as_str(const OcStrBuf *buf);
const char *oc_strbuf_cstr(const OcStrBuf *buf);

#endif /* OC_COMMON_STR_H */
