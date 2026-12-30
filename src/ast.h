#pragma once

#include "lexer.h" // for Loc
#include "da.h"
#include "arena.h"

// Forward declare Type so ast.h doesn't depend on types.h
// (types.h will include ast.h instead)
struct Type;

// ---------------------------------------------------------------------------
// NodeKind — one entry per AST node type
// ---------------------------------------------------------------------------

typedef enum {
    // Statements
    NK_PROGRAM,
    NK_VAR_DECL,
    NK_FUNCTION_DECL,
    NK_EXTERN_FUNCTION_DECL,
    NK_BLOCK,
    NK_RETURN,
    NK_IF,

    // Loops
    NK_WHILE,
    NK_BREAK,
    NK_CONTINUE,

    // Structs
    NK_STRUCT_DECL,
    NK_STRUCT_LITERAL,
    NK_FIELD_ACCESS,

    // Expressions
    NK_IDENTIFIER,
    NK_NUMERIC_LITERAL,
    NK_STRING_LITERAL,
    NK_BOOLEAN_LITERAL,
    NK_NONE_LITERAL,
    NK_BINARY_EXPR,
    NK_ASSIGNMENT_EXPR,
    NK_CALL_EXPR,
    NK_UNWRAP_EXPR,  // expr! — force-unwrap an optional (temporary; unsafe)
    NK_ADDR_OF,      // &expr — reference to a struct value

    // Heap allocation / deallocation
    NK_ALLOC_EXPR,   // alloc T  /  alloc T{...}
    NK_FREE_STMT,    // free expr

    NK_COUNT, // must remain last — used in static_assert exhaustiveness checks
} NodeKind;

const char *node_kind_name(NodeKind kind);

// ---------------------------------------------------------------------------
// Every node starts with this header (the "base").
// Casting between Node* and any concrete node* is safe because C guarantees
// the first member is at offset 0.
//
// `type` is filled in by the typechecker for expression nodes; NULL until then.
// `loc`  is set by the parser from the token that started this node.
// ---------------------------------------------------------------------------

#define NODE_HEADER \
    NodeKind      kind; \
    struct Type  *type; \
    Loc           loc

typedef struct Node {
    NODE_HEADER;
} Node;

// ---------------------------------------------------------------------------
// Helper: typed dynamic array typedefs (avoid anonymous-struct issues)
// ---------------------------------------------------------------------------

typedef DA(Node *) NodeList;
typedef DA(struct Param) ParamList;

// ---------------------------------------------------------------------------
// TypeExpr — a type as written in the source, resolved to Type* by the
// typechecker.
//
//   type   := prefix '?'*          '?' applies to everything on its left
//   prefix := '&' prefix | 'mut' prefix | IDENT
//
// So `&mut Node?` is OPTIONAL(REF(MUT(NAME Node))).
// ---------------------------------------------------------------------------

typedef enum {
    TE_NAME,     // Point, i64
    TE_REF,      // &T
    TE_MUT,      // mut T — the contents of T are writable
    TE_OPTIONAL, // T?
} TypeExprKind;

typedef struct TypeExpr {
    TypeExprKind     kind;
    Loc              loc;
    SV               name;  // TE_NAME only
    struct TypeExpr *inner; // all other kinds
} TypeExpr;

// Render a type expression in source syntax (e.g. "&mut Node?"), arena-allocated.
const char *type_expr_to_string(const TypeExpr *te, Arena *arena);

// ---------------------------------------------------------------------------
// Param — function parameter (not a node itself, embedded in decls)
// ---------------------------------------------------------------------------

typedef struct Param {
    SV        name;
    TypeExpr *type;
    Loc       loc;
} Param;

// ---------------------------------------------------------------------------
// Concrete node types
// ---------------------------------------------------------------------------

// program { body: Node*[] }
typedef struct {
    NODE_HEADER;
    NodeList body;
} AstProgram;

// let|var <name> [: <type>] = <init>;
typedef struct {
    NODE_HEADER;
    SV        name;
    TypeExpr *type_expr; // NULL if no annotation
    bool      mutable_;  // true for var: the name can be rebound
    Node     *init;
} AstVarDecl;

// fn <name>(<params>) -> <type> <body>
typedef struct {
    NODE_HEADER;
    SV        name;
    TypeExpr *return_type;
    ParamList params;
    Node     *body; // always NK_BLOCK
} AstFunctionDecl;

// extern fn <name>(<params>) -> <type>;
typedef struct {
    NODE_HEADER;
    SV        name;
    TypeExpr *return_type;
    ParamList params;
    bool      is_variadic;
} AstExternFunctionDecl;

// { <stmts> }
typedef struct {
    NODE_HEADER;
    NodeList body;
} AstBlock;

// return <expr>;
typedef struct {
    NODE_HEADER;
    Node *expr;
} AstReturn;

// if <cond> <then> [else <else_>]
typedef struct {
    NODE_HEADER;
    Node *cond;
    Node *then;
    Node *else_; // NULL if no else branch
} AstIf;

// while <cond> <body>
typedef struct {
    NODE_HEADER;
    Node *cond;
    Node *body; // always NK_BLOCK
} AstWhile;

// break; and continue; — no extra fields beyond the header

// ---------------------------------------------------------------------------
// Struct field — used in struct declarations and literals
// ---------------------------------------------------------------------------

typedef struct {
    SV        name;
    TypeExpr *type;
    Loc       loc;
} StructField;

typedef DA(StructField) StructFieldList;

// ---------------------------------------------------------------------------
// Struct literal field initialiser — name = expr
// ---------------------------------------------------------------------------

typedef struct {
    SV    name;
    Node *value;
    Loc   loc;
} StructInit;

typedef DA(StructInit) StructInitList;

// struct Point { x: f32; y: f32; }
typedef struct {
    NODE_HEADER;
    SV              name;
    StructFieldList fields;
} AstStructDecl;

// Point{x=1.0, y=2.0}  /  mut Point{x=1.0, y=2.0}
typedef struct {
    NODE_HEADER;
    SV             struct_name;
    StructInitList fields;
    bool           mutable_; // true for `mut Point{...}`
} AstStructLiteral;

// expr.field
typedef struct {
    NODE_HEADER;
    Node *object;
    SV    field;
} AstFieldAccess;

// <name>
typedef struct {
    NODE_HEADER;
    SV name;
} AstIdentifier;

// 42 or 3.14
typedef struct {
    NODE_HEADER;
    SV     raw;    // original source text
    double value;  // parsed value (used as int64 or double depending on type)
} AstNumericLiteral;

// "hello"
typedef struct {
    NODE_HEADER;
    SV value; // escape-resolved, arena-allocated
} AstStringLiteral;

// true / false
typedef struct {
    NODE_HEADER;
    bool value;
} AstBooleanLiteral;

// <left> <op> <right>
typedef struct {
    NODE_HEADER;
    Node *left;
    Node *right;
    SV    op;
} AstBinaryExpr;

// <left> <op>= <right>  (=, +=, -=, ...)
typedef struct {
    NODE_HEADER;
    Node *left;
    Node *right;
    SV    op;
} AstAssignmentExpr;

// <callee>(<args>)
typedef struct {
    NODE_HEADER;
    Node    *callee;
    NodeList args;
} AstCallExpr;

// <expr>!  — force-unwrap optional; panics at runtime if none
typedef struct {
    NODE_HEADER;
    Node *expr;
} AstUnwrapExpr;

// &<expr>  — the typechecker decides between &T and &mut T from context
typedef struct {
    NODE_HEADER;
    Node *expr;
    bool  writable; // set by the typechecker: the operand's contents are mut
} AstAddrOf;

// alloc TypeName  /  alloc TypeName{field=expr, ...}
// init is NULL for plain alloc T, or an NK_STRUCT_LITERAL for alloc T{...}
typedef struct {
    NODE_HEADER;
    TypeExpr *type_expr;
    Node     *init;      // NULL or NK_STRUCT_LITERAL
} AstAllocExpr;

// free <expr>;
typedef struct {
    NODE_HEADER;
    Node *expr;
} AstFreeStmt;

// ---------------------------------------------------------------------------
// Allocation helpers — allocate a zeroed node from the arena and set its kind
// ---------------------------------------------------------------------------

#define ast_alloc(arena, T, kind_, loc_) \
    ((T *)ast_alloc_node((arena), sizeof(T), (kind_), (loc_)))

static inline Node *ast_alloc_node(Arena *a, size_t size, NodeKind kind, Loc loc) {
    Node *n = (Node *)arena_alloc(a, size, alignof(Node));
    n->kind = kind;
    n->type = NULL;
    n->loc  = loc;
    return n;
}

// ---------------------------------------------------------------------------
// Debug printer
// ---------------------------------------------------------------------------

// Write a human-readable representation of the AST rooted at `node` to `buf`.
// Returns the number of characters written (excluding null terminator).
// `indent` is the current indentation level (start with 0).
int node_to_string(const Node *node, char *buf, int buf_size, int indent);
