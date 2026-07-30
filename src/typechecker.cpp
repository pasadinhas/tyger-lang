#include "typechecker.h"
#include <cstdio>
#include <cstring>
#include <cinttypes>

// ---------------------------------------------------------------------------
// Context helpers
// ---------------------------------------------------------------------------

void context_init(Context *ctx, Arena *arena) {
    ctx->scopes.data      = NULL; ctx->scopes.len      = 0; ctx->scopes.cap      = 0;
    ctx->return_types.data = NULL; ctx->return_types.len = 0; ctx->return_types.cap = 0;
    ctx->loop_depth = 0;
    ctx->arena    = arena;
    ctx->errbuf[0] = '\0';
    ctx->errlen    = 0;

    // Push the global scope
    Scope global;
    global.symbols.data = NULL; global.symbols.len = 0; global.symbols.cap = 0;
    da_push(&ctx->scopes, global);
}

static void push_scope(Context *ctx) {
    Scope s;
    s.symbols.data = NULL; s.symbols.len = 0; s.symbols.cap = 0;
    da_push(&ctx->scopes, s);
}

static void pop_scope(Context *ctx) {
    if (ctx->scopes.len == 0) return;
    // Free the symbol list of the popped scope (not the types, those are arena-owned)
    da_free(&ctx->scopes.data[ctx->scopes.len - 1].symbols);
    ctx->scopes.len--;
}

// Declare a symbol in the innermost scope. Returns false if already declared.
static bool scope_declare(Context *ctx, SV name, Type *type, bool mutable_, Loc loc) {
    Scope *top = &ctx->scopes.data[ctx->scopes.len - 1];
    for (size_t i = 0; i < top->symbols.len; i++) {
        if (sv_eq(top->symbols.data[i].name, name)) {
            snprintf(ctx->errbuf, sizeof(ctx->errbuf),
                     "[%u:%u:%u] '" SV_FMT "' is already declared in this scope",
                     loc.line, loc.col, (uint32_t)name.len, SV_ARG(name));
            ctx->errlen = (uint32_t)name.len;
            return false;
        }
    }
    Symbol sym;
    sym.name     = name;
    sym.type     = type;
    sym.mutable_ = mutable_;
    da_push(&top->symbols, sym);
    return true;
}

// Look up a name, searching from innermost to outermost scope.
static Type *scope_lookup(Context *ctx, SV name) {
    for (int i = (int)ctx->scopes.len - 1; i >= 0; i--) {
        Scope *s = &ctx->scopes.data[i];
        for (size_t j = 0; j < s->symbols.len; j++) {
            if (sv_eq(s->symbols.data[j].name, name))
                return s->symbols.data[j].type;
        }
    }
    return NULL;
}

// Check if a symbol is declared as mutable.
static bool scope_is_mutable(Context *ctx, SV name) {
    for (int i = (int)ctx->scopes.len - 1; i >= 0; i--) {
        Scope *s = &ctx->scopes.data[i];
        for (size_t j = 0; j < s->symbols.len; j++) {
            if (sv_eq(s->symbols.data[j].name, name))
                return s->symbols.data[j].mutable_;
        }
    }
    return false;
}

// Push/pop expected return type (used when entering/leaving a function)
static void push_return_type(Context *ctx, Type *type) {
    da_push(&ctx->return_types, type);
}

static void pop_return_type(Context *ctx) {
    if (ctx->return_types.len > 0) ctx->return_types.len--;
}

static Type *current_return_type(Context *ctx) {
    if (ctx->return_types.len == 0) return NULL;
    return ctx->return_types.data[ctx->return_types.len - 1];
}

// ---------------------------------------------------------------------------
// Forward declaration
// ---------------------------------------------------------------------------

static bool tc_node(Node *node, Context *ctx);

// Resolve a type name string into a Type*.
// Syntax: [mut ] {? | &}* identifier
// mut is stripped (tracked on binding, not type).
// Prefix decorators are peeled left to right:
//   "?i64"    -> optional(i64)
//   "&Node"   -> ref(Node)
//   "?&Node"  -> optional(ref(Node))
//   "mut &Node" -> ref(Node)  (mut stripped)
// Resolve a type name string into a Type*.
// Syntax: [mut ] {? | &}* identifier
// mut applies to the innermost meaningful type: the &T or the struct T.
// Examples:
//   "Point"      -> struct Point (immutable)
//   "mut Point"  -> struct Point (mutable)
//   "&Node"      -> ref to Node (immutable ref)
//   "mut &Node"  -> ref to Node (mutable ref — can write fields)
//   "?&Node"     -> optional ref to Node (immutable)
//   "?mut &Node" -> NOT supported via parse_type_name (mut is always outermost prefix)
static Type *resolve_type(Context *ctx, SV name) {
    // Strip leading "mut " and remember it
    bool mutable_ = false;
    if (name.len > 4 &&
        name.data[0] == 'm' && name.data[1] == 'u' &&
        name.data[2] == 't' && name.data[3] == ' ') {
        mutable_ = true;
        name = sv_from_parts(name.data + 4, name.len - 4);
    }

    // Peel optional prefix ? — mut does not apply to the optional wrapper itself
    if (name.len > 0 && name.data[0] == '?') {
        SV inner_name = sv_from_parts(name.data + 1, name.len - 1);
        // Re-attach mut to the inner if present: "mut ?&Node" → "?" + resolve("mut &Node")
        Type *inner;
        if (mutable_) {
            // Build "mut <inner_name>" and resolve recursively
            size_t len = inner_name.len + 4;
            char *buf = (char *)arena_alloc(ctx->arena, len + 1, 1);
            memcpy(buf, "mut ", 4);
            memcpy(buf + 4, inner_name.data, inner_name.len);
            buf[len] = '\0';
            inner = resolve_type(ctx, sv_from_parts(buf, len));
        } else {
            inner = resolve_type(ctx, inner_name);
        }
        if (!inner) return NULL;
        return make_optional_type(ctx->arena, inner);
    }

    // Peel reference prefix &
    if (name.len > 0 && name.data[0] == '&') {
        SV inner_name = sv_from_parts(name.data + 1, name.len - 1);
        Type *inner = resolve_type(ctx, inner_name);
        if (!inner) return NULL;
        return make_ref_type(ctx->arena, inner, mutable_);
    }

    // Base type
    Type *t = type_from_sv(name);
    if (t) return t; // primitives are never mutable (no fields)

    // Struct type from scope
    t = scope_lookup(ctx, name);
    if (t && t->kind == TY_STRUCT) {
        if (!mutable_) return t; // immutable — return base type
        // Mutable version: same struct, mutable_ = true
        return make_struct_type(ctx->arena, t->struct_.name, t->struct_.fields, true);
    }
    return NULL;
}

// ---------------------------------------------------------------------------
// Error helper
// ---------------------------------------------------------------------------

#define TC_ERR(ctx, loc, len, fmt, ...) \
    do { \
        snprintf((ctx)->errbuf, sizeof((ctx)->errbuf), \
                 "[%u:%u:%u] " fmt, (loc).line, (loc).col, (uint32_t)(len), ##__VA_ARGS__); \
        (ctx)->errlen = (uint32_t)(len); \
        return false; \
    } while (0)

// ---------------------------------------------------------------------------
// Individual node typecheckers
// ---------------------------------------------------------------------------

// Best-effort span width for a node — used to size the ^^^ underline.
// For simple leaf nodes we know the exact width; for compound expressions
// we fall back to 1 (first character) since we only store the start Loc.
static uint32_t node_span(const Node *node) {
    if (!node) return 1;
    switch (node->kind) {
        case NK_IDENTIFIER:
            return (uint32_t)((const AstIdentifier *)node)->name.len;
        case NK_NUMERIC_LITERAL:
            return (uint32_t)((const AstNumericLiteral *)node)->raw.len;
        case NK_STRING_LITERAL:
            // include the surrounding quotes in the underline
            return (uint32_t)((const AstStringLiteral *)node)->value.len + 2;
        case NK_BOOLEAN_LITERAL:
            return ((const AstBooleanLiteral *)node)->value ? 4 : 5; // "true" / "false"
        default:
            return 1;
    }
}

static bool tc_program(AstProgram *node, Context *ctx) {
    static_assert(NK_COUNT == 24, "tc_program: NodeKind changed");

    // First pass, sub-pass A: register all struct names as empty types so that
    // self-referential and mutually-referential struct fields can resolve them.
    for (size_t i = 0; i < node->body.len; i++) {
        Node *stmt = node->body.data[i];
        if (stmt->kind != NK_STRUCT_DECL) continue;
        AstStructDecl *sd = (AstStructDecl *)stmt;
        // Register with an empty field list — fields filled in sub-pass B
        StructTypeFieldList empty_fields;
        empty_fields.data = NULL; empty_fields.len = 0; empty_fields.cap = 0;
        Type *struct_type = make_struct_type(ctx->arena, sd->name, empty_fields, false);
        stmt->type = struct_type;
        if (!scope_declare(ctx, sd->name, struct_type, false, stmt->loc)) return false;
    }

    // First pass, sub-pass B: resolve struct field types now that all struct
    // names are in scope.
    for (size_t i = 0; i < node->body.len; i++) {
        Node *stmt = node->body.data[i];
        if (stmt->kind != NK_STRUCT_DECL) continue;
        AstStructDecl *sd = (AstStructDecl *)stmt;
        Type *struct_type = stmt->type; // registered in sub-pass A
        for (size_t f = 0; f < sd->fields.len; f++) {
            StructField *sf = &sd->fields.data[f];
            Type *ft = resolve_type(ctx, sf->type_name);
            if (!ft) TC_ERR(ctx, sf->loc, sf->type_name.len,
                            "unknown field type '" SV_FMT "'", SV_ARG(sf->type_name));
            StructTypeField stf;
            stf.name = sf->name;
            stf.type = ft;
            da_push(&struct_type->struct_.fields, stf);
        }
    }

    // First pass: hoist function and extern function declarations
    for (size_t i = 0; i < node->body.len; i++) {
        Node *stmt = node->body.data[i];

        if (stmt->kind == NK_FUNCTION_DECL) {
            AstFunctionDecl *fn = (AstFunctionDecl *)stmt;
            Type *ret = resolve_type(ctx, fn->return_type_name);
            if (!ret) TC_ERR(ctx, fn->loc, fn->return_type_name.len,
                             "unknown return type '" SV_FMT "'", SV_ARG(fn->return_type_name));

            TypeList params;
            params.data = NULL; params.len = 0; params.cap = 0;
            BoolList mut_params;
            mut_params.data = NULL; mut_params.len = 0; mut_params.cap = 0;
            for (size_t p = 0; p < fn->params.len; p++) {
                Type *pt = resolve_type(ctx, fn->params.data[p].type_name);
                if (!pt) TC_ERR(ctx, fn->params.data[p].loc,
                                fn->params.data[p].type_name.len,
                                "unknown parameter type '" SV_FMT "'",
                                SV_ARG(fn->params.data[p].type_name));
                da_push(&params, pt);
                bool is_mut = fn->params.data[p].mutable_;
                da_push(&mut_params, is_mut);
            }
            Type *fn_type = make_function_type(ctx->arena, params, mut_params, ret);
            if (!scope_declare(ctx, fn->name, fn_type, false, fn->loc)) return false;
            stmt->type = fn_type; // annotate the node for codegen
        }

        if (stmt->kind == NK_EXTERN_FUNCTION_DECL) {
            AstExternFunctionDecl *fn = (AstExternFunctionDecl *)stmt;
            Type *ret = resolve_type(ctx, fn->return_type_name);
            if (!ret) TC_ERR(ctx, fn->loc, fn->return_type_name.len,
                             "unknown return type '" SV_FMT "'", SV_ARG(fn->return_type_name));

            TypeList params;
            params.data = NULL; params.len = 0; params.cap = 0;
            for (size_t p = 0; p < fn->params.len; p++) {
                Type *pt = resolve_type(ctx, fn->params.data[p].type_name);
                if (!pt) TC_ERR(ctx, fn->params.data[p].loc,
                                fn->params.data[p].type_name.len,
                                "unknown parameter type '" SV_FMT "'",
                                SV_ARG(fn->params.data[p].type_name));
                da_push(&params, pt);
            }
            Type *fn_type = make_ext_function_type(ctx->arena, params, ret, fn->is_variadic);
            if (!scope_declare(ctx, fn->name, fn_type, false, fn->loc)) return false;
        }
    }

    // Second pass: typecheck all statements
    for (size_t i = 0; i < node->body.len; i++) {
        if (!tc_node(node->body.data[i], ctx)) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Untyped literal pinning
// ---------------------------------------------------------------------------

// Return the concrete fallback for an untyped kind (i64 / f64).
static Type *untyped_default(Type *t) {
    if (t->kind == TY_UNTYPED_INT)   return TY_I64;
    if (t->kind == TY_UNTYPED_FLOAT) return TY_F64;
    return t;
}

// If `node` is an NK_NUMERIC_LITERAL whose type is still untyped, pin it to
// `target`. Checks that the literal value fits (for integer targets).
// If target is itself untyped, resolves to the default (i64/f64).
// Returns true on success, false+errbuf on overflow.
static bool pin_numeric_literal(Node *node, const Type *target, Context *ctx) {
    if (!node || node->kind != NK_NUMERIC_LITERAL) return true;
    AstNumericLiteral *lit = (AstNumericLiteral *)node;
    if (!lit->type || (lit->type->kind != TY_UNTYPED_INT &&
                       lit->type->kind != TY_UNTYPED_FLOAT)) return true;

    // Resolve the target — if it's also untyped, fall back to defaults
    if (!target || target->kind == TY_UNTYPED_INT || target->kind == TY_UNTYPED_FLOAT)
        target = untyped_default(lit->type);

    // A float literal cannot be pinned to an integer target
    if (lit->type->kind == TY_UNTYPED_FLOAT && target->kind == TY_INT) {
        // Leave the type as TY_UNTYPED_FLOAT; the caller's is_assignable check will reject it.
        return true;
    }

    // Integer target: check the value fits
    if (target->kind == TY_INT) {
        int64_t v = (int64_t)lit->value;
        uint8_t bits = target->integer.bits;
        if (target->integer.signed_) {
            int64_t max = (bits == 64) ? INT64_MAX : ((int64_t)1 << (bits - 1)) - 1;
            int64_t min = (bits == 64) ? INT64_MIN : -((int64_t)1 << (bits - 1));
            if (v < min || v > max)
                TC_ERR(ctx, node->loc, lit->raw.len,
                       "integer literal %" PRId64 " does not fit in type '%s'",
                       v, type_to_string(target, ctx->arena));
        } else {
            uint64_t uv = (uint64_t)lit->value;
            uint64_t max = (bits == 64) ? UINT64_MAX : (((uint64_t)1 << bits) - 1);
            if (uv > max)
                TC_ERR(ctx, node->loc, lit->raw.len,
                       "integer literal %" PRIu64 " does not fit in type '%s'",
                       uv, type_to_string(target, ctx->arena));
        }
        lit->type = (Type *)target;
        return true;
    }

    // Float target: always fits (precision loss is acceptable, like C)
    if (target->kind == TY_FLOAT) {
        lit->type = (Type *)target;
        return true;
    }

    // Any other target: leave the literal's type as-is (type mismatch will be
    // caught by the caller's is_assignable check)
    return true;
}

// ---------------------------------------------------------------------------
// none literal pinning
// ---------------------------------------------------------------------------

// none literal: type is T? inferred from context.
// We leave it as NULL here; pin_none_literal (called at use sites) fills it in.
static bool tc_none_literal(Node *node, Context * /*ctx*/) {
    node->type = NULL; // will be pinned at use site
    return true;
}

// Pin a none literal to a concrete optional type based on target context.
// Returns false+errbuf if none is used with no optional context.
static bool pin_none_literal(Node *node, const Type *target, Context *ctx) {
    if (!node || node->kind != NK_NONE_LITERAL) return true;
    if (node->type != NULL) return true; // already pinned

    if (!target || target->kind != TY_OPTIONAL)
        TC_ERR(ctx, node->loc, 4, // "none" = 4 chars
               "'none' used with no optional type context");

    node->type = (Type *)target;
    return true;
}

static bool tc_var_decl(AstVarDecl *node, Context *ctx) {
    // Check the initialiser first
    if (!tc_node(node->init, ctx)) return false;
    Type *init_type = node->init->type;

    Type *declared_type;
    if (node->type_name.len > 0) {
        declared_type = resolve_type(ctx, node->type_name);
        if (!declared_type)
            TC_ERR(ctx, node->loc, node->type_name.len,
                   "unknown type '" SV_FMT "'", SV_ARG(node->type_name));
        // Pin any untyped literal in the init expression to the declared type
        if (!pin_numeric_literal(node->init, declared_type, ctx)) return false;
        if (!pin_none_literal(node->init, declared_type, ctx)) return false;
        init_type = node->init->type;
        if (!is_assignable(declared_type, init_type))
            TC_ERR(ctx, node->init->loc, node_span(node->init),
                   "cannot assign '%s' to variable of type '%s'",
                   type_to_string(init_type, ctx->arena),
                   type_to_string(declared_type, ctx->arena));
    } else {
        // No type hint: resolve untyped literals to their defaults (i64/f64)
        if (!pin_numeric_literal(node->init, NULL, ctx)) return false;
        // none with no type hint is an error — caught by pin_none_literal
        if (!pin_none_literal(node->init, NULL, ctx)) return false;
        init_type    = node->init->type;
        declared_type = init_type;
    }

    node->type = declared_type;
    if (!scope_declare(ctx, node->name, declared_type, node->mutable_, node->loc)) return false;
    return true;
}

static bool tc_function_decl(AstFunctionDecl *node, Context *ctx) {
    Type *ret = resolve_type(ctx, node->return_type_name);
    if (!ret) TC_ERR(ctx, node->loc, node->return_type_name.len,
                     "unknown return type '" SV_FMT "'", SV_ARG(node->return_type_name));

    push_scope(ctx);
    push_return_type(ctx, ret);

    // Declare parameters in the function's scope
    for (size_t i = 0; i < node->params.len; i++) {
        Param *p = &node->params.data[i];
        Type *pt = resolve_type(ctx, p->type_name);
        if (!pt) TC_ERR(ctx, p->loc, p->type_name.len,
                        "unknown parameter type '" SV_FMT "'", SV_ARG(p->type_name));
        // A parameter with a mut type (mut Point, mut &Node) is locally writable —
        // declare it as mutable so field writes are allowed
        bool param_writable = (pt->kind == TY_STRUCT && pt->struct_.mutable_) ||
                              (pt->kind == TY_REF    && pt->ref.mutable_);
        if (!scope_declare(ctx, p->name, pt, param_writable, p->loc)) return false;
    }

    bool ok = tc_node(node->body, ctx);
    pop_return_type(ctx);
    pop_scope(ctx);
    return ok;
}

static bool tc_extern_function_decl(AstExternFunctionDecl *node, Context *ctx) {
    // Already hoisted in the first pass of tc_program.
    // Validate types are known.
    if (!resolve_type(ctx, node->return_type_name))
        TC_ERR(ctx, node->loc, node->return_type_name.len,
               "unknown return type '" SV_FMT "'", SV_ARG(node->return_type_name));
    for (size_t i = 0; i < node->params.len; i++) {
        if (!resolve_type(ctx, node->params.data[i].type_name))
            TC_ERR(ctx, node->params.data[i].loc,
                   node->params.data[i].type_name.len,
                   "unknown parameter type '" SV_FMT "'",
                   SV_ARG(node->params.data[i].type_name));
    }
    return true;
}

static bool tc_block(AstBlock *node, Context *ctx) {
    push_scope(ctx);
    for (size_t i = 0; i < node->body.len; i++) {
        if (!tc_node(node->body.data[i], ctx)) {
            pop_scope(ctx);
            return false;
        }
    }
    pop_scope(ctx);
    return true;
}

static bool tc_return(AstReturn *node, Context *ctx) {
    if (!tc_node(node->expr, ctx)) return false;

    Type *expected = current_return_type(ctx);
    if (!expected) TC_ERR(ctx, node->loc, 6, "return outside of a function"); // "return" = 6

    // Pin any untyped literal to the expected return type
    if (!pin_numeric_literal(node->expr, expected, ctx)) return false;
    if (!pin_none_literal(node->expr, expected, ctx)) return false;

    if (!is_assignable(expected, node->expr->type))
        TC_ERR(ctx, node->expr->loc, node_span(node->expr),
               "cannot return '%s' from function expecting '%s'",
               type_to_string(node->expr->type, ctx->arena),
               type_to_string(expected, ctx->arena));

    node->type = node->expr->type;
    return true;
}

static bool tc_if(AstIf *node, Context *ctx) {
    if (!tc_node(node->cond, ctx)) return false;

    if (node->cond->type != TY_BOOL_SINGLETON)
        TC_ERR(ctx, node->cond->loc, 1,
               "if condition must be boolean, got '%s'",
               type_to_string(node->cond->type, ctx->arena));

    if (!tc_node(node->then, ctx)) return false;
    if (node->else_ && !tc_node(node->else_, ctx)) return false;
    return true;
}

static bool tc_while(AstWhile *node, Context *ctx) {
    if (!tc_node(node->cond, ctx)) return false;

    if (node->cond->type != TY_BOOL_SINGLETON)
        TC_ERR(ctx, node->cond->loc, 1,
               "while condition must be boolean, got '%s'",
               type_to_string(node->cond->type, ctx->arena));

    ctx->loop_depth++;
    bool ok = tc_node(node->body, ctx);
    ctx->loop_depth--;
    return ok;
}

static bool tc_break(Node *node, Context *ctx) {
    if (ctx->loop_depth == 0)
        TC_ERR(ctx, node->loc, 5, "break outside of a loop"); // "break" = 5
    return true;
}

static bool tc_continue(Node *node, Context *ctx) {
    if (ctx->loop_depth == 0)
        TC_ERR(ctx, node->loc, 8, "continue outside of a loop"); // "continue" = 8
    return true;
}

static bool tc_identifier(AstIdentifier *node, Context *ctx) {
    Type *type = scope_lookup(ctx, node->name);
    if (!type)
        TC_ERR(ctx, node->loc, node->name.len,
               "undefined symbol '" SV_FMT "'", SV_ARG(node->name));
    node->type = type;
    return true;
}

static bool tc_numeric_literal(AstNumericLiteral *node, Context * /*ctx*/) {
    // Assign an untyped marker — will be pinned to a concrete type at the
    // point of use (assignment, return, call argument). Falls back to i64/f64
    // when no target type is available (e.g. `let x = 0;` with no hint).
    bool is_float = false;
    for (size_t i = 0; i < node->raw.len; i++) {
        if (node->raw.data[i] == '.') { is_float = true; break; }
    }
    node->type = is_float ? TY_UNTYPED_FLOAT_SINGLETON : TY_UNTYPED_INT_SINGLETON;
    return true;
}

static bool tc_string_literal(AstStringLiteral *node, Context * /*ctx*/) {
    node->type = TY_STRING_SINGLETON;
    return true;
}

static bool tc_boolean_literal(AstBooleanLiteral *node, Context * /*ctx*/) {
    node->type = TY_BOOL_SINGLETON;
    return true;
}

// ---------------------------------------------------------------------------
// alloc / free
// ---------------------------------------------------------------------------

static bool tc_alloc_expr(AstAllocExpr *node, Context *ctx) {
    // Resolve the target type
    Type *inner = resolve_type(ctx, node->type_name);
    if (!inner)
        TC_ERR(ctx, node->loc, node->type_name.len,
               "unknown type '" SV_FMT "' in alloc", SV_ARG(node->type_name));

    // If there's a struct literal initialiser, typecheck it
    if (node->init) {
        if (!tc_node(node->init, ctx)) return false;
        // The init must match the allocated type (strip outer ref/optional wrappers)
        Type *struct_type = inner;
        while (struct_type && (struct_type->kind == TY_REF ||
                               struct_type->kind == TY_OPTIONAL))
            struct_type = (struct_type->kind == TY_REF)
                          ? struct_type->ref.inner
                          : struct_type->optional.inner;
        // init->type is the struct type set by tc_struct_literal
        // Compare by name only — mutability differs (literal is always mut)
        if (struct_type && struct_type->kind == TY_STRUCT &&
            node->init->type && node->init->type->kind == TY_STRUCT &&
            !sv_eq(struct_type->struct_.name, node->init->type->struct_.name))
            TC_ERR(ctx, node->loc, node->type_name.len,
                   "alloc type '%s' does not match initialiser type '%s'",
                   type_to_string(inner, ctx->arena),
                   type_to_string(node->init->type, ctx->arena));
    }

    // alloc T returns mut &T — mutable reference
    node->type = make_ref_type(ctx->arena, inner, true);
    return true;
}

static bool tc_free_stmt(AstFreeStmt *node, Context *ctx) {
    if (!tc_node(node->expr, ctx)) return false;
    Type *t = node->expr->type;
    if (!t || t->kind != TY_REF)
        TC_ERR(ctx, node->expr->loc, node_span(node->expr),
               "free requires a reference type, got '%s'",
               type_to_string(t, ctx->arena));
    return true;
}

// NOTE: force-unwrap (!) is a temporary escape hatch.
// by safe unwrapping (if let) in a future phase.
static bool tc_unwrap_expr(AstUnwrapExpr *node, Context *ctx) {
    if (!tc_node(node->expr, ctx)) return false;

    Type *t = node->expr->type;
    if (!t || t->kind != TY_OPTIONAL)
        TC_ERR(ctx, node->loc, 1,
               "cannot unwrap non-optional type '%s' with '!'",
               type_to_string(t, ctx->arena));

    // The result is the inner type T
    node->type = t->optional.inner;
    return true;
}

static bool tc_binary_expr(AstBinaryExpr *node, Context *ctx) {
    if (!tc_node(node->left, ctx))  return false;
    if (!tc_node(node->right, ctx)) return false;

    // Pin untyped sides against the opposite side's concrete type
    if (node->left->type && node->right->type) {
        if (node->left->type->kind == TY_UNTYPED_INT ||
            node->left->type->kind == TY_UNTYPED_FLOAT) {
            // left is untyped: pin it to the right's type if right is concrete
            if (node->right->type->kind != TY_UNTYPED_INT &&
                node->right->type->kind != TY_UNTYPED_FLOAT)
                if (!pin_numeric_literal(node->left, node->right->type, ctx)) return false;
        } else if (node->right->type->kind == TY_UNTYPED_INT ||
                   node->right->type->kind == TY_UNTYPED_FLOAT) {
            // right is untyped: pin it to the left's concrete type
            if (!pin_numeric_literal(node->right, node->left->type, ctx)) return false;
        }
    }

    Type *lt = node->left->type;
    Type *rt = node->right->type;

    // Arithmetic operators
    if (sv_eq_cstr(node->op, "+") || sv_eq_cstr(node->op, "-") ||
        sv_eq_cstr(node->op, "*") || sv_eq_cstr(node->op, "/") ||
        sv_eq_cstr(node->op, "%")) {
        Type *result = coerce_types(lt, rt);
        if (!result)
            TC_ERR(ctx, node->loc, node->op.len,
                   "cannot apply '%s' to '%s' and '%s'",
                   node->op.data,
                   type_to_string(lt, ctx->arena),
                   type_to_string(rt, ctx->arena));
        // If result is still untyped (both sides untyped), resolve to default
        node->type = untyped_default(result);
        return true;
    }

    // Comparison operators → boolean result
    if (sv_eq_cstr(node->op, "<")  || sv_eq_cstr(node->op, ">") ||
        sv_eq_cstr(node->op, "<=") || sv_eq_cstr(node->op, ">=")) {
        bool lt_numeric = lt->kind == TY_INT || lt->kind == TY_FLOAT ||
                          lt->kind == TY_UNTYPED_INT || lt->kind == TY_UNTYPED_FLOAT;
        bool rt_numeric = rt->kind == TY_INT || rt->kind == TY_FLOAT ||
                          rt->kind == TY_UNTYPED_INT || rt->kind == TY_UNTYPED_FLOAT;
        if (!lt_numeric || !rt_numeric)
            TC_ERR(ctx, node->loc, node->op.len,
                   "comparison requires numeric operands, got '%s' and '%s'",
                   type_to_string(lt, ctx->arena),
                   type_to_string(rt, ctx->arena));
        node->type = TY_BOOL_SINGLETON;
        return true;
    }

    // Equality operators → boolean result (any types allowed)
    if (sv_eq_cstr(node->op, "==") || sv_eq_cstr(node->op, "!=")) {
        // Pin none literals against the opposite side's type
        if (node->left->type && node->right->kind == NK_NONE_LITERAL)
            if (!pin_none_literal(node->right, node->left->type, ctx)) return false;
        if (node->right->type && node->left->kind == NK_NONE_LITERAL)
            if (!pin_none_literal(node->left, node->right->type, ctx)) return false;
        node->type = TY_BOOL_SINGLETON;
        return true;
    }

    TC_ERR(ctx, node->loc, node->op.len,
           "unknown binary operator '" SV_FMT "'", SV_ARG(node->op));
}

// Walk a field-access chain to its root identifier, if any.
// Returns the root AstIdentifier*, or NULL if the root is not an identifier.
static AstIdentifier *lvalue_root(Node *node) {
    while (node->kind == NK_FIELD_ACCESS)
        node = ((AstFieldAccess *)node)->object;
    if (node->kind == NK_IDENTIFIER)
        return (AstIdentifier *)node;
    return NULL;
}

// Returns true if `node` is a valid, mutable lvalue.
// - NK_IDENTIFIER: binding must be declared var (mutable_ in scope)
// - NK_FIELD_ACCESS: the root variable must be var AND the struct/ref type must be mut
static bool is_mutable_lvalue(Node *node, Context *ctx, Loc *err_loc, size_t *err_len,
                               const char **err_msg) {
    if (node->kind == NK_IDENTIFIER) {
        AstIdentifier *id = (AstIdentifier *)node;
        if (!scope_is_mutable(ctx, id->name)) {
            *err_loc = id->loc;
            *err_len = id->name.len;
            *err_msg = "cannot assign to immutable variable (declared with let)";
            return false;
        }
        return true;
    }

    if (node->kind == NK_FIELD_ACCESS) {
        AstFieldAccess *fa = (AstFieldAccess *)node;

        // The object's type must allow field writes.
        // For &T: the ref itself must be mut (&T with mutable_=true)
        // For T (struct): the struct type must be mut
        Type *obj_type = fa->object->type;
        bool type_mutable = false;
        if (obj_type && obj_type->kind == TY_REF) {
            type_mutable = obj_type->ref.mutable_;
        } else if (obj_type && obj_type->kind == TY_STRUCT) {
            type_mutable = obj_type->struct_.mutable_;
        }

        if (!type_mutable) {
            *err_loc = fa->loc;
            *err_len = fa->field.len;
            *err_msg = "cannot write field of non-mutable type (use mut T)";
            return false;
        }

        // Also check that the root binding is var
        AstIdentifier *root = lvalue_root(node);
        if (root && !scope_is_mutable(ctx, root->name)) {
            *err_loc = root->loc;
            *err_len = root->name.len;
            *err_msg = "cannot assign to immutable variable (declared with let)";
            return false;
        }
        return true;
    }

    *err_loc = node->loc;
    *err_len = 1;
    *err_msg = "expression is not assignable";
    return false;
}

static bool tc_assignment_expr(AstAssignmentExpr *node, Context *ctx) {
    if (!tc_node(node->left, ctx))  return false;
    if (!tc_node(node->right, ctx)) return false;

    // Validate that the left-hand side is a mutable lvalue
    Loc err_loc; size_t err_len; const char *err_msg;
    if (!is_mutable_lvalue(node->left, ctx, &err_loc, &err_len, &err_msg))
        TC_ERR(ctx, err_loc, err_len, "%s", err_msg);

    Type *lt = node->left->type;

    // Pin any untyped literal on the rhs to the lhs type
    if (!pin_numeric_literal(node->right, lt, ctx)) return false;
    if (!pin_none_literal(node->right, lt, ctx)) return false;

    Type *rt = node->right->type;

    if (!is_assignable(lt, rt))
        TC_ERR(ctx, node->loc, node->op.len,
               "cannot assign '%s' to '%s'",
               type_to_string(rt, ctx->arena),
               type_to_string(lt, ctx->arena));

    node->type = lt;
    return true;
}

static bool tc_call_expr(AstCallExpr *node, Context *ctx) {
    if (!tc_node(node->callee, ctx)) return false;

    Type *callee_type = node->callee->type;

    if (callee_type->kind == TY_FUNCTION) {
        size_t expected = callee_type->function.params.len;
        size_t got      = node->args.len;
        if (expected != got)
            TC_ERR(ctx, node->loc, node->callee->type ? 1 : 1,
                   "expected %zu argument(s) but got %zu", expected, got);

        for (size_t i = 0; i < node->args.len; i++) {
            if (!tc_node(node->args.data[i], ctx)) return false;
            Type *param = callee_type->function.params.data[i];
            // Pin any untyped literal to the parameter type
            if (!pin_numeric_literal(node->args.data[i], param, ctx)) return false;
            if (!pin_none_literal(node->args.data[i], param, ctx)) return false;
            Type *arg   = node->args.data[i]->type;
            if (!is_assignable(param, arg))
                TC_ERR(ctx, node->args.data[i]->loc, 1,
                       "argument %zu: cannot pass '%s' as '%s'",
                       i + 1,
                       type_to_string(arg, ctx->arena),
                       type_to_string(param, ctx->arena));
        }

        node->type = callee_type->function.ret;
        return true;
    }

    if (callee_type->kind == TY_EXT_FUNCTION) {
        size_t min_args = callee_type->ext_function.params.len;
        bool   variadic = callee_type->ext_function.variadic;

        if (variadic ? node->args.len < min_args : node->args.len != min_args)
            TC_ERR(ctx, node->loc, 1,
                   "expected %s%zu argument(s) but got %zu",
                   variadic ? "at least " : "",
                   min_args, node->args.len);

        for (size_t i = 0; i < node->args.len; i++) {
            if (!tc_node(node->args.data[i], ctx)) return false;

            // Only validate fixed params; skip type check for variadic tail
            if (i >= min_args) continue;

            Type *param = callee_type->ext_function.params.data[i];
            // Pin any untyped literal to the parameter type
            if (!pin_numeric_literal(node->args.data[i], param, ctx)) return false;
            if (!pin_none_literal(node->args.data[i], param, ctx)) return false;
            Type *arg   = node->args.data[i]->type;

            // ptr params accept anything (e.g. printf format string)
            if (param->kind == TY_PTR) continue;

            if (!is_assignable(param, arg))
                TC_ERR(ctx, node->args.data[i]->loc, 1,
                       "argument %zu: cannot pass '%s' as '%s'",
                       i + 1,
                       type_to_string(arg, ctx->arena),
                       type_to_string(param, ctx->arena));
        }

        node->type = callee_type->ext_function.ret;
        return true;
    }

    TC_ERR(ctx, node->loc, 1,
           "expression is not callable (type: '%s')",
           type_to_string(callee_type, ctx->arena));
}

static bool tc_struct_decl(AstStructDecl *node, Context *ctx) {
    // Already hoisted in the first pass of tc_program; type is on node->type.
    // Second pass: validate that all field types are known (already done in hoist).
    // Nothing more to do here — just succeed.
    return true;
}

static bool tc_struct_literal(AstStructLiteral *node, Context *ctx) {
    // Look up the struct type
    Type *struct_type = scope_lookup(ctx, node->struct_name);
    if (!struct_type)
        TC_ERR(ctx, node->loc, node->struct_name.len,
               "unknown struct '" SV_FMT "'", SV_ARG(node->struct_name));
    if (struct_type->kind != TY_STRUCT)
        TC_ERR(ctx, node->loc, node->struct_name.len,
               "'" SV_FMT "' is not a struct", SV_ARG(node->struct_name));

    size_t num_fields = struct_type->struct_.fields.len;

    // Check we got exactly the right number of fields
    if (node->fields.len != num_fields)
        TC_ERR(ctx, node->loc, node->struct_name.len,
               "struct '" SV_FMT "' has %zu field(s) but %zu were provided",
               SV_ARG(node->struct_name), num_fields, node->fields.len);

    // Check each provided field — name must exist, type must match, no duplicates
    bool seen[64] = {false}; // support up to 64 fields without heap allocation
    for (size_t i = 0; i < node->fields.len; i++) {
        StructInit *init = &node->fields.data[i];
        int idx = struct_field_index(struct_type, init->name);
        if (idx < 0)
            TC_ERR(ctx, init->loc, init->name.len,
                   "struct '" SV_FMT "' has no field '" SV_FMT "'",
                   SV_ARG(node->struct_name), SV_ARG(init->name));
        if (seen[idx])
            TC_ERR(ctx, init->loc, init->name.len,
                   "field '" SV_FMT "' provided more than once",
                   SV_ARG(init->name));
        seen[idx] = true;

        if (!tc_node(init->value, ctx)) return false;

        Type *expected = struct_field_type(struct_type, idx);
        // Pin untyped literals and none to the expected field type
        if (!pin_numeric_literal(init->value, expected, ctx)) return false;
        if (!pin_none_literal(init->value, expected, ctx)) return false;
        if (!is_assignable(expected, init->value->type))
            TC_ERR(ctx, init->loc, init->name.len,
                   "field '" SV_FMT "': cannot assign '%s' to '%s'",
                   SV_ARG(init->name),
                   type_to_string(init->value->type, ctx->arena),
                   type_to_string(expected, ctx->arena));
    }

    node->type = make_struct_type(ctx->arena, struct_type->struct_.name,
                                  struct_type->struct_.fields, true); // literals are mut
    return true;
}

static bool tc_field_access(AstFieldAccess *node, Context *ctx) {
    if (!tc_node(node->object, ctx)) return false;

    Type *obj_type = node->object->type;

    // Auto-deref &T — preserve mutability from the ref
    bool parent_mutable = false;
    if (obj_type && obj_type->kind == TY_REF) {
        parent_mutable = obj_type->ref.mutable_;
        obj_type = obj_type->ref.inner;
    } else if (obj_type && obj_type->kind == TY_STRUCT) {
        parent_mutable = obj_type->struct_.mutable_;
    }

    // &T? (or T?) requires unwrapping before field access
    if (obj_type && obj_type->kind == TY_OPTIONAL)
        TC_ERR(ctx, node->loc, node->field.len,
               "cannot access field '" SV_FMT "' on optional type '%s' — unwrap with '!' first",
               SV_ARG(node->field),
               type_to_string(node->object->type, ctx->arena));

    if (!obj_type || obj_type->kind != TY_STRUCT)
        TC_ERR(ctx, node->loc, node->field.len,
               "cannot access field '" SV_FMT "' on non-struct type '%s'",
               SV_ARG(node->field),
               type_to_string(node->object->type, ctx->arena));

    int idx = struct_field_index(obj_type, node->field);
    if (idx < 0)
        TC_ERR(ctx, node->loc, node->field.len,
               "struct '" SV_FMT "' has no field '" SV_FMT "'",
               SV_ARG(obj_type->struct_.name), SV_ARG(node->field));

    Type *field_type = struct_field_type(obj_type, idx);

    // Propagate mutability: accessing a struct field through a mutable parent
    // makes that field's struct type mutable too
    if (parent_mutable && field_type && field_type->kind == TY_STRUCT && !field_type->struct_.mutable_)
        field_type = make_struct_type(ctx->arena, field_type->struct_.name,
                                     field_type->struct_.fields, true);

    node->type = field_type;
    return true;
}

// ---------------------------------------------------------------------------
// Dispatch
// ---------------------------------------------------------------------------

static bool tc_node(Node *node, Context *ctx) {
    static_assert(NK_COUNT == 24, "tc_node: NodeKind changed, update this switch");

    if (!node) {
        snprintf(ctx->errbuf, sizeof(ctx->errbuf), "internal: NULL node passed to tc_node");
        return false;
    }

    switch (node->kind) {
        case NK_PROGRAM:              return tc_program((AstProgram *)node, ctx);
        case NK_VAR_DECL:             return tc_var_decl((AstVarDecl *)node, ctx);
        case NK_FUNCTION_DECL:        return tc_function_decl((AstFunctionDecl *)node, ctx);
        case NK_EXTERN_FUNCTION_DECL: return tc_extern_function_decl((AstExternFunctionDecl *)node, ctx);
        case NK_BLOCK:                return tc_block((AstBlock *)node, ctx);
        case NK_RETURN:               return tc_return((AstReturn *)node, ctx);
        case NK_IF:                   return tc_if((AstIf *)node, ctx);
        case NK_WHILE:                return tc_while((AstWhile *)node, ctx);
        case NK_BREAK:                return tc_break(node, ctx);
        case NK_CONTINUE:             return tc_continue(node, ctx);
        case NK_STRUCT_DECL:          return tc_struct_decl((AstStructDecl *)node, ctx);
        case NK_STRUCT_LITERAL:       return tc_struct_literal((AstStructLiteral *)node, ctx);
        case NK_FIELD_ACCESS:         return tc_field_access((AstFieldAccess *)node, ctx);
        case NK_IDENTIFIER:           return tc_identifier((AstIdentifier *)node, ctx);
        case NK_NUMERIC_LITERAL:      return tc_numeric_literal((AstNumericLiteral *)node, ctx);
        case NK_STRING_LITERAL:       return tc_string_literal((AstStringLiteral *)node, ctx);
        case NK_BOOLEAN_LITERAL:      return tc_boolean_literal((AstBooleanLiteral *)node, ctx);
        case NK_NONE_LITERAL:         return tc_none_literal(node, ctx);
        case NK_BINARY_EXPR:          return tc_binary_expr((AstBinaryExpr *)node, ctx);
        case NK_ASSIGNMENT_EXPR:      return tc_assignment_expr((AstAssignmentExpr *)node, ctx);
        case NK_CALL_EXPR:            return tc_call_expr((AstCallExpr *)node, ctx);
        case NK_UNWRAP_EXPR:          return tc_unwrap_expr((AstUnwrapExpr *)node, ctx);
        case NK_ALLOC_EXPR:           return tc_alloc_expr((AstAllocExpr *)node, ctx);
        case NK_FREE_STMT:            return tc_free_stmt((AstFreeStmt *)node, ctx);
        case NK_COUNT:                break;
    }

    snprintf(ctx->errbuf, sizeof(ctx->errbuf),
             "internal: unhandled node kind %d", (int)node->kind);
    return false;
}

// ---------------------------------------------------------------------------
// Public entry point
// ---------------------------------------------------------------------------

bool typecheck(Node *node, Context *ctx) {
    return tc_node(node, ctx);
}
