#include "parser.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>

// ---------------------------------------------------------------------------
// Parser state
// ---------------------------------------------------------------------------

typedef struct {
    TokenList *tokens;
    size_t     current;
    Arena     *arena;
    char       errbuf[512];
} Parser;

static inline Token *parser_peek(Parser *p, int offset) {
    size_t idx = p->current + (size_t)offset;
    // Always return the last token (EOF) if out of bounds
    if (idx >= p->tokens->len) return &p->tokens->data[p->tokens->len - 1];
    return &p->tokens->data[idx];
}

static inline Token *parser_eat(Parser *p) {
    Token *t = parser_peek(p, 0);
    if (p->current < p->tokens->len) p->current++;
    return t;
}

static inline bool parser_match(Parser *p, TokenType type) {
    return parser_peek(p, 0)->type == type;
}

// Consume a token of the expected type. On mismatch, write to errbuf and
// return NULL.
static Token *parser_expect(Parser *p, TokenType type, const char *msg) {
    if (!parser_match(p, type)) {
        Token *got = parser_peek(p, 0);
        // span = length of the unexpected token's text (at least 1)
        size_t span = got->value.len > 0 ? got->value.len : 1;
        snprintf(p->errbuf, sizeof(p->errbuf),
                 "[%u:%u:%zu] %s (got '%s')",
                 got->loc.line, got->loc.col, span,
                 msg, token_type_name(got->type));
        return NULL;
    }
    return parser_eat(p);
}

// Forward declarations
static Node *parse_statement(Parser *p);
static Node *parse_expression(Parser *p);
static Node *parse_block(Parser *p);
static Node *parse_alloc_expr(Parser *p);
static Node *parse_free_stmt(Parser *p);

// ---------------------------------------------------------------------------
// Type name parsing: [mut] {? | &}* <identifier>
//
// `mut` is optional and always first — it means the referenced value is
// mutable. Then zero or more prefix decorators (? for optional, & for
// reference), then a base type identifier.
//
// Examples:  i64, ?i64, &Node, mut &Node, ?&Node, mut ?&Node
//
// The encoded SV passed to resolve_type uses the same syntax, e.g.:
//   "?i64", "&Node", "?&Node", "mut &Node", "mut ?&Node"
// ---------------------------------------------------------------------------

static bool parse_type_name(Parser *p, SV *out, const char *err_msg) {
    // Optional leading 'mut'
    bool has_mut = false;
    if (parser_match(p, TK_MUT)) {
        parser_eat(p);
        has_mut = true;
    }

    // Consume prefix decorators: ? and & in any combination
    char prefix[16];
    int  prefix_len = 0;
    while (parser_match(p, TK_QUESTION) || parser_match(p, TK_AMPERSAND)) {
        if (prefix_len >= (int)(sizeof(prefix) - 1)) {
            snprintf(p->errbuf, sizeof(p->errbuf), "too many type decorators");
            return false;
        }
        Token *tok = parser_eat(p);
        prefix[prefix_len++] = (tok->type == TK_QUESTION) ? '?' : '&';
    }

    Token *type_tok = parser_expect(p, TK_IDENTIFIER, err_msg);
    if (!type_tok) return false;

    // Plain identifier with no decorators — return token SV directly
    if (!has_mut && prefix_len == 0) {
        *out = type_tok->value;
        return true;
    }

    // Build "mut prefixesTypeName"
    size_t mut_extra = has_mut ? 4 : 0; // "mut "
    size_t len = mut_extra + (size_t)prefix_len + type_tok->value.len;
    char *buf = (char *)arena_alloc(p->arena, len + 1, 1);
    size_t pos = 0;
    if (has_mut) { memcpy(buf + pos, "mut ", 4); pos += 4; }
    memcpy(buf + pos, prefix, (size_t)prefix_len); pos += (size_t)prefix_len;
    memcpy(buf + pos, type_tok->value.data, type_tok->value.len);
    pos += type_tok->value.len;
    buf[pos] = '\0';

    *out = sv_from_parts(buf, len);
    return true;
}

// ---------------------------------------------------------------------------
// Error propagation: if a sub-call returns NULL, errbuf is already set.
// Callers just return NULL to bubble the error up.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Params list: (name: type, name: type [, ...])
// Used by both fn and extern fn.
// is_extern: allows '...' variadic marker.
// out_variadic: set to true if '...' was found.
// ---------------------------------------------------------------------------

static bool parse_params(Parser *p, ParamList *out, bool is_extern, bool *out_variadic) {
    if (!parser_expect(p, TK_LPAREN, "expected '(' to open parameter list")) return false;

    if (out_variadic) *out_variadic = false;
    bool trailing_comma = false;

    while (!parser_match(p, TK_RPAREN)) {
        trailing_comma = false;

        // Variadic marker '...' only allowed in extern fn
        if (is_extern && parser_match(p, TK_DOTDOTDOT)) {
            parser_eat(p);
            if (out_variadic) *out_variadic = true;
            if (!parser_match(p, TK_RPAREN)) {
                Token *got = parser_peek(p, 0);
                size_t span = got->value.len > 0 ? got->value.len : 1;
                snprintf(p->errbuf, sizeof(p->errbuf),
                         "[%u:%u:%zu] '...' must be the last parameter (got '%s')",
                         got->loc.line, got->loc.col, span, token_type_name(got->type));
                return false;
            }
            break;
        }

        // Optional mut prefix: mut p: Point
        bool param_mut = false;
        if (parser_match(p, TK_MUT)) {
            parser_eat(p);
            param_mut = true;
        }

        Token *name_tok = parser_expect(p, TK_IDENTIFIER, "expected parameter name");
        if (!name_tok) return false;

        if (!parser_expect(p, TK_COLON, "expected ':' after parameter name")) return false;

        SV type_name;
        if (!parse_type_name(p, &type_name, "expected type name after ':'")) return false;

        Param param;
        param.name      = name_tok->value;
        param.type_name = type_name;
        param.mutable_  = param_mut;
        param.loc       = name_tok->loc;
        da_push(out, param);

        if (parser_match(p, TK_COMMA)) {
            trailing_comma = true;
            parser_eat(p);
        }
    }

    if (trailing_comma) {
        snprintf(p->errbuf, sizeof(p->errbuf), "trailing comma in parameter list");
        return false;
    }

    if (!parser_expect(p, TK_RPAREN, "expected ')' to close parameter list")) return false;
    return true;
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

// extern fn <name>(<params>) -> <type>;
static Node *parse_extern_function_decl(Parser *p) {
    Token *extern_tok = parser_eat(p); // extern
    if (!parser_expect(p, TK_FN, "expected 'fn' after 'extern'")) return NULL;

    Token *name_tok = parser_expect(p, TK_IDENTIFIER, "expected function name");
    if (!name_tok) return NULL;

    AstExternFunctionDecl *node = ast_alloc(p->arena, AstExternFunctionDecl,
                                            NK_EXTERN_FUNCTION_DECL, extern_tok->loc);
    node->name        = name_tok->value;
    node->is_variadic = false;

    if (!parse_params(p, &node->params, true, &node->is_variadic)) return NULL;
    if (!parser_expect(p, TK_ARROW, "expected '->' after parameter list")) return NULL;

    if (!parse_type_name(p, &node->return_type_name, "expected return type")) return NULL;

    if (!parser_expect(p, TK_SEMICOLON, "expected ';' after extern function declaration")) return NULL;
    return (Node *)node;
}

// fn <name>(<params>) -> <type> <block>
static Node *parse_function_decl(Parser *p) {
    Token *fn_tok = parser_eat(p); // fn

    Token *name_tok = parser_expect(p, TK_IDENTIFIER, "expected function name");
    if (!name_tok) return NULL;

    AstFunctionDecl *node = ast_alloc(p->arena, AstFunctionDecl, NK_FUNCTION_DECL, fn_tok->loc);
    node->name = name_tok->value;

    if (!parse_params(p, &node->params, false, NULL)) return NULL;
    if (!parser_expect(p, TK_ARROW, "expected '->' after parameter list")) return NULL;

    if (!parse_type_name(p, &node->return_type_name, "expected return type")) return NULL;

    node->body = parse_block(p);
    if (!node->body) return NULL;

    return (Node *)node;
}

// let [mut] <name> [: <type>] = <expr>;
static Node *parse_var_decl(Parser *p) {
    Token *let_tok = parser_eat(p); // let

    bool mutable_ = false;
    if (parser_match(p, TK_MUT)) {
        parser_eat(p);
        mutable_ = true;
    }

    Token *name_tok = parser_expect(p, TK_IDENTIFIER, "expected variable name");
    if (!name_tok) return NULL;

    AstVarDecl *node = ast_alloc(p->arena, AstVarDecl, NK_VAR_DECL, let_tok->loc);
    node->name     = name_tok->value;
    node->mutable_ = mutable_;

    // Optional type hint: ': type'
    if (parser_match(p, TK_COLON)) {
        parser_eat(p);
        if (!parse_type_name(p, &node->type_name, "expected type name after ':'")) return NULL;
    }

    if (!parser_expect(p, TK_EQ, "expected '=' in variable declaration")) return NULL;

    node->init = parse_expression(p);
    if (!node->init) return NULL;

    if (!parser_expect(p, TK_SEMICOLON, "expected ';' after variable declaration")) return NULL;
    return (Node *)node;
}

// return <expr>;
static Node *parse_return(Parser *p) {
    Token *ret_tok = parser_eat(p); // return

    AstReturn *node = ast_alloc(p->arena, AstReturn, NK_RETURN, ret_tok->loc);
    node->expr = parse_expression(p);
    if (!node->expr) return NULL;

    if (!parser_expect(p, TK_SEMICOLON, "expected ';' after return statement")) return NULL;
    return (Node *)node;
}

// if <cond> <stmt> [else <stmt>]
static Node *parse_if(Parser *p) {
    Token *if_tok = parser_eat(p); // if

    AstIf *node = ast_alloc(p->arena, AstIf, NK_IF, if_tok->loc);

    node->cond = parse_expression(p);
    if (!node->cond) return NULL;

    node->then = parse_statement(p);
    if (!node->then) return NULL;

    if (parser_match(p, TK_ELSE)) {
        parser_eat(p);
        node->else_ = parse_statement(p);
        if (!node->else_) return NULL;
    }

    return (Node *)node;
}

// { <stmts> }
static Node *parse_block(Parser *p) {
    Token *lbrace = parser_expect(p, TK_LBRACE, "expected '{' to open block");
    if (!lbrace) return NULL;

    AstBlock *node = ast_alloc(p->arena, AstBlock, NK_BLOCK, lbrace->loc);

    while (!parser_match(p, TK_RBRACE) && !parser_match(p, TK_EOF)) {
        Node *stmt = parse_statement(p);
        if (!stmt) return NULL;
        da_push(&node->body, stmt);
    }

    if (!parser_expect(p, TK_RBRACE, "expected '}' to close block")) return NULL;
    return (Node *)node;
}

// <expr>;   (expression used as a statement)
static Node *parse_expression_stmt(Parser *p) {
    Node *expr = parse_expression(p);
    if (!expr) return NULL;
    if (!parser_expect(p, TK_SEMICOLON, "expected ';' after expression statement")) return NULL;
    return expr;
}

// struct Name { field: type; ... }
static Node *parse_struct_decl(Parser *p) {
    Token *struct_tok = parser_eat(p); // struct

    Token *name_tok = parser_expect(p, TK_IDENTIFIER, "expected struct name");
    if (!name_tok) return NULL;

    if (!parser_expect(p, TK_LBRACE, "expected '{' to open struct body")) return NULL;

    AstStructDecl *node = ast_alloc(p->arena, AstStructDecl, NK_STRUCT_DECL, struct_tok->loc);
    node->name = name_tok->value;

    while (!parser_match(p, TK_RBRACE) && !parser_match(p, TK_EOF)) {
        Token *field_name = parser_expect(p, TK_IDENTIFIER, "expected field name");
        if (!field_name) return NULL;
        if (!parser_expect(p, TK_COLON, "expected ':' after field name")) return NULL;
        SV field_type_name;
        if (!parse_type_name(p, &field_type_name, "expected field type")) return NULL;
        if (!parser_expect(p, TK_SEMICOLON, "expected ';' after field declaration")) return NULL;

        StructField f;
        f.name      = field_name->value;
        f.type_name = field_type_name;
        f.loc       = field_name->loc;
        da_push(&node->fields, f);
    }

    if (!parser_expect(p, TK_RBRACE, "expected '}' to close struct body")) return NULL;
    return (Node *)node;
}

// Name{field=expr, ...}
static Node *parse_struct_literal(Parser *p, Token *name_tok) {
    parser_eat(p); // {

    AstStructLiteral *node = ast_alloc(p->arena, AstStructLiteral, NK_STRUCT_LITERAL, name_tok->loc);
    node->struct_name = name_tok->value;

    bool trailing_comma = false;
    while (!parser_match(p, TK_RBRACE) && !parser_match(p, TK_EOF)) {
        trailing_comma = false;

        Token *field_name = parser_expect(p, TK_IDENTIFIER, "expected field name");
        if (!field_name) return NULL;
        if (!parser_expect(p, TK_EQ, "expected '=' after field name in struct literal")) return NULL;

        Node *value = parse_expression(p);
        if (!value) return NULL;

        StructInit init;
        init.name  = field_name->value;
        init.value = value;
        init.loc   = field_name->loc;
        da_push(&node->fields, init);

        if (parser_match(p, TK_COMMA)) {
            trailing_comma = true;
            parser_eat(p);
        }
    }

    if (trailing_comma) {
        snprintf(p->errbuf, sizeof(p->errbuf), "trailing comma in struct literal");
        return NULL;
    }

    if (!parser_expect(p, TK_RBRACE, "expected '}' to close struct literal")) return NULL;
    return (Node *)node;
}

// while <cond> <block>
static Node *parse_while(Parser *p) {
    Token *while_tok = parser_eat(p); // while

    AstWhile *node = ast_alloc(p->arena, AstWhile, NK_WHILE, while_tok->loc);

    node->cond = parse_expression(p);
    if (!node->cond) return NULL;

    node->body = parse_block(p);
    if (!node->body) return NULL;

    return (Node *)node;
}

// break;
static Node *parse_break(Parser *p) {
    Token *tok = parser_eat(p); // break
    if (!parser_expect(p, TK_SEMICOLON, "expected ';' after break")) return NULL;
    return ast_alloc(p->arena, Node, NK_BREAK, tok->loc);
}

// continue;
static Node *parse_continue(Parser *p) {
    Token *tok = parser_eat(p); // continue
    if (!parser_expect(p, TK_SEMICOLON, "expected ';' after continue")) return NULL;
    return ast_alloc(p->arena, Node, NK_CONTINUE, tok->loc);
}

static Node *parse_statement(Parser *p) {
    switch (parser_peek(p, 0)->type) {
        case TK_EXTERN: return parse_extern_function_decl(p);
        case TK_FN:     return parse_function_decl(p);
        case TK_STRUCT: return parse_struct_decl(p);
        case TK_LET:    return parse_var_decl(p);
        case TK_RETURN: return parse_return(p);
        case TK_IF:     return parse_if(p);
        case TK_WHILE:  return parse_while(p);
        case TK_BREAK:  return parse_break(p);
        case TK_CONTINUE: return parse_continue(p);
        case TK_LBRACE: return parse_block(p);
        case TK_FREE:   return parse_free_stmt(p);
        default:        return parse_expression_stmt(p);
    }
}

// ---------------------------------------------------------------------------
// Expressions — standard precedence chain (lowest to highest)
//
//   assignment  (right-assoc)
//   equality    == !=
//   relational  < > <= >=
//   additive    + -
//   multiplicative  * / %
//   unary       (passthrough for now)
//   postfix     call()
//   primary     literals, identifiers, (grouped)
// ---------------------------------------------------------------------------

static Node *parse_primary(Parser *p);
static Node *parse_postfix(Parser *p);
static Node *parse_multiplicative(Parser *p);
static Node *parse_additive(Parser *p);
static Node *parse_relational(Parser *p);
static Node *parse_equality(Parser *p);
static Node *parse_assignment(Parser *p);

// alloc TypeName  /  alloc TypeName{field=expr, ...}
static Node *parse_alloc_expr(Parser *p) {
    Token *alloc_tok = parser_eat(p); // alloc

    SV type_name;
    if (!parse_type_name(p, &type_name, "expected type name after 'alloc'")) return NULL;

    AstAllocExpr *node = ast_alloc(p->arena, AstAllocExpr, NK_ALLOC_EXPR, alloc_tok->loc);
    node->type_name = type_name;
    node->init = NULL;

    // Optional struct literal initialiser: alloc T{field=expr, ...}
    // We need to know the base type name (without decorators) to build the struct literal.
    // Extract the bare identifier — it's the last segment of type_name after any & or ? prefixes.
    if (parser_match(p, TK_LBRACE)) {
        // Find the bare struct name: last non-decorator chars in type_name
        SV bare = type_name;
        for (size_t i = 0; i < type_name.len; i++) {
            if (type_name.data[i] != '?' && type_name.data[i] != '&' &&
                !(i < 4 && type_name.data[i] == 'm')) { // skip "mut "
                bare = sv_from_parts(type_name.data + i, type_name.len - i);
                break;
            }
        }
        // Strip "mut " prefix if present
        if (bare.len > 4 && bare.data[0] == 'm' && bare.data[1] == 'u' &&
            bare.data[2] == 't' && bare.data[3] == ' ')
            bare = sv_from_parts(bare.data + 4, bare.len - 4);

        // Use parse_struct_literal with a fake name token
        Token name_tok;
        name_tok.type  = TK_IDENTIFIER;
        name_tok.value = bare;
        name_tok.loc   = alloc_tok->loc;
        node->init = parse_struct_literal(p, &name_tok);
        if (!node->init) return NULL;
    }

    return (Node *)node;
}

// free <expr>;
static Node *parse_free_stmt(Parser *p) {
    Token *free_tok = parser_eat(p); // free
    AstFreeStmt *node = ast_alloc(p->arena, AstFreeStmt, NK_FREE_STMT, free_tok->loc);
    node->expr = parse_expression(p);
    if (!node->expr) return NULL;
    if (!parser_expect(p, TK_SEMICOLON, "expected ';' after free statement")) return NULL;
    return (Node *)node;
}

static Node *parse_primary(Parser *p) {
    Token *cur = parser_peek(p, 0);

    switch (cur->type) {
        case TK_IDENTIFIER: {
            Token *t = parser_eat(p);
            // Identifier followed by '{' → struct literal
            if (parser_match(p, TK_LBRACE)) {
                return parse_struct_literal(p, t);
            }
            AstIdentifier *node = ast_alloc(p->arena, AstIdentifier, NK_IDENTIFIER, t->loc);
            node->name = t->value;
            return (Node *)node;
        }
        case TK_NUMBER: {
            Token *t = parser_eat(p);
            AstNumericLiteral *node = ast_alloc(p->arena, AstNumericLiteral, NK_NUMERIC_LITERAL, t->loc);
            node->raw   = t->value;
            // Use strtod for both int and float literals; the typechecker determines the final type
            node->value = strtod(t->value.data, NULL);
            return (Node *)node;
        }
        case TK_STRING: {
            Token *t = parser_eat(p);
            AstStringLiteral *node = ast_alloc(p->arena, AstStringLiteral, NK_STRING_LITERAL, t->loc);
            node->value = t->value;
            return (Node *)node;
        }
        case TK_TRUE:
        case TK_FALSE: {
            Token *t = parser_eat(p);
            AstBooleanLiteral *node = ast_alloc(p->arena, AstBooleanLiteral, NK_BOOLEAN_LITERAL, t->loc);
            node->value = (t->type == TK_TRUE);
            return (Node *)node;
        }
        case TK_NONE: {
            Token *t = parser_eat(p);
            // none literal — type is resolved by typechecker from context
            return ast_alloc(p->arena, Node, NK_NONE_LITERAL, t->loc);
        }
        case TK_ALLOC:
            return parse_alloc_expr(p);
        case TK_LPAREN: {
            parser_eat(p); // (
            Node *inner = parse_expression(p);
            if (!inner) return NULL;
            if (!parser_expect(p, TK_RPAREN, "expected ')' to close grouped expression")) return NULL;
            return inner;
        }
        default: {
            size_t span = cur->value.len > 0 ? cur->value.len : 1;
            snprintf(p->errbuf, sizeof(p->errbuf),
                     "[%u:%u:%zu] unexpected token '%s'",
                     cur->loc.line, cur->loc.col, span, token_type_name(cur->type));
            return NULL;
        }
    }
}

// <expr>(<args>) and <expr>.field — chained postfix operators
static Node *parse_postfix(Parser *p) {
    Node *left = parse_primary(p);
    if (!left) return NULL;

    while (true) {
        if (parser_match(p, TK_LPAREN)) {
            // Function call
            Token *lparen = parser_eat(p);
            AstCallExpr *call = ast_alloc(p->arena, AstCallExpr, NK_CALL_EXPR, left->loc);
            call->callee = left;

            bool trailing_comma = false;
            while (!parser_match(p, TK_RPAREN) && !parser_match(p, TK_EOF)) {
                trailing_comma = false;
                Node *arg = parse_expression(p);
                if (!arg) return NULL;
                da_push(&call->args, arg);

                if (parser_match(p, TK_COMMA)) {
                    trailing_comma = true;
                    parser_eat(p);
                } else {
                    break;
                }
            }

            if (trailing_comma) {
                snprintf(p->errbuf, sizeof(p->errbuf),
                         "[%u:%u:1] trailing comma in argument list",
                         lparen->loc.line, lparen->loc.col);
                return NULL;
            }

            if (!parser_expect(p, TK_RPAREN, "expected ')' to close argument list")) return NULL;
            left = (Node *)call;

        } else if (parser_match(p, TK_DOT)) {
            // Field access
            parser_eat(p); // .
            Token *field_tok = parser_expect(p, TK_IDENTIFIER, "expected field name after '.'");
            if (!field_tok) return NULL;

            AstFieldAccess *fa = ast_alloc(p->arena, AstFieldAccess, NK_FIELD_ACCESS, left->loc);
            fa->object = left;
            fa->field  = field_tok->value;
            left = (Node *)fa;

        } else if (parser_match(p, TK_BANG)) {
            // Force-unwrap: expr!
            Token *bang = parser_eat(p);
            AstUnwrapExpr *uw = ast_alloc(p->arena, AstUnwrapExpr, NK_UNWRAP_EXPR, bang->loc);
            uw->expr = left;
            left = (Node *)uw;

        } else {
            break;
        }
    }

    return left;
}

static Node *parse_multiplicative(Parser *p) {
    Node *left = parse_postfix(p);
    if (!left) return NULL;

    while (parser_match(p, TK_STAR) || parser_match(p, TK_SLASH) || parser_match(p, TK_PERCENT)) {
        Token *op = parser_eat(p);
        Node *right = parse_postfix(p);
        if (!right) return NULL;
        AstBinaryExpr *node = ast_alloc(p->arena, AstBinaryExpr, NK_BINARY_EXPR, left->loc);
        node->left  = left;
        node->right = right;
        node->op    = sv_from_cstr(token_type_name(op->type));
        left = (Node *)node;
    }
    return left;
}

static Node *parse_additive(Parser *p) {
    Node *left = parse_multiplicative(p);
    if (!left) return NULL;

    while (parser_match(p, TK_PLUS) || parser_match(p, TK_MINUS)) {
        Token *op = parser_eat(p);
        Node *right = parse_multiplicative(p);
        if (!right) return NULL;
        AstBinaryExpr *node = ast_alloc(p->arena, AstBinaryExpr, NK_BINARY_EXPR, left->loc);
        node->left  = left;
        node->right = right;
        node->op    = sv_from_cstr(token_type_name(op->type));
        left = (Node *)node;
    }
    return left;
}

static Node *parse_relational(Parser *p) {
    Node *left = parse_additive(p);
    if (!left) return NULL;

    while (parser_match(p, TK_LT)  || parser_match(p, TK_GT) ||
           parser_match(p, TK_LEQ) || parser_match(p, TK_GEQ)) {
        Token *op = parser_eat(p);
        Node *right = parse_additive(p);
        if (!right) return NULL;
        AstBinaryExpr *node = ast_alloc(p->arena, AstBinaryExpr, NK_BINARY_EXPR, left->loc);
        node->left  = left;
        node->right = right;
        node->op    = sv_from_cstr(token_type_name(op->type));
        left = (Node *)node;
    }
    return left;
}

static Node *parse_equality(Parser *p) {
    Node *left = parse_relational(p);
    if (!left) return NULL;

    while (parser_match(p, TK_EQEQ) || parser_match(p, TK_NEQ)) {
        Token *op = parser_eat(p);
        Node *right = parse_relational(p);
        if (!right) return NULL;
        AstBinaryExpr *node = ast_alloc(p->arena, AstBinaryExpr, NK_BINARY_EXPR, left->loc);
        node->left  = left;
        node->right = right;
        node->op    = sv_from_cstr(token_type_name(op->type));
        left = (Node *)node;
    }
    return left;
}

static Node *parse_assignment(Parser *p) {
    Node *left = parse_equality(p);
    if (!left) return NULL;

    TokenType t = parser_peek(p, 0)->type;
    if (t == TK_EQ || t == TK_PLUS_EQ || t == TK_MINUS_EQ ||
        t == TK_STAR_EQ || t == TK_SLASH_EQ || t == TK_PERCENT_EQ) {
        Token *op = parser_eat(p);
        Node *right = parse_assignment(p); // right-associative
        if (!right) return NULL;
        AstAssignmentExpr *node = ast_alloc(p->arena, AstAssignmentExpr, NK_ASSIGNMENT_EXPR, left->loc);
        node->left  = left;
        node->right = right;
        node->op    = sv_from_cstr(token_type_name(op->type));
        return (Node *)node;
    }

    return left;
}

static Node *parse_expression(Parser *p) {
    return parse_assignment(p);
}

// ---------------------------------------------------------------------------
// Top-level
// ---------------------------------------------------------------------------

static AstProgram *parse_program(Parser *p) {
    Loc loc = parser_peek(p, 0)->loc;
    AstProgram *program = ast_alloc(p->arena, AstProgram, NK_PROGRAM, loc);

    while (!parser_match(p, TK_EOF)) {
        Node *stmt = parse_statement(p);
        if (!stmt) return NULL;
        da_push(&program->body, stmt);
    }

    return program;
}

// ---------------------------------------------------------------------------
// Public entry point
// ---------------------------------------------------------------------------

ParseResult parse(TokenList *tokens, Arena *arena) {
    ParseResult result;
    result.program = NULL;
    result.error   = NULL;

    Parser p;
    p.tokens   = tokens;
    p.current  = 0;
    p.arena    = arena;
    p.errbuf[0] = '\0';

    AstProgram *program = parse_program(&p);

    if (!program || p.errbuf[0] != '\0') {
        result.error = arena_copy_str(arena, p.errbuf, strlen(p.errbuf));
        return result;
    }

    result.program = program;
    return result;
}
