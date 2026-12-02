#include "common/str.h"

#include <string.h>

OcStr oc_str_from_cstr(const char *cstr) {
    if (cstr == NULL) {
        return (OcStr){ .data = "", .len = 0 };
    }
    return (OcStr){ .data = cstr, .len = strlen(cstr) };
}

OcStr oc_str_from_parts(const char *data, size_t len) {
    if (data == NULL || len == 0) {
        return (OcStr){ .data = "", .len = 0 };
    }
    return (OcStr){ .data = data, .len = len };
}

bool oc_str_eq(OcStr a, OcStr b) {
    if (a.len != b.len) {
        return false;
    }
    if (a.len == 0) {
        return true;
    }
    return memcmp(a.data, b.data, a.len) == 0;
}

bool oc_str_eq_cstr(OcStr a, const char *b) {
    return oc_str_eq(a, oc_str_from_cstr(b));
}

bool oc_str_starts_with(OcStr s, OcStr prefix) {
    if (prefix.len > s.len) {
        return false;
    }
    if (prefix.len == 0) {
        return true;
    }
    return memcmp(s.data, prefix.data, prefix.len) == 0;
}

bool oc_str_ends_with(OcStr s, OcStr suffix) {
    if (suffix.len > s.len) {
        return false;
    }
    if (suffix.len == 0) {
        return true;
    }
    return memcmp(s.data + (s.len - suffix.len), suffix.data, suffix.len) == 0;
}

OcStr oc_str_slice(OcStr s, size_t start, size_t end) {
    if (start > s.len) {
        start = s.len;
    }
    if (end > s.len) {
        end = s.len;
    }
    if (end <= start) {
        return (OcStr){ .data = s.data + start, .len = 0 };
    }
    return (OcStr){ .data = s.data + start, .len = end - start };
}

uint64_t oc_str_hash(OcStr s) {
    /* 64-bit FNV-1a */
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < s.len; i++) {
        hash ^= (uint64_t)(unsigned char)s.data[i];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

void oc_strbuf_init(OcStrBuf *buf) {
    OC_ASSERT(buf != NULL);
    buf->data = NULL;
    buf->len = 0;
    buf->cap = 0;
}

void oc_strbuf_free(OcStrBuf *buf) {
    if (buf == NULL) {
        return;
    }
    free(buf->data);
    buf->data = NULL;
    buf->len = 0;
    buf->cap = 0;
}

void oc_strbuf_clear(OcStrBuf *buf) {
    OC_ASSERT(buf != NULL);
    buf->len = 0;
    if (buf->data != NULL) {
        buf->data[0] = '\0';
    }
}

bool oc_strbuf_reserve(OcStrBuf *buf, size_t additional) {
    OC_ASSERT(buf != NULL);
    if (buf->len >= SIZE_MAX || additional > (SIZE_MAX - 1u) - buf->len) {
        return false;
    }
    size_t required = buf->len + additional + 1u;
    if (required <= buf->cap) {
        return true;
    }

    size_t new_cap = buf->cap == 0 ? 64u : buf->cap;
    while (new_cap < required) {
        if (new_cap > SIZE_MAX / 2u) {
            new_cap = required;
            break;
        }
        new_cap *= 2u;
    }

    char *new_data = (char *)realloc(buf->data, new_cap);
    if (new_data == NULL) {
        return false;
    }
    buf->data = new_data;
    buf->cap = new_cap;
    if (buf->len == 0) {
        buf->data[0] = '\0';
    }
    return true;
}

bool oc_strbuf_push_char(OcStrBuf *buf, char c) {
    if (!oc_strbuf_reserve(buf, 1u)) {
        return false;
    }
    buf->data[buf->len++] = c;
    buf->data[buf->len] = '\0';
    return true;
}

bool oc_strbuf_push_str(OcStrBuf *buf, OcStr s) {
    if (s.len == 0) {
        return true;
    }
    if (!oc_strbuf_reserve(buf, s.len)) {
        return false;
    }
    memcpy(buf->data + buf->len, s.data, s.len);
    buf->len += s.len;
    buf->data[buf->len] = '\0';
    return true;
}

bool oc_strbuf_push_cstr(OcStrBuf *buf, const char *cstr) {
    return oc_strbuf_push_str(buf, oc_str_from_cstr(cstr));
}

bool oc_strbuf_push_vfmt(OcStrBuf *buf, const char *fmt, va_list args) {
    OC_ASSERT(buf != NULL);
    OC_ASSERT(fmt != NULL);

    va_list copy;
    va_copy(copy, args);
    int needed = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);

    if (needed < 0) {
        return false;
    }
    size_t add = (size_t)needed;
    if (!oc_strbuf_reserve(buf, add)) {
        return false;
    }
    int written = vsnprintf(buf->data + buf->len, add + 1u, fmt, args);
    if (written < 0) {
        return false;
    }
    buf->len += (size_t)written;
    return true;
}

bool oc_strbuf_push_fmt(OcStrBuf *buf, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    bool ok = oc_strbuf_push_vfmt(buf, fmt, args);
    va_end(args);
    return ok;
}

OcStr oc_strbuf_as_str(const OcStrBuf *buf) {
    OC_ASSERT(buf != NULL);
    if (buf->data == NULL || buf->len == 0) {
        return (OcStr){ .data = "", .len = 0 };
    }
    return (OcStr){ .data = buf->data, .len = buf->len };
}

const char *oc_strbuf_cstr(const OcStrBuf *buf) {
    OC_ASSERT(buf != NULL);
    return buf->data != NULL ? buf->data : "";
}
