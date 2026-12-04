#ifndef OC_SEMA_TYPE_H
#define OC_SEMA_TYPE_H

#include "common/arena.h"
#include "common/common.h"
#include "common/diag.h"
#include "common/str.h"
#include "frontend/ast.h"

typedef struct OcType OcType;
struct OcScope;
struct OcGenericArgVal;

typedef enum {
    OC_TY_ERROR = 0,
    OC_TY_VOID,
    OC_TY_NORETURN,
    OC_TY_BOOL,
    OC_TY_STR,

    OC_TY_I8,
    OC_TY_I16,
    OC_TY_I32,
    OC_TY_I64,
    OC_TY_ISIZE,

    OC_TY_U8,
    OC_TY_U16,
    OC_TY_U32,
    OC_TY_U64,
    OC_TY_USIZE,

    OC_TY_F32,
    OC_TY_F64,

    OC_TY_UNTYPED_INT,
    OC_TY_UNTYPED_FLOAT,
    OC_TY_NULL,
    OC_TY_ANY_ERROR,

    OC_TY_PTR,
    OC_TY_MANY_PTR,
    OC_TY_SLICE,
    OC_TY_ARRAY,
    OC_TY_OPTIONAL,
    OC_TY_ERROR_UNION,
    OC_TY_FN,
    OC_TY_RANGE,

    OC_TY_STRUCT,
    OC_TY_ENUM,
    OC_TY_ERROR_SET,
    OC_TY_MODULE,

    OC_TY_INTERFACE,   /* An interface: only valid as a bound or behind `*dyn` */
    OC_TY_DYN_PTR      /* `*dyn I` / `*mut dyn I`: data pointer + vtable pointer (as.ptr) */
} OcSemaTypeKind;

typedef enum {
    OC_LAYOUT_UNCOMPUTED = 0,
    OC_LAYOUT_COMPUTING,
    OC_LAYOUT_DONE,
    OC_LAYOUT_ERROR
} OcLayoutState;

typedef struct {
    OcStr name;
    OcStr module_prefix;
    OcSpan span;
    OcType *type;
    uint64_t offset;
    const struct OcExpr *default_value; /* `name: T = value`; NULL if none */
    bool is_pub;
} OcStructFieldInfo;

typedef struct {
    OcStr name;
    OcStr module_prefix;
    OcSpan span;
    const OcItem *item;
    OcType *fn_type;
    OcSelfKind self_kind;
    bool is_pub;
    bool is_generic;
} OcMethodInfo;

typedef struct {
    OcStr name;             /* Display name, e.g. "Vec[i64]" */
    OcStr base_name;        /* Uninstantiated name, e.g. "Vec" */
    OcStr mangled_name;     /* Assembly-safe name, e.g. "Vec__i64" */
    OcStr module_prefix;
    OcSpan span;
    const OcItem *item;
    OcType *self_type;
    const OcSourceFile *def_source;
    struct OcScope *def_module_scope;
    struct OcScope *type_scope;
    const OcItem *generic_template;
    const struct OcGenericArgVal *generic_args;
    size_t generic_arg_count;
    bool is_extern;
    bool is_packed;
    bool is_union;          /* `extern union`: every field at offset 0 */
    bool is_tuple;           /* An anonymous tuple `(A, B)`: fields are named "0", "1", ... */
    uint64_t explicit_align;
    OcStructFieldInfo *fields;
    size_t field_count;
    OcMethodInfo *methods;
    size_t method_count;
    bool members_ready;      /* Fields resolved; layout is unknown until then */
    OcLayoutState layout_state;
    uint64_t size;
    uint64_t align;
} OcStructInfo;

typedef struct {
    OcStr name;
    OcStr module_prefix;
    OcSpan span;
    OcType **payload_types;
    size_t payload_count;
    uint32_t tag_value;
} OcEnumVariantInfo;

typedef struct {
    OcStr name;             /* Display name, e.g. "Option[i64]" */
    OcStr base_name;        /* Uninstantiated name, e.g. "Option" */
    OcStr mangled_name;     /* Assembly-safe name, e.g. "Option__i64" */
    OcStr module_prefix;
    OcSpan span;
    const OcItem *item;
    OcType *self_type;
    const OcItem *generic_template;
    const struct OcGenericArgVal *generic_args;
    size_t generic_arg_count;
    OcEnumVariantInfo *variants;
    size_t variant_count;
    bool has_payloads;
    bool members_ready;      /* Variants resolved; layout is unknown until then */
    OcType *backing_type;    /* `enum E: u8 { ... }`: the tag's integer type (NULL: u32) */
    uint32_t tag_size;       /* Bytes of a fieldless enum's tag (0 until resolved: 4) */
    OcLayoutState layout_state;
    uint64_t size;
    uint64_t align;
} OcEnumInfo;

typedef struct {
    OcStr name;
    OcStr module_prefix;
    OcSpan span;
    const OcItem *item;
    OcIdent *variants;
    size_t variant_count;
    uint32_t first_code; /* Program-wide error code of variants[0]; the set's codes are consecutive */
} OcErrorSetInfo;

typedef struct OcInterfaceInfo {
    OcStr name;             /* Display name, e.g. "Iterator[i64]" */
    OcStr base_name;        /* Uninstantiated name, e.g. "Iterator" */
    OcStr mangled_name;     /* Assembly-safe name, e.g. "Iterator__i64" */
    OcStr module_prefix;
    OcSpan span;
    const OcItem *item;           /* Declaration (a clone for generic instances) */
    const OcItem *template_item;  /* The declaration as written (same as `item` if not generic) */
    OcType *self_type;            /* The OC_TY_INTERFACE type */
    const OcSourceFile *def_source;
    struct OcScope *def_module_scope;
    struct OcScope *type_scope;   /* Scope with the generic parameters bound */
    const struct OcGenericArgVal *generic_args;
    size_t generic_arg_count;
    bool is_pub;
    /* Method signatures as seen through `*dyn` (resolved on first use; vtable order) */
    OcMethodInfo *dyn_methods;
    size_t dyn_method_count;
    bool dyn_ready;
    bool dyn_checked;
    bool object_safe;
} OcInterfaceInfo;

struct OcType {
    OcSemaTypeKind kind;
    union {
        struct {
            OcType *elem;
            bool is_mut;
        } ptr;
        struct {
            OcType *elem;
            uint64_t len;
        } array;
        struct {
            OcType *inner;
        } optional;
        struct {
            OcType *ok_type;
            OcType *err_type; /* NULL for inferred `!T` */
        } error_union;
        struct {
            OcType **params;
            size_t param_count;
            OcType *ret_type;
            bool is_c_abi;    /* `extern "C" fn` (extern declarations, `export fn`) */
            bool is_variadic; /* C `...` after the fixed parameters */
        } fn_type;
        struct {
            OcType *elem;
            bool inclusive;
        } range;
        OcStructInfo *struct_info;
        OcEnumInfo *enum_info;
        OcErrorSetInfo *error_set_info;
        OcInterfaceInfo *iface_info;
        OcStr module_name;
    } as;
};

typedef struct {
    OcType *type;
    uint64_t hash;
} OcTypeSlot;

typedef struct {
    OcArena *arena;

    OcType *ty_error;
    OcType *ty_void;
    OcType *ty_noreturn;
    OcType *ty_bool;
    OcType *ty_str;
    OcType *ty_i8;
    OcType *ty_i16;
    OcType *ty_i32;
    OcType *ty_i64;
    OcType *ty_isize;
    OcType *ty_u8;
    OcType *ty_u16;
    OcType *ty_u32;
    OcType *ty_u64;
    OcType *ty_usize;
    OcType *ty_f32;
    OcType *ty_f64;
    OcType *ty_untyped_int;
    OcType *ty_untyped_float;
    OcType *ty_null;
    OcType *ty_any_error;

    OcTypeSlot *slots;
    size_t slot_cap;   /* Always power of two */
    size_t slot_count;
} OcTypeTable;

void oc_type_table_init(OcTypeTable *tt, OcArena *arena);

OcType *oc_type_ptr(OcTypeTable *tt, OcType *elem, bool is_mut);
OcType *oc_type_many_ptr(OcTypeTable *tt, OcType *elem, bool is_mut);
OcType *oc_type_slice(OcTypeTable *tt, OcType *elem, bool is_mut);
OcType *oc_type_array(OcTypeTable *tt, OcType *elem, uint64_t len);
OcType *oc_type_optional(OcTypeTable *tt, OcType *inner);
OcType *oc_type_error_union(OcTypeTable *tt, OcType *ok_type, OcType *err_type);
OcType *oc_type_fn(OcTypeTable *tt, OcType *const *params, size_t param_count, OcType *ret_type);
OcType *oc_type_fn_ex(OcTypeTable *tt, OcType *const *params, size_t param_count, OcType *ret_type,
                      bool is_c_abi, bool is_variadic);
OcType *oc_type_range(OcTypeTable *tt, OcType *elem, bool inclusive);
OcType *oc_type_dyn_ptr(OcTypeTable *tt, OcType *iface, bool is_mut);

OcType *oc_type_new_struct(OcTypeTable *tt, OcStructInfo *info);
OcType *oc_type_new_enum(OcTypeTable *tt, OcEnumInfo *info);
OcType *oc_type_new_error_set(OcTypeTable *tt, OcErrorSetInfo *info);
OcType *oc_type_new_module(OcTypeTable *tt, OcStr name);
OcType *oc_type_new_interface(OcTypeTable *tt, OcInterfaceInfo *info);

bool oc_type_eq(const OcType *a, const OcType *b);
bool oc_type_is_error(const OcType *t);
bool oc_type_is_signed_int(const OcType *t);
bool oc_type_is_unsigned_int(const OcType *t);
bool oc_type_is_int(const OcType *t);
bool oc_type_is_float(const OcType *t);
bool oc_type_is_numeric(const OcType *t);
bool oc_type_is_pointer_like(const OcType *t);
bool oc_type_is_concrete_int(const OcType *t);

bool oc_int_type_fits_u64(const OcType *t, uint64_t value, bool is_negative);
void oc_int_type_bounds(const OcType *t, int64_t *out_min_signed, uint64_t *out_max_unsigned,
                        bool *out_is_signed);

/* --- Integer Semantics (single source of truth for runtime, constant folding & comptime) ---
 * Values are 64-bit bit patterns in canonical form for their type: sign-extended for
 * signed types, zero-extended for unsigned. Untyped integers use `i64` semantics.
 *   `+ - *`        checked: OVERFLOW when the exact result does not fit the type
 *   `+% -% *%`     wrap modulo 2^bits
 *   `/ %`          DIV_ZERO for a zero divisor; signed MIN / -1 is OVERFLOW; x % -1 == 0
 *   `<< >>`        SHIFT_RANGE unless 0 <= amount < bits; `<<` drops high bits,
 *                  `>>` is arithmetic for signed and logical for unsigned types */
typedef enum {
    OC_INTOP_ADD = 0,
    OC_INTOP_SUB,
    OC_INTOP_MUL,
    OC_INTOP_WRAP_ADD,
    OC_INTOP_WRAP_SUB,
    OC_INTOP_WRAP_MUL,
    OC_INTOP_DIV,
    OC_INTOP_MOD,
    OC_INTOP_AND,
    OC_INTOP_OR,
    OC_INTOP_XOR,
    OC_INTOP_SHL,
    OC_INTOP_SHR
} OcIntOp;

typedef enum {
    OC_INTEVAL_OK = 0,
    OC_INTEVAL_OVERFLOW,
    OC_INTEVAL_DIV_ZERO,
    OC_INTEVAL_SHIFT_RANGE
} OcIntEvalStatus;

/* Wraps an arbitrary 64-bit pattern into `t` and returns its canonical form. */
uint64_t oc_int_canonical(const OcType *t, uint64_t raw);
/* Evaluates `a op b` in integer type `t`; `*out` is set only on OC_INTEVAL_OK. For shifts,
 * `b` is the amount in canonical form for its *own* type (it is not narrowed to `t`). */
OcIntEvalStatus oc_int_eval(const OcType *t, OcIntOp op, uint64_t a, uint64_t b, uint64_t *out);

/* Computes byte size and alignment (64-bit target). Returns false on cycle or unsized type. */
bool oc_type_layout(OcType *t, uint64_t *out_size, uint64_t *out_align);
OcType *oc_type_pending_member_layout(OcType *t);

/* Returns true if type is or transitively contains pointers/slices that could hold stack addresses. */
bool oc_type_can_hold_ref(const OcType *t);

/* Returns true if type is a move-only owning type (declares `deinit` or transitively contains one). */
bool oc_struct_has_deinit(const OcStructInfo *info);
bool oc_type_is_owning(const OcType *t);

void oc_type_format(const OcType *t, OcStrBuf *out);
const char *oc_type_to_cstr(OcArena *arena, const OcType *t);

const OcStructFieldInfo *oc_struct_find_field(const OcStructInfo *info, OcStr name);
const OcMethodInfo *oc_struct_find_method(const OcStructInfo *info, OcStr name);
const OcEnumVariantInfo *oc_enum_find_variant(const OcEnumInfo *info, OcStr name);
/* The program-wide code of error `name` in set `info` (0 if it has no such variant) */
uint32_t oc_error_code(const OcErrorSetInfo *info, OcStr name);
bool oc_error_set_has_variant(const OcErrorSetInfo *info, OcStr name);

#endif /* OC_SEMA_TYPE_H */
