#ifndef OC_FRONTEND_AST_H
#define OC_FRONTEND_AST_H

#include "common/arena.h"
#include "common/common.h"
#include "common/diag.h"
#include "common/fs.h"
#include "common/str.h"
#include "frontend/token.h"

typedef struct OcTypeNode OcTypeNode;
typedef struct OcExpr OcExpr;
typedef struct OcStmt OcStmt;
typedef struct OcItem OcItem;
typedef struct OcPattern OcPattern;

typedef struct {
    OcStr name;
    OcSpan span;
} OcIdent;

/* --- Attributes (@align(16), @packed) --- */

typedef struct {
    OcIdent name;
    OcExpr **args;
    size_t arg_count;
    OcSpan span;
} OcAttr;

/* --- Generics --- */

typedef enum {
    OC_GPARAM_TYPE = 0,  /* T  or  T: Bound + Bound */
    OC_GPARAM_CONST      /* N: usize  or  const N: usize */
} OcGenericParamKind;

typedef struct {
    OcGenericParamKind kind;
    OcIdent name;
    OcTypeNode *value_type;  /* Non-NULL for OC_GPARAM_CONST */
    OcTypeNode **bounds;     /* Interface bounds of an OC_GPARAM_TYPE (`T: Ord + Hash`) */
    size_t bound_count;
    OcSpan span;
} OcGenericParam;

typedef struct {
    bool is_type;            /* true: `type_node` is set; false: `expr_node` is set */
    OcTypeNode *type_node;
    OcExpr *expr_node;
    OcSpan span;
} OcGenericArg;

/* --- Types --- */

typedef enum {
    OC_TYPE_NAMED = 0,
    OC_TYPE_INSTANCE,    /* Name[T, N] or mod.Name[T, N] */
    OC_TYPE_PTR,         /* *T or *mut T */
    OC_TYPE_MANY_PTR,    /* [*]T or [*]mut T */
    OC_TYPE_SLICE,       /* []T or []mut T */
    OC_TYPE_ARRAY,       /* [N]T */
    OC_TYPE_OPTIONAL,    /* ?T */
    OC_TYPE_ERROR_UNION, /* T ! E or !T (err_type == NULL) */
    OC_TYPE_FN,          /* fn(A, B) -> R */
    OC_TYPE_DYN,         /* dyn Iface (only valid behind `*` / `*mut`) */
    OC_TYPE_TUPLE        /* (A, B, ...) */
} OcTypeKind;

struct OcTypeNode {
    OcTypeKind kind;
    OcSpan span;
    union {
        struct {
            OcIdent *segments;
            size_t segment_count;
        } named;
        struct {
            OcIdent *segments;
            size_t segment_count;
            OcGenericArg *args;
            size_t arg_count;
        } instance;
        struct {
            OcTypeNode *elem;
            bool is_mut;
        } ptr;
        struct {
            OcTypeNode *elem;
            OcExpr *len_expr;
        } array;
        struct {
            OcTypeNode *inner;
        } optional;
        struct {
            OcTypeNode *ok_type;
            OcTypeNode *err_type; /* NULL for inferred `!T` */
        } error_union;
        struct {
            OcTypeNode **params;
            size_t param_count;
            OcTypeNode *ret_type; /* NULL means void */
            bool is_c_abi;        /* `extern "C" fn(...)` */
        } fn_type;
        struct {
            OcTypeNode **elems;
            size_t count;
        } tuple;
        struct {
            OcTypeNode *iface;    /* OC_TYPE_NAMED or OC_TYPE_INSTANCE naming an interface */
        } dyn_type;
    } as;
};

/* --- Expressions --- */

typedef enum {
    OC_EXPR_INT_LIT = 0,
    OC_EXPR_FLOAT_LIT,
    OC_EXPR_CHAR_LIT,
    OC_EXPR_STRING_LIT,
    OC_EXPR_BOOL_LIT,
    OC_EXPR_NULL_LIT,
    OC_EXPR_SELF,
    OC_EXPR_IDENT,
    OC_EXPR_UNARY,
    OC_EXPR_BINARY,
    OC_EXPR_CAST,
    OC_EXPR_CALL,
    OC_EXPR_INDEX,
    OC_EXPR_GENERIC_INST,
    OC_EXPR_FIELD,
    OC_EXPR_DEREF,
    OC_EXPR_RANGE,
    OC_EXPR_ARRAY_LIT,
    OC_EXPR_STRUCT_LIT,
    OC_EXPR_ORELSE,
    OC_EXPR_CATCH,
    OC_EXPR_SIZEOF,
    OC_EXPR_ALIGNOF,
    OC_EXPR_COMPTIME,
    OC_EXPR_BUILTIN,
    OC_EXPR_GROUP,
    OC_EXPR_STMT,         /* `if` / `match` / `loop` / block / `unsafe` block used as a value */
    OC_EXPR_UNREACHABLE,  /* `unreachable` */
    OC_EXPR_ARRAY_REPEAT, /* `[value; count]` */
    OC_EXPR_TUPLE         /* `(a, b, ...)`; uses `as.array_lit` */
} OcExprKind;

typedef enum {
    OC_UNARY_NEG = 0,     /* -x */
    OC_UNARY_POS,         /* +x */
    OC_UNARY_BIT_NOT,     /* ~x */
    OC_UNARY_LOG_NOT,     /* !x / not x */
    OC_UNARY_ADDR,        /* &x */
    OC_UNARY_ADDR_MUT,    /* &mut x */
    OC_UNARY_TRY          /* try x */
} OcUnaryOp;

typedef enum {
    OC_BIN_ADD = 0,       /* + */
    OC_BIN_SUB,           /* - */
    OC_BIN_MUL,           /* * */
    OC_BIN_DIV,           /* / */
    OC_BIN_MOD,           /* % */
    OC_BIN_WRAP_ADD,      /* +% */
    OC_BIN_WRAP_SUB,      /* -% */
    OC_BIN_WRAP_MUL,      /* *% */
    OC_BIN_SHL,           /* << */
    OC_BIN_SHR,           /* >> */
    OC_BIN_BIT_AND,       /* & */
    OC_BIN_BIT_XOR,       /* ^ */
    OC_BIN_BIT_OR,        /* | */
    OC_BIN_EQ,            /* == */
    OC_BIN_NEQ,           /* != */
    OC_BIN_LT,            /* < */
    OC_BIN_LE,            /* <= */
    OC_BIN_GT,            /* > */
    OC_BIN_GE,            /* >= */
    OC_BIN_LOG_AND,       /* and / && */
    OC_BIN_LOG_OR         /* or / || */
} OcBinaryOp;

typedef struct {
    OcIdent name;
    OcExpr *value;
    OcSpan span;
} OcFieldInit;

struct OcExpr {
    OcExprKind kind;
    OcSpan span;
    union {
        OcStr lit_text;
        bool bool_val;
        OcIdent ident;
        struct {
            OcUnaryOp op;
            OcExpr *operand;
        } unary;
        struct {
            OcBinaryOp op;
            OcExpr *lhs;
            OcExpr *rhs;
        } binary;
        struct {
            OcExpr *expr;
            OcTypeNode *target_type;
        } cast_expr;
        struct {
            OcExpr *callee;
            OcExpr **args;
            size_t arg_count;
        } call;
        struct {
            OcExpr *target;
            OcExpr *index;
        } index;
        struct {
            OcExpr *target;
            OcGenericArg *args;
            size_t arg_count;
        } generic_inst;
        struct {
            OcExpr *target;
            OcIdent field;
        } field;
        struct {
            OcExpr *target;
        } deref;
        struct {
            OcExpr *start;        /* NULL for `..end` (slicing only) */
            OcExpr *end;          /* NULL for `start..` (slicing only) */
            bool inclusive;
        } range;
        struct {
            OcExpr **elems;
            size_t elem_count;
        } array_lit;
        struct {
            OcTypeNode *type_path;
            OcFieldInit *fields;
            size_t field_count;
        } struct_lit;
        struct {
            OcExpr *lhs;
            OcExpr *fallback;
        } orelse_expr;
        struct {
            OcExpr *lhs;
            bool has_binding;
            OcIdent err_binding;
            OcStmt *handler_block; /* Non-NULL if catch uses a block */
            OcExpr *handler_expr;  /* Non-NULL if catch uses an expression */
        } catch_expr;
        struct {
            OcTypeNode *type_arg;
        } type_query;
        struct {
            OcExpr *inner;
        } group;
        struct {
            OcExpr *expr;
        } comptime_expr;
        struct {
            OcIdent name;
            OcTypeNode *type_arg; /* Optional first type argument */
            OcExpr **args;
            size_t arg_count;
        } builtin;
        struct {
            OcStmt *stmt;         /* OC_STMT_IF / MATCH / LOOP / BLOCK / UNSAFE */
        } stmt_expr;
        struct {
            OcExpr *value;
            OcExpr *count;
        } array_repeat;
    } as;
};

/* --- Patterns (for match) --- */

typedef enum {
    OC_PAT_WILDCARD = 0,
    OC_PAT_LIT,
    OC_PAT_PATH          /* Ident or Enum.Variant(a, b) */
} OcPatternKind;

struct OcPattern {
    OcPatternKind kind;
    OcSpan span;
    union {
        OcExpr *lit_expr;
        struct {
            OcIdent *segments;
            size_t segment_count;
            OcGenericArg *generic_args;
            size_t generic_arg_count;
            OcIdent *bindings;
            size_t binding_count;
        } path;
    } as;
};

typedef struct {
    OcPattern *pattern;
    OcStmt *body_block; /* Non-NULL if arm uses a block */
    OcExpr *body_expr;  /* Non-NULL if arm uses an expression */
    OcStmt *body_stmt;  /* Non-NULL if arm uses a single stmt (e.g. return/break/assign) */
    OcSpan span;
} OcMatchArm;

/* --- Statements --- */

typedef enum {
    OC_STMT_BLOCK = 0,
    OC_STMT_LET,
    OC_STMT_VAR,
    OC_STMT_CONST,
    OC_STMT_RETURN,
    OC_STMT_DEFER,
    OC_STMT_ERRDEFER,
    OC_STMT_BREAK,
    OC_STMT_CONTINUE,
    OC_STMT_IF,
    OC_STMT_WHILE,
    OC_STMT_FOR,
    OC_STMT_LOOP,
    OC_STMT_MATCH,
    OC_STMT_UNSAFE,
    OC_STMT_WITH,
    OC_STMT_COMPTIME_IF,
    OC_STMT_COMPTIME_ASSERT,
    OC_STMT_ASSIGN,
    OC_STMT_EXPR,
    OC_STMT_ASSERT
} OcStmtKind;

typedef enum {
    OC_ASSIGN_EQ = 0,     /* = */
    OC_ASSIGN_ADD,        /* += */
    OC_ASSIGN_SUB,        /* -= */
    OC_ASSIGN_MUL,        /* *= */
    OC_ASSIGN_DIV,        /* /= */
    OC_ASSIGN_MOD,        /* %= */
    OC_ASSIGN_BIT_AND,    /* &= */
    OC_ASSIGN_BIT_OR,     /* |= */
    OC_ASSIGN_BIT_XOR,    /* ^= */
    OC_ASSIGN_SHL,        /* <<= */
    OC_ASSIGN_SHR         /* >>= */
} OcAssignOp;

struct OcStmt {
    OcStmtKind kind;
    OcSpan span;
    OcIdent label;                /* Loop label (`outer: for ...`); empty name if none */
    union {
        struct {
            OcStmt **stmts;
            size_t stmt_count;
        } block;
        struct {
            OcIdent name;
            OcTypeNode *type_ann; /* Optional (NULL if inferred) */
            OcExpr *init;         /* Optional for `var` */
            uint32_t tuple_arity; /* `let (a, b) = e`: the hidden temporary for 2 names; else 0 */
        } binding;
        struct {
            OcExpr *value;        /* Optional (NULL for bare `return`) */
        } ret;
        struct {
            OcStmt *body;
        } defer_stmt;
        struct {
            bool is_if_let;
            OcIdent binding_name; /* Used when is_if_let == true */
            OcExpr *cond;
            OcStmt *then_block;
            OcStmt *else_branch;  /* Optional: OC_STMT_IF or OC_STMT_BLOCK */
        } if_stmt;
        struct {
            bool is_while_let;
            OcIdent binding_name; /* Used when is_while_let == true */
            OcExpr *cond;
            OcStmt *body;
        } while_stmt;
        struct {
            bool has_index;
            OcIdent index_var;    /* `for i, x in xs`: the index, when has_index */
            OcIdent iter_var;
            OcExpr *iterable;
            OcStmt *body;
        } for_stmt;
        struct {
            OcIdent label;        /* Target loop label; empty name for the innermost loop */
            OcExpr *value;        /* `break value` (break only; NULL if none) */
        } jump;
        struct {
            OcExpr *cond;
            OcExpr *msg;          /* Optional string literal */
        } assert_stmt;
        struct {
            OcStmt *body;
        } loop_stmt;
        struct {
            OcExpr *subject;
            OcMatchArm *arms;
            size_t arm_count;
        } match_stmt;
        struct {
            OcStmt *body;
        } unsafe_stmt;
        struct {
            OcIdent binding_name;
            OcExpr *init;
            OcStmt *body;
        } with_stmt;
        struct {
            OcExpr *cond;
            OcStmt *then_block;
            OcStmt *else_branch;
        } comptime_if;
        struct {
            OcExpr *cond;
            OcStr msg;
            bool has_msg;
        } comptime_assert;
        struct {
            OcAssignOp op;
            OcExpr *lhs;
            OcExpr *rhs;
        } assign;
        struct {
            OcExpr *expr;
        } expr_stmt;
    } as;
};

/* --- Top-Level & Struct Items --- */

typedef enum {
    OC_SELF_NONE = 0,
    OC_SELF_REF,      /* `self`: read-only borrow (*Self) */
    OC_SELF_MUT_REF,  /* `mut self`: mutable borrow (*mut Self) */
    OC_SELF_TAKE      /* `take self`: consuming by-value move (Self) */
} OcSelfKind;

typedef struct {
    bool is_self;
    bool is_mut;
    OcSelfKind self_kind;
    OcIdent name;
    OcTypeNode *type; /* NULL for bare `self` / `mut self` / `take self` */
    OcSpan span;
} OcParam;

typedef struct {
    OcIdent name;
    OcTypeNode *type;
    OcExpr *default_value; /* `name: T = value`; NULL if none */
    OcSpan span;
    bool is_pub; /* visible outside the defining module */
} OcStructField;

typedef struct {
    OcIdent name;
    OcTypeNode **payload_types;
    size_t payload_count;
    OcExpr *value;          /* `Red = 1`: explicit tag value; NULL to follow the previous one */
    OcSpan span;
} OcEnumVariant;

typedef enum {
    OC_ITEM_IMPORT = 0,
    OC_ITEM_FN,
    OC_ITEM_EXTERN_FN,
    OC_ITEM_STRUCT,
    OC_ITEM_ENUM,
    OC_ITEM_ERROR,
    OC_ITEM_CONST,
    OC_ITEM_VAR,         /* top-level `var` (uses as.const_decl) */
    OC_ITEM_TYPE_ALIAS,
    OC_ITEM_INTERFACE,
    OC_ITEM_IMPL
} OcItemKind;

struct OcItem {
    OcItemKind kind;
    bool is_pub;
    OcSpan span;
    OcStr *doc_comments;
    size_t doc_count;
    OcAttr *attrs;
    size_t attr_count;
    union {
        struct {
            OcIdent *path;
            size_t path_count;
            bool has_alias;
            OcIdent alias;
        } import_decl;
        struct {
            OcIdent name;
            OcGenericParam *generic_params;
            size_t generic_param_count;
            OcParam *params;
            size_t param_count;
            OcTypeNode *ret_type; /* NULL means void */
            OcStmt *body;         /* NULL for extern fn */
            OcStr abi;            /* For extern "C" fn; empty if unspecified */
            bool is_variadic;     /* `extern "C" fn printf(fmt: [*]u8, ...)` */
            bool is_export;       /* `export fn`: C ABI, unmangled name */
        } fn_decl;
        struct {
            bool is_extern;
            bool is_union;        /* `extern union`: every field at offset 0 */
            OcIdent name;
            OcGenericParam *generic_params;
            size_t generic_param_count;
            OcStructField *fields;
            size_t field_count;
            OcItem **methods;
            size_t method_count;
        } struct_decl;
        struct {
            OcIdent name;
            OcGenericParam *generic_params;
            size_t generic_param_count;
            OcEnumVariant *variants;
            size_t variant_count;
            OcTypeNode *backing_type; /* `enum Color: u8 { ... }`; NULL for the default */
        } enum_decl;
        struct {
            OcIdent name;
            OcIdent *variants;
            size_t variant_count;
        } error_decl;
        struct {
            OcIdent name;
            OcTypeNode *type_ann;
            OcExpr *value;
        } const_decl;
        struct {
            OcIdent name;
            OcTypeNode *target;
        } type_alias;
        struct {
            OcIdent name;
            OcGenericParam *generic_params;
            size_t generic_param_count;
            OcItem **methods;      /* OC_ITEM_FN signatures without bodies */
            size_t method_count;
        } interface_decl;
        struct {
            OcGenericParam *generic_params; /* `impl[T] ...` */
            size_t generic_param_count;
            OcTypeNode *iface;     /* Interface (OC_TYPE_NAMED / OC_TYPE_INSTANCE) */
            OcTypeNode *target;    /* Implementing type */
            OcItem **methods;      /* OC_ITEM_FN with bodies */
            size_t method_count;
        } impl_decl;
    } as;
};

typedef struct {
    OcArena arena;
    const OcSourceFile *source;
    OcItem **items;
    size_t item_count;
} OcModule;

void oc_module_init(OcModule *mod, const OcSourceFile *source);
void oc_module_destroy(OcModule *mod);

const char *oc_unary_op_str(OcUnaryOp op);
const char *oc_binary_op_str(OcBinaryOp op);
const char *oc_assign_op_str(OcAssignOp op);

void oc_ast_dump_module(const OcModule *mod, FILE *stream);
OcItem *oc_ast_clone_item(OcArena *arena, const OcItem *item);

/* Structural equality of two parsed modules: every node, name, literal and flag, ignoring
 * source spans (doc comments compare without trailing whitespace). */
bool oc_ast_module_equal(const OcModule *a, const OcModule *b);

#endif /* OC_FRONTEND_AST_H */
