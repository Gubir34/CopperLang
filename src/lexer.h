#ifndef COPPER_LEXER_H
#define COPPER_LEXER_H

#include "common.h"

typedef enum {
    /* punctuation */
    T_LPAREN, T_RPAREN, T_LBRACKET, T_RBRACKET, T_LBRACE, T_RBRACE,
    T_COMMA, T_DOT, T_COLON, T_SEMICOLON, T_AT,
    T_PLUS, T_MINUS, T_STAR, T_SLASH, T_SLASHSLASH, T_PERCENT, T_STARSTAR,
    T_AMP, T_PIPE, T_CARET, T_TILDE,
    T_EQ, T_EQEQ, T_NE, T_LT, T_LE, T_GT, T_GE,
    T_PLUSEQ, T_MINUSEQ, T_STAREQ, T_SLASHEQ, T_SLASHSLASHEQ, T_PERCENTEQ, T_STARSTAREQ,
    T_AMPEQ, T_PIPEEQ, T_CARETEQ, T_LSHIFTEQ, T_RSHIFTEQ,
    T_LSHIFT, T_RSHIFT, T_WALRUS,
    T_FATARROW, T_ARROW,
    /* literals */
    T_NAME, T_INT, T_FLOAT, T_STRING, T_FSTRING,
    /* keywords */
    T_AND, T_AS, T_ASSERT, T_BREAK, T_CASE /* unused: soft keyword */, T_CLASS, T_CONTINUE, T_DEF, T_DEL,
    T_ELIF, T_ELSE, T_EXCEPT, T_FALSE, T_FINALLY, T_FN /* unused: fn is a soft keyword */, T_LAMBDA, T_FOR, T_FROM, T_GLOBAL,
    T_IF, T_IMPORT, T_IN, T_IS, T_MATCH, T_NIL, T_NONLOCAL, T_NOT, T_OR, T_PASS,
    T_RAISE, T_RETURN, T_TRUE, T_TRY, T_WHILE, T_WITH, T_YIELD,   /* keep T_YIELD last */
    /* layout */
    T_NEWLINE, T_INDENT, T_DEDENT,
    T_ERROR, T_EOF,
} TokenType;

typedef struct {
    TokenType type;
    const char* start;
    int length;
    int line;
} Token;

typedef struct {
    Token* tokens;
    int count;
    int capacity;
} TokenList;

/* Tokenizes the whole source. On error, the list contains a T_ERROR token
   (message in start/length) followed by T_EOF. */
void tokenize(const char* source, TokenList* out, int firstLine);
void freeTokens(TokenList* list);
const char* tokenTypeName(TokenType type);

#endif
