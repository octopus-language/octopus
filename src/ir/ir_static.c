#include "ir/ir_static.h"
#include "sema/comptime.h"
#include "sema/sema_internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* --- Globals Under Construction --- */

typedef struct {
    OcIrDataReloc *items;
    size_t count;
    size_t cap;
} RelocVec;

typedef struct OcStaticGlobal {
    OcStr name;
    const OcType *type;
    bool is_mut;
    uint8_t *bytes;
    uint64_t size;
    uint32_t align;
    RelocVec rel;
} StGlobal;

/* Where a value is written (or read): an image, its relocations, and the value's offset */
typedef struct {
    uint8_t *buf;
    RelocVec *rel;
    uint64_t off;
    StGlobal *global; /* the global the image belongs to, or NULL for a temporary */
} Loc;

static void rel_push(RelocVec *v, uint64_t off, OcStr sym, int64_t addend) {
    if (v->count >= v->cap) {
        size_t nc = v->cap == 0 ? 8u : v->cap * 2u;
        OcIrDataReloc *next = (OcIrDataReloc *)realloc(v->items, nc * sizeof(OcIrDataReloc));
        OC_ASSERT(next != NULL);
        v->items = next;
        v->cap = nc;
    }
    v->items[v->count++] = (OcIrDataReloc){ .offset = off, .sym = sym, .addend = addend };
}

static Loc loc_at(Loc l, uint64_t delta) {
    l.off += delta;
    return l;
}

static uint64_t ty_size(const OcType *t) {
    uint64_t sz = 0, al = 1;
    if (t == NULL || !oc_type_layout((OcType *)t, &sz, &al)) return 0u;
    return sz;
}

static uint32_t ty_align(const OcType *t) {
    uint64_t sz = 0, al = 1;
    if (t == NULL || !oc_type_layout((OcType *)t, &sz, &al)) return 8u;
    return (uint32_t)(al < 1u ? 1u : al);
}

static uint64_t word_padded(uint64_t size) {
    uint64_t w = (size + 7u) & ~UINT64_C(7);
    return w < 8u ? 8u : w;
}

static void put_u64(Loc d, uint64_t v) {
    for (uint32_t k = 0; k < 8u; k++) d.buf[d.off + k] = (uint8_t)(v >> (8u * k));
}

/* Copies `n` bytes (and the relocations inside them) from `src` to `dst` */
static void copy_range(Loc dst, Loc src, uint64_t n) {
    if (n == 0u) return;
    memmove(dst.buf + dst.off, src.buf + src.off, (size_t)n);
    size_t count = src.rel->count;
    for (size_t i = 0; i < count; i++) {
        OcIrDataReloc r = src.rel->items[i];
        if (r.offset >= src.off && r.offset < src.off + n) {
            rel_push(dst.rel, dst.off + (r.offset - src.off), r.sym, r.addend);
        }
    }
}

/* --- Environment --- */

void oc_static_env_init(OcStaticEnv *env, OcIrModule *ir, const OcSemaResult *sema,
                        OcDiagEngine *diag) {
    memset(env, 0, sizeof(*env));
    env->ir = ir;
    env->sema = sema;
    env->types = (OcTypeTable *)ir->types;
    env->diag = diag;
    env->arena = &ir->arena;
    oc_ptrmap_init(&env->sym_globals, env->arena, 32u);
    oc_strmap_init(&env->str_globals, env->arena, 32u);
}

static int reloc_cmp(const void *a, const void *b) {
    const OcIrDataReloc *x = (const OcIrDataReloc *)a;
    const OcIrDataReloc *y = (const OcIrDataReloc *)b;
    return x->offset < y->offset ? -1 : (x->offset > y->offset ? 1 : 0);
}

void oc_static_env_finish(OcStaticEnv *env) {
    for (size_t i = 0; i < env->global_count; i++) {
        StGlobal *g = env->globals[i];
        OcIrGlobal out;
        memset(&out, 0, sizeof(out));
        out.name = g->name;
        out.type = g->type;
        out.is_mut = g->is_mut;
        out.bytes = g->bytes;
        out.size = g->size;
        out.align = g->align;
        if (g->rel.count > 0u) {
            qsort(g->rel.items, g->rel.count, sizeof(OcIrDataReloc), reloc_cmp);
            OcIrDataReloc *rs = OC_ARENA_NEW_ARRAY(env->arena, OcIrDataReloc, g->rel.count);
            OC_ASSERT(rs != NULL);
            memcpy(rs, g->rel.items, g->rel.count * sizeof(OcIrDataReloc));
            out.relocs = rs;
            out.reloc_count = g->rel.count;
        }
        free(g->rel.items);
        oc_ir_global_add(env->ir, out);
    }
    free((void *)env->globals);
    env->globals = NULL;
    env->global_count = 0;
}

static OcStr arena_str(OcArena *arena, const char *data, size_t len) {
    char *copy = oc_arena_strdup_n(arena, data, len);
    OC_ASSERT(copy != NULL);
    return oc_str_from_parts(copy, len);
}

static StGlobal *new_global(OcStaticEnv *env, OcStr name, const OcType *type, bool is_mut,
                            uint64_t size, uint32_t align) {
    StGlobal *g = (StGlobal *)oc_arena_alloc_zero(env->arena, sizeof(StGlobal));
    OC_ASSERT(g != NULL);
    g->name = name;
    g->type = type;
    g->is_mut = is_mut;
    g->size = size;
    g->align = align < 1u ? 1u : align;
    g->bytes = (uint8_t *)oc_arena_alloc_zero(env->arena, size > 0u ? (size_t)size : 1u);
    OC_ASSERT(g->bytes != NULL);
    if (env->global_count >= env->global_cap) {
        size_t nc = env->global_cap == 0 ? 16u : env->global_cap * 2u;
        StGlobal **next = (StGlobal **)realloc((void *)env->globals, nc * sizeof(StGlobal *));
        OC_ASSERT(next != NULL);
        env->globals = next;
        env->global_cap = nc;
    }
    env->globals[env->global_count++] = g;
    return g;
}

static OcStr anon_name(OcStaticEnv *env, const char *kind) {
    OcStrBuf b;
    oc_strbuf_init(&b);
    oc_strbuf_push_fmt(&b, "__oc_%s.%zu", kind, env->anon_count++);
    OcStr s = arena_str(env->arena, oc_strbuf_cstr(&b), b.len);
    oc_strbuf_free(&b);
    return s;
}

static Loc global_loc(StGlobal *g) {
    return (Loc){ .buf = g->bytes, .rel = &g->rel, .off = 0u, .global = g };
}

OcStr oc_static_string(OcStaticEnv *env, OcStr bytes) {
    const void *hit = oc_strmap_get(&env->str_globals, bytes);
    if (hit != NULL) return env->globals[(size_t)(uintptr_t)hit - 1u]->name;
    StGlobal *g = new_global(env, anon_name(env, "str"), NULL, false, bytes.len + 1u, 1u);
    if (bytes.len > 0u) memcpy(g->bytes, bytes.data, bytes.len);
    OcStr key = arena_str(env->arena, bytes.data != NULL ? bytes.data : "", bytes.len);
    oc_strmap_put(&env->str_globals, env->arena, key, (const void *)(uintptr_t)env->global_count);
    return g->name;
}

OcStr oc_static_add_table(OcStaticEnv *env, OcStr name_hint, const OcType *type,
                          const uint8_t *bytes, uint64_t size, uint32_t align,
                          const OcIrDataReloc *relocs, size_t reloc_count) {
    OcStr name = arena_str(env->arena, name_hint.data, name_hint.len);
    StGlobal *g = new_global(env, name, type, false, size, align);
    if (size > 0u && bytes != NULL) memcpy(g->bytes, bytes, (size_t)size);
    for (size_t i = 0; i < reloc_count; i++) {
        rel_push(&g->rel, relocs[i].offset, relocs[i].sym, relocs[i].addend);
    }
    return g->name;
}

bool oc_static_is_data_const(const OcSymbol *sym) {
    return sym != NULL && sym->kind == OC_SYM_CONST && sym->const_val.kind == OC_CONST_NONE &&
           sym->item_decl != NULL && sym->item_decl->kind == OC_ITEM_CONST &&
           sym->item_decl->as.const_decl.value != NULL && sym->type != NULL &&
           !oc_type_is_error(sym->type);
}

bool oc_static_is_global_var(const OcSymbol *sym) {
    return sym != NULL && sym->kind == OC_SYM_VAR && sym->item_decl != NULL &&
           sym->item_decl->kind == OC_ITEM_VAR && sym->type != NULL && !oc_type_is_error(sym->type);
}

/* --- Scalars --- */

typedef struct {
    bool is_float;
    uint64_t bits;  /* integers (sign-extended for signed types), bools, tags, error codes */
    double f;
} Scalar;

static bool is_scalar_ty(const OcType *t) {
    if (t == NULL) return false;
    if (oc_type_is_int(t) || oc_type_is_float(t)) return true;
    switch (t->kind) {
        case OC_TY_BOOL:
        case OC_TY_UNTYPED_INT:
        case OC_TY_UNTYPED_FLOAT:
        case OC_TY_ERROR_SET:
        case OC_TY_ANY_ERROR:
            return true;
        case OC_TY_ENUM:
            return !t->as.enum_info->has_payloads;
        default:
            return false;
    }
}

static bool ty_is_signed(const OcType *t) {
    if (t != NULL && t->kind == OC_TY_ENUM && t->as.enum_info->backing_type != NULL) {
        return oc_type_is_signed_int(t->as.enum_info->backing_type);
    }
    return t != NULL && (oc_type_is_signed_int(t) || t->kind == OC_TY_UNTYPED_INT);
}

/* Truncates integer bits to `t`'s width and re-extends them by its signedness */
static uint64_t normalize_int(uint64_t bits, const OcType *t) {
    uint64_t n = ty_size(t);
    if (t == NULL || t->kind == OC_TY_UNTYPED_INT || n == 0u || n >= 8u) return bits;
    uint32_t sh = (uint32_t)(64u - 8u * n);
    if (ty_is_signed(t)) return (uint64_t)((int64_t)(bits << sh) >> sh);
    return (bits << sh) >> sh;
}

static Scalar sc_int(uint64_t bits) {
    return (Scalar){ .is_float = false, .bits = bits, .f = 0.0 };
}

static Scalar sc_float(double f) {
    return (Scalar){ .is_float = true, .bits = 0u, .f = f };
}

static double sc_as_double(Scalar s, const OcType *from) {
    if (s.is_float) return s.f;
    return ty_is_signed(from) ? (double)(int64_t)s.bits : (double)s.bits;
}

/* Converts the value of `s` (of type `from`) to type `to`, as `as` does at run time */
static Scalar sc_convert(Scalar s, const OcType *from, const OcType *to) {
    if (oc_type_is_float(to) || (to != NULL && to->kind == OC_TY_UNTYPED_FLOAT)) {
        double d = sc_as_double(s, from);
        if (to->kind == OC_TY_F32) d = (double)(float)d;
        return sc_float(d);
    }
    if (to != NULL && to->kind == OC_TY_BOOL) return sc_int(s.is_float ? (s.f != 0.0) : (s.bits != 0u));
    uint64_t bits = s.bits;
    if (s.is_float) {
        /* cvttsd2si: truncation toward zero, the "integer indefinite" value when out of range */
        double t = s.f;
        bits = (t == t && t > -9223372036854775808.0 && t < 9223372036854775808.0)
            ? (uint64_t)(int64_t)t
            : UINT64_C(0x8000000000000000);
    }
    return sc_int(normalize_int(bits, to));
}

static Scalar read_scalar(const uint8_t *p, const OcType *t) {
    if (t != NULL && t->kind == OC_TY_F32) {
        uint32_t u = 0;
        for (uint32_t k = 0; k < 4u; k++) u |= (uint32_t)p[k] << (8u * k);
        float f;
        memcpy(&f, &u, sizeof(f));
        return sc_float((double)f);
    }
    if (t != NULL && t->kind == OC_TY_F64) {
        uint64_t u = 0;
        for (uint32_t k = 0; k < 8u; k++) u |= (uint64_t)p[k] << (8u * k);
        double d;
        memcpy(&d, &u, sizeof(d));
        return sc_float(d);
    }
    uint64_t n = ty_size(t);
    if (n == 0u || n > 8u) n = 8u;
    uint64_t u = 0;
    for (uint32_t k = 0; k < (uint32_t)n; k++) u |= (uint64_t)p[k] << (8u * k);
    return sc_int(normalize_int(u, t));
}

static void write_scalar(Loc d, const OcType *t, Scalar s) {
    if (oc_type_is_float(t)) {
        double v = s.is_float ? s.f : (double)(int64_t)s.bits;
        if (t->kind == OC_TY_F32) {
            float f = (float)v;
            uint32_t u;
            memcpy(&u, &f, sizeof(u));
            for (uint32_t k = 0; k < 4u; k++) d.buf[d.off + k] = (uint8_t)(u >> (8u * k));
        } else {
            uint64_t u;
            memcpy(&u, &v, sizeof(u));
            put_u64(d, u);
        }
        return;
    }
    uint64_t bits = s.is_float ? (uint64_t)(int64_t)s.f : s.bits;
    uint64_t n = ty_size(t);
    if (n == 0u || n > 8u) n = 8u;
    for (uint32_t k = 0; k < (uint32_t)n; k++) d.buf[d.off + k] = (uint8_t)(bits >> (8u * k));
}

/* --- Evaluation --- */

typedef struct {
    OcStaticEnv *env;
    bool failed;
} Ev;

static void ev_fail(Ev *ev, const OcExpr *expr, const char *what) {
    if (!ev->failed) {
        oc_diag_report(ev->env->diag, OC_DIAG_ERROR, NULL, expr != NULL ? expr->span : oc_span_make(0, 0),
                       "cannot evaluate this constant initializer at compile time (%s)", what);
    }
    ev->failed = true;
}

static const OcType *ev_type(Ev *ev, const OcExpr *expr) {
    return oc_sema_expr_type(ev->env->sema, expr);
}

static void eval_into(Ev *ev, const OcExpr *expr, const OcType *dst_ty, Loc d);
static Scalar eval_scalar(Ev *ev, const OcExpr *expr);
static bool static_loc(Ev *ev, const OcExpr *expr, Loc *out);
static StGlobal *ensure_global(OcStaticEnv *env, const OcSymbol *sym);

static Scalar const_val_scalar(const OcConstVal *cv) {
    if (cv->kind == OC_CONST_BOOL) return sc_int(cv->bool_val ? 1u : 0u);
    uint64_t bits = cv->is_negative ? (uint64_t)(-(int64_t)cv->u64_val) : cv->u64_val;
    return sc_int(bits);
}

static OcStr fn_symbol_name(Ev *ev, const OcSymbol *sym) {
    if (sym->is_extern || sym->is_export) return sym->name;
    if (sym->module_prefix.len == 0) return sym->name;
    OcStrBuf b;
    oc_strbuf_init(&b);
    oc_strbuf_push_str(&b, sym->module_prefix);
    oc_strbuf_push_str(&b, sym->name);
    OcStr s = arena_str(ev->env->arena, oc_strbuf_cstr(&b), b.len);
    oc_strbuf_free(&b);
    return s;
}

static const OcSymbol *type_member_owner(Ev *ev, const OcExpr *expr) {
    if (expr == NULL || expr->kind != OC_EXPR_FIELD) return NULL;
    const OcSymbol *ts = oc_sema_expr_symbol(ev->env->sema, expr->as.field.target);
    return (ts != NULL && ts->kind == OC_SYM_TYPE) ? ts : NULL;
}

static double parse_float_lit(OcStr text) {
    char buf[128];
    size_t k = 0;
    for (size_t i = 0; i < text.len && k + 1u < sizeof(buf); i++) {
        if (text.data[i] != '_') buf[k++] = text.data[i];
    }
    buf[k] = '\0';
    return strtod(buf, NULL);
}

static Scalar eval_binary(Ev *ev, const OcExpr *expr) {
    OcBinaryOp op = expr->as.binary.op;
    const OcType *lt = ev_type(ev, expr->as.binary.lhs);
    const OcType *ty = ev_type(ev, expr);
    if (op == OC_BIN_LOG_AND || op == OC_BIN_LOG_OR) {
        Scalar l = eval_scalar(ev, expr->as.binary.lhs);
        if ((op == OC_BIN_LOG_AND) == (l.bits == 0u)) return sc_int(l.bits != 0u);
        Scalar r = eval_scalar(ev, expr->as.binary.rhs);
        return sc_int(r.bits != 0u);
    }
    Scalar l = eval_scalar(ev, expr->as.binary.lhs);
    Scalar r = eval_scalar(ev, expr->as.binary.rhs);
    if (l.is_float || r.is_float || oc_type_is_float(lt)) {
        double a = sc_as_double(l, lt), b = sc_as_double(r, lt);
        bool f32 = lt != NULL && lt->kind == OC_TY_F32;
        switch (op) {
            case OC_BIN_ADD: { double v = a + b; return sc_float(f32 ? (double)(float)v : v); }
            case OC_BIN_SUB: { double v = a - b; return sc_float(f32 ? (double)(float)v : v); }
            case OC_BIN_MUL: { double v = a * b; return sc_float(f32 ? (double)(float)v : v); }
            case OC_BIN_DIV: { double v = a / b; return sc_float(f32 ? (double)(float)v : v); }
            case OC_BIN_EQ:  return sc_int(a == b);
            case OC_BIN_NEQ: return sc_int(a != b);
            case OC_BIN_LT:  return sc_int(a < b);
            case OC_BIN_LE:  return sc_int(a <= b);
            case OC_BIN_GT:  return sc_int(a > b);
            case OC_BIN_GE:  return sc_int(a >= b);
            default: break;
        }
        ev_fail(ev, expr, "float operator");
        return sc_int(0u);
    }
    bool sgn = ty_is_signed(lt);
    switch (op) {
        case OC_BIN_ADD:
        case OC_BIN_WRAP_ADD: return sc_int(normalize_int(l.bits + r.bits, ty));
        case OC_BIN_SUB:
        case OC_BIN_WRAP_SUB: return sc_int(normalize_int(l.bits - r.bits, ty));
        case OC_BIN_MUL:
        case OC_BIN_WRAP_MUL: return sc_int(normalize_int(l.bits * r.bits, ty));
        case OC_BIN_BIT_AND:  return sc_int(l.bits & r.bits);
        case OC_BIN_BIT_OR:   return sc_int(l.bits | r.bits);
        case OC_BIN_BIT_XOR:  return sc_int(normalize_int(l.bits ^ r.bits, ty));
        case OC_BIN_EQ:  return sc_int(l.bits == r.bits);
        case OC_BIN_NEQ: return sc_int(l.bits != r.bits);
        case OC_BIN_LT:  return sc_int(sgn ? (int64_t)l.bits < (int64_t)r.bits : l.bits < r.bits);
        case OC_BIN_LE:  return sc_int(sgn ? (int64_t)l.bits <= (int64_t)r.bits : l.bits <= r.bits);
        case OC_BIN_GT:  return sc_int(sgn ? (int64_t)l.bits > (int64_t)r.bits : l.bits > r.bits);
        case OC_BIN_GE:  return sc_int(sgn ? (int64_t)l.bits >= (int64_t)r.bits : l.bits >= r.bits);
        default: break;
    }
    ev_fail(ev, expr, "integer operator");
    return sc_int(0u);
}

/* Writes the optional `lhs orelse fallback` into `d` (scalar or not) */
static bool eval_orelse_into(Ev *ev, const OcExpr *expr, const OcType *dst_ty, Loc d) {
    const OcType *ot = ev_type(ev, expr->as.orelse_expr.lhs);
    if (ot == NULL || ot->kind != OC_TY_OPTIONAL) {
        ev_fail(ev, expr, "orelse operand");
        return false;
    }
    const OcType *inner = ot->as.optional.inner;
    uint64_t osz = ty_size(ot);
    RelocVec *trel = (RelocVec *)oc_arena_alloc_zero(ev->env->arena, sizeof(RelocVec));
    uint8_t *tmp = (uint8_t *)oc_arena_alloc_zero(ev->env->arena, (size_t)(osz > 0u ? osz : 8u));
    OC_ASSERT(trel != NULL && tmp != NULL);
    Loc t = { .buf = tmp, .rel = trel, .off = 0u, .global = NULL };
    eval_into(ev, expr->as.orelse_expr.lhs, ot, t);
    bool present;
    if (inner->kind == OC_TY_PTR || inner->kind == OC_TY_MANY_PTR) {
        present = trel->count > 0u;
        for (uint32_t k = 0; k < 8u && !present; k++) present = tmp[k] != 0u;
    } else {
        present = tmp[word_padded(ty_size(inner))] != 0u;
    }
    if (present) {
        if (is_scalar_ty(dst_ty)) {
            write_scalar(d, dst_ty, sc_convert(read_scalar(tmp, inner), inner, dst_ty));
        } else {
            copy_range(d, t, ty_size(inner));
        }
    } else {
        eval_into(ev, expr->as.orelse_expr.fallback, dst_ty, d);
    }
    free(trel->items);
    return true;
}

static Scalar eval_scalar(Ev *ev, const OcExpr *expr) {
    if (expr == NULL || ev->failed) return sc_int(0u);
    const OcExprRes *er = oc_sema_expr_res(ev->env->sema, expr);
    const OcType *ty = ev_type(ev, expr);
    if (er != NULL && er->is_folded && er->const_val.kind != OC_CONST_STR) {
        Scalar s = const_val_scalar(&er->const_val);
        if (oc_type_is_float(ty)) return sc_float((double)(int64_t)s.bits);
        return sc_int(normalize_int(s.bits, ty));
    }
    if (er != NULL && er->has_const_u64) return sc_int(normalize_int(er->const_u64, ty));

    switch (expr->kind) {
        case OC_EXPR_GROUP:
            return eval_scalar(ev, expr->as.group.inner);
        case OC_EXPR_COMPTIME:
            return eval_scalar(ev, expr->as.comptime_expr.expr);
        case OC_EXPR_INT_LIT: {
            uint64_t v = 0;
            oc_parse_int_literal(expr->as.lit_text, &v);
            if (oc_type_is_float(ty)) return sc_float((double)v);
            return sc_int(normalize_int(v, ty));
        }
        case OC_EXPR_FLOAT_LIT: {
            double v = parse_float_lit(expr->as.lit_text);
            if (ty != NULL && ty->kind == OC_TY_F32) v = (double)(float)v;
            return sc_float(v);
        }
        case OC_EXPR_CHAR_LIT: {
            uint32_t cp = 0;
            oc_parse_char_literal(expr->as.lit_text, &cp);
            return sc_int(normalize_int((uint64_t)cp, ty));
        }
        case OC_EXPR_BOOL_LIT:
            return sc_int(expr->as.bool_val ? 1u : 0u);
        case OC_EXPR_CAST: {
            const OcType *from = ev_type(ev, expr->as.cast_expr.expr);
            Scalar s = eval_scalar(ev, expr->as.cast_expr.expr);
            return sc_convert(s, from, ty);
        }
        case OC_EXPR_UNARY: {
            Scalar s = eval_scalar(ev, expr->as.unary.operand);
            switch (expr->as.unary.op) {
                case OC_UNARY_POS: return s;
                case OC_UNARY_NEG:
                    if (s.is_float) return sc_float(-s.f);
                    return sc_int(normalize_int(0u - s.bits, ty));
                case OC_UNARY_BIT_NOT: return sc_int(normalize_int(~s.bits, ty));
                case OC_UNARY_LOG_NOT: return sc_int(s.bits == 0u);
                default: break;
            }
            ev_fail(ev, expr, "unary operator");
            return sc_int(0u);
        }
        case OC_EXPR_BINARY:
            return eval_binary(ev, expr);
        case OC_EXPR_ORELSE: {
            uint8_t buf[16] = { 0 };
            RelocVec rv = { NULL, 0, 0 };
            Loc d = { .buf = buf, .rel = &rv, .off = 0u, .global = NULL };
            eval_orelse_into(ev, expr, ty, d);
            free(rv.items);
            return read_scalar(buf, ty);
        }
        default:
            break;
    }

    /* Enum / error-set variant: its tag or program-wide code */
    const OcSymbol *owner = type_member_owner(ev, expr);
    if (owner != NULL && ty != NULL) {
        OcStr vname = expr->as.field.field.name;
        if (ty->kind == OC_TY_ENUM) {
            const OcEnumVariantInfo *v = oc_enum_find_variant(ty->as.enum_info, vname);
            return sc_int(v != NULL ? normalize_int((uint64_t)v->tag_value, ty) : 0u);
        }
        if (ty->kind == OC_TY_ERROR_SET) {
            return sc_int((uint64_t)oc_error_code(ty->as.error_set_info, vname));
        }
    }

    /* A scalar stored in static data: a float constant, or a field / element of a constant */
    Loc l;
    if (static_loc(ev, expr, &l)) return read_scalar(l.buf + l.off, ty);
    ev_fail(ev, expr, "expression");
    return sc_int(0u);
}

/* The static storage holding `expr`'s value, when `expr` names (part of) a data constant.
 * Anything else is evaluated into a temporary image. */
static bool static_loc(Ev *ev, const OcExpr *expr, Loc *out) {
    if (expr == NULL || ev->failed) return false;
    switch (expr->kind) {
        case OC_EXPR_GROUP:
            return static_loc(ev, expr->as.group.inner, out);
        case OC_EXPR_IDENT:
        case OC_EXPR_FIELD: {
            const OcSymbol *sym = oc_sema_expr_symbol(ev->env->sema, expr);
            if (sym != NULL && oc_static_is_data_const(sym)) {
                StGlobal *g = ensure_global(ev->env, sym);
                if (g == NULL) return false;
                *out = global_loc(g);
                return true;
            }
            if (expr->kind == OC_EXPR_IDENT || type_member_owner(ev, expr) != NULL) break;
            if (sym != NULL) break; /* a module member that is not data */
            const OcType *tt = ev_type(ev, expr->as.field.target);
            if (tt == NULL) break;
            Loc base;
            if (tt->kind == OC_TY_STRUCT) {
                const OcStructInfo *si = tt->as.struct_info;
                for (size_t f = 0; f < si->field_count; f++) {
                    if (oc_str_eq(si->fields[f].name, expr->as.field.field.name)) {
                        if (!static_loc(ev, expr->as.field.target, &base)) return false;
                        *out = loc_at(base, si->fields[f].offset);
                        return true;
                    }
                }
            } else if (tt->kind == OC_TY_STR || tt->kind == OC_TY_SLICE) {
                bool is_len = oc_str_eq_cstr(expr->as.field.field.name, "len");
                if (!static_loc(ev, expr->as.field.target, &base)) return false;
                *out = loc_at(base, is_len ? 8u : 0u);
                return true;
            }
            break;
        }
        case OC_EXPR_INDEX: {
            const OcType *tt = ev_type(ev, expr->as.index.target);
            if (tt == NULL || tt->kind != OC_TY_ARRAY) break;
            Scalar idx = eval_scalar(ev, expr->as.index.index);
            Loc base;
            if (!static_loc(ev, expr->as.index.target, &base)) return false;
            *out = loc_at(base, idx.bits * ty_size(tt->as.array.elem));
            return true;
        }
        default:
            break;
    }
    /* Evaluate into a temporary image */
    const OcType *ty = ev_type(ev, expr);
    uint64_t sz = ty_size(ty);
    RelocVec *trel = (RelocVec *)oc_arena_alloc_zero(ev->env->arena, sizeof(RelocVec));
    uint8_t *tmp = (uint8_t *)oc_arena_alloc_zero(ev->env->arena, (size_t)(sz > 0u ? sz : 8u));
    OC_ASSERT(trel != NULL && tmp != NULL);
    *out = (Loc){ .buf = tmp, .rel = trel, .off = 0u, .global = NULL };
    eval_into(ev, expr, ty, *out);
    return !ev->failed;
}

/* The symbol and offset of static storage holding the array `expr` (for array-to-slice) */
static void static_addr(Ev *ev, const OcExpr *expr, const OcType *arr_ty, OcStr *sym, int64_t *addend) {
    Loc l;
    const OcExpr *u = expr;
    while (u != NULL && u->kind == OC_EXPR_GROUP) u = u->as.group.inner;
    bool named = u != NULL && (u->kind == OC_EXPR_IDENT || u->kind == OC_EXPR_FIELD || u->kind == OC_EXPR_INDEX);
    if (named && static_loc(ev, expr, &l) && l.global != NULL) {
        *sym = l.global->name;
        *addend = (int64_t)l.off;
        return;
    }
    StGlobal *g = new_global(ev->env, anon_name(ev->env, "arr"), arr_ty, false,
                             ty_size(arr_ty), ty_align(arr_ty));
    eval_into(ev, expr, arr_ty, global_loc(g));
    *sym = g->name;
    *addend = 0;
}

static void write_string(Ev *ev, Loc d, OcStr bytes) {
    OcStr sym = oc_static_string(ev->env, bytes);
    rel_push(d.rel, d.off, sym, 0);
    put_u64(loc_at(d, 8u), (uint64_t)bytes.len);
}

static void eval_into(Ev *ev, const OcExpr *expr, const OcType *dst_ty, Loc d) {
    if (expr == NULL || ev->failed || dst_ty == NULL) return;
    if (is_scalar_ty(dst_ty)) {
        const OcType *st = ev_type(ev, expr);
        Scalar s = eval_scalar(ev, expr);
        if (st != NULL && oc_type_is_float(dst_ty) && !s.is_float) s = sc_float(sc_as_double(s, st));
        write_scalar(d, dst_ty, s);
        return;
    }
    const OcType *st = ev_type(ev, expr);
    const OcExprRes *er = oc_sema_expr_res(ev->env->sema, expr);

    /* Implicit conversions */
    if (dst_ty->kind == OC_TY_OPTIONAL && st != NULL && st->kind != OC_TY_OPTIONAL) {
        if (st->kind == OC_TY_NULL) return; /* all zero */
        const OcType *inner = dst_ty->as.optional.inner;
        eval_into(ev, expr, inner, d);
        if (inner->kind != OC_TY_PTR && inner->kind != OC_TY_MANY_PTR) {
            put_u64(loc_at(d, word_padded(ty_size(inner))), 1u);
        }
        return;
    }
    if (dst_ty->kind == OC_TY_ERROR_UNION && st != NULL && st->kind != OC_TY_ERROR_UNION) {
        const OcType *ok = dst_ty->as.error_union.ok_type;
        uint64_t pay = word_padded(ty_size(ok));
        if (st->kind == OC_TY_ERROR_SET || st->kind == OC_TY_ANY_ERROR) {
            put_u64(d, eval_scalar(ev, expr).bits);
            put_u64(loc_at(d, pay), 1u);
        } else if (ok->kind != OC_TY_VOID) {
            eval_into(ev, expr, ok, d);
        }
        return;
    }
    if (dst_ty->kind == OC_TY_SLICE && st != NULL && st->kind == OC_TY_ARRAY) {
        OcStr sym = { NULL, 0 };
        int64_t add = 0;
        static_addr(ev, expr, st, &sym, &add);
        rel_push(d.rel, d.off, sym, add);
        put_u64(loc_at(d, 8u), st->as.array.len);
        return;
    }

    if (er != NULL && er->is_folded && er->const_val.kind == OC_CONST_STR) {
        write_string(ev, d, er->const_val.str_val);
        return;
    }
    if (er != NULL && er->has_const_str) {
        write_string(ev, d, er->const_str);
        return;
    }

    switch (expr->kind) {
        case OC_EXPR_GROUP:
            eval_into(ev, expr->as.group.inner, dst_ty, d);
            return;
        case OC_EXPR_COMPTIME:
            eval_into(ev, expr->as.comptime_expr.expr, dst_ty, d);
            return;
        case OC_EXPR_STRING_LIT:
            write_string(ev, d, oc_comptime_decode_str_lit(ev->env->arena, expr->as.lit_text));
            return;
        case OC_EXPR_NULL_LIT:
            return;
        case OC_EXPR_CAST:
            eval_into(ev, expr->as.cast_expr.expr, ev_type(ev, expr->as.cast_expr.expr), d);
            return;
        case OC_EXPR_ORELSE:
            eval_orelse_into(ev, expr, dst_ty, d);
            return;
        case OC_EXPR_ARRAY_LIT: {
            if (dst_ty->kind != OC_TY_ARRAY) break;
            const OcType *et = dst_ty->as.array.elem;
            uint64_t es = ty_size(et);
            for (size_t i = 0; i < expr->as.array_lit.elem_count; i++) {
                eval_into(ev, expr->as.array_lit.elems[i], et, loc_at(d, es * i));
            }
            return;
        }
        case OC_EXPR_ARRAY_REPEAT: {
            if (dst_ty->kind != OC_TY_ARRAY) break;
            const OcType *et = dst_ty->as.array.elem;
            uint64_t es = ty_size(et);
            eval_into(ev, expr->as.array_repeat.value, et, d);
            for (uint64_t i = 1; i < dst_ty->as.array.len; i++) {
                copy_range(loc_at(d, es * i), d, es);
            }
            return;
        }
        case OC_EXPR_TUPLE: {
            if (dst_ty->kind != OC_TY_STRUCT || !dst_ty->as.struct_info->is_tuple) break;
            const OcStructInfo *si = dst_ty->as.struct_info;
            for (size_t i = 0; i < expr->as.array_lit.elem_count && i < si->field_count; i++) {
                eval_into(ev, expr->as.array_lit.elems[i], si->fields[i].type, loc_at(d, si->fields[i].offset));
            }
            return;
        }
        case OC_EXPR_STRUCT_LIT: {
            if (dst_ty->kind != OC_TY_STRUCT) break;
            const OcStructInfo *si = dst_ty->as.struct_info;
            for (size_t f = 0; f < si->field_count; f++) {
                const OcExpr *init = si->is_union ? NULL : si->fields[f].default_value;
                for (size_t i = 0; i < expr->as.struct_lit.field_count; i++) {
                    if (oc_str_eq(expr->as.struct_lit.fields[i].name.name, si->fields[f].name)) {
                        init = expr->as.struct_lit.fields[i].value;
                        break;
                    }
                }
                if (init != NULL) eval_into(ev, init, si->fields[f].type, loc_at(d, si->fields[f].offset));
            }
            return;
        }
        case OC_EXPR_CALL: {
            /* Enum.Variant(payload...) */
            const OcExpr *callee = expr->as.call.callee;
            if (dst_ty->kind != OC_TY_ENUM || type_member_owner(ev, callee) == NULL) break;
            const OcEnumVariantInfo *v = oc_enum_find_variant(dst_ty->as.enum_info, callee->as.field.field.name);
            if (v == NULL) break;
            write_scalar(d, ev->env->types->ty_u32, sc_int(v->tag_value));
            uint64_t off = 8u;
            for (size_t i = 0; i < expr->as.call.arg_count && i < v->payload_count; i++) {
                eval_into(ev, expr->as.call.args[i], v->payload_types[i], loc_at(d, off));
                off += word_padded(ty_size(v->payload_types[i]));
            }
            return;
        }
        case OC_EXPR_IDENT:
        case OC_EXPR_FIELD: {
            const OcSymbol *sym = oc_sema_expr_symbol(ev->env->sema, expr);
            if (sym != NULL && sym->kind == OC_SYM_FN) {
                rel_push(d.rel, d.off, fn_symbol_name(ev, sym), 0);
                return;
            }
            if (sym != NULL && sym->kind == OC_SYM_CONST && sym->const_val.kind == OC_CONST_STR) {
                write_string(ev, d, sym->const_val.str_val);
                return;
            }
            const OcSymbol *owner = type_member_owner(ev, expr);
            if (owner != NULL && dst_ty->kind == OC_TY_ENUM) {
                const OcEnumVariantInfo *v = oc_enum_find_variant(dst_ty->as.enum_info, expr->as.field.field.name);
                write_scalar(d, dst_ty, sc_int(v != NULL ? v->tag_value : 0u)); /* the tag's width */
                return;
            }
            break;
        }
        default:
            break;
    }

    /* (Part of) a data constant: copy its image */
    Loc src;
    if (static_loc(ev, expr, &src)) {
        copy_range(d, src, ty_size(dst_ty));
        return;
    }
    ev_fail(ev, expr, "expression");
}

static StGlobal *ensure_global(OcStaticEnv *env, const OcSymbol *sym) {
    const void *hit = oc_ptrmap_get(&env->sym_globals, sym);
    if (hit != NULL) return env->globals[(size_t)(uintptr_t)hit - 1u];

    bool is_var = oc_static_is_global_var(sym);
    OcStrBuf b;
    oc_strbuf_init(&b);
    oc_strbuf_push_str(&b, sym->module_prefix);
    oc_strbuf_push_str(&b, sym->name);
    OcStr name = arena_str(env->arena, oc_strbuf_cstr(&b), b.len);
    oc_strbuf_free(&b);

    StGlobal *g = new_global(env, name, sym->type, is_var, ty_size(sym->type), ty_align(sym->type));
    oc_ptrmap_put(&env->sym_globals, env->arena, sym, (const void *)(uintptr_t)env->global_count);

    const OcExpr *init = sym->item_decl->as.const_decl.value;
    if (init != NULL) {
        Ev ev = { .env = env, .failed = false };
        eval_into(&ev, init, sym->type, global_loc(g));
    }
    return g;
}

OcStr oc_static_global_of(OcStaticEnv *env, const OcSymbol *sym) {
    return ensure_global(env, sym)->name;
}
