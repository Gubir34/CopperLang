#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lexer.h"

typedef struct {
    const char* start;
    const char* current;
    int line;
    int depth;               /* bracket nesting */
    int indents[256];
    int indentCount;
    bool atLineStart;
    TokenList* out;
} Lexer;

static void push(Lexer* L, TokenType type, const char* start, int length, int line) {
    TokenList* t = L->out;
    if (t->count + 1 > t->capacity) {
        /* 1.5x: small boards hold the old and the new array at once while it grows */
        t->capacity = t->capacity < 64 ? 64 : t->capacity + t->capacity / 2;
        t->tokens = (Token*)realloc(t->tokens, sizeof(Token) * t->capacity);
        if (!t->tokens) {
            fprintf(stderr, "copper: out of memory (the source is too large)\n");
            exit(70);
        }
    }
    Token* tk = &t->tokens[t->count++];
    tk->type = type;
    tk->start = start;
    tk->length = length;
    tk->line = line;
}

static void error(Lexer* L, const char* msg) {
    push(L, T_ERROR, msg, (int)strlen(msg), L->line);
    push(L, T_EOF, "", 0, L->line);
}

static bool isAlpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || ((unsigned char)c >= 0x80);
}

static bool isDigit(char c) { return c >= '0' && c <= '9'; }

typedef struct { const char* word; TokenType type; } Keyword;
static const Keyword keywords[] = {
    {"and", T_AND}, {"as", T_AS}, {"assert", T_ASSERT}, {"break", T_BREAK},
    {"class", T_CLASS}, {"continue", T_CONTINUE}, {"def", T_DEF},
    {"del", T_DEL}, {"elif", T_ELIF}, {"else", T_ELSE}, {"except", T_EXCEPT},
    {"false", T_FALSE}, {"False", T_FALSE}, {"finally", T_FINALLY}, {"lambda", T_LAMBDA},
    {"for", T_FOR}, {"from", T_FROM}, {"global", T_GLOBAL}, {"if", T_IF},
    {"import", T_IMPORT}, {"in", T_IN}, {"is", T_IS},
    {"nil", T_NIL}, {"None", T_NIL}, {"nonlocal", T_NONLOCAL}, {"not", T_NOT},
    {"or", T_OR}, {"pass", T_PASS}, {"raise", T_RAISE}, {"return", T_RETURN},
    {"true", T_TRUE}, {"True", T_TRUE}, {"try", T_TRY}, {"while", T_WHILE},
    {"with", T_WITH}, {"yield", T_YIELD},
    {NULL, T_EOF},
};

static TokenType identType(const char* s, int len) {
    for (int i = 0; keywords[i].word; i++) {
        if ((int)strlen(keywords[i].word) == len && memcmp(keywords[i].word, s, len) == 0)
            return keywords[i].type;
    }
    return T_NAME;
}

/* Returns false on error (already reported). */
static bool lexString(Lexer* L, const char* tokStart, bool isF) {
    char q = *L->current;
    bool triple = L->current[1] == q && L->current[2] == q;
    int startLine = L->line;
    L->current += triple ? 3 : 1;
    for (;;) {
        char c = *L->current;
        if (c == '\0') {
            L->line = startLine;
            error(L, "unterminated string");
            return false;
        }
        if (triple) {
            if (c == q && L->current[1] == q && L->current[2] == q) {
                L->current += 3;
                break;
            }
        } else if (c == q) {
            L->current++;
            break;
        } else if (c == '\n') {
            error(L, "unterminated string (use triple quotes for multi-line strings)");
            return false;
        }
        if (c == '\n') L->line++;
        if (c == '\\' && L->current[1] != '\0') {
            if (L->current[1] == '\n') L->line++;
            L->current += 2;
            continue;
        }
        L->current++;
    }
    push(L, isF ? T_FSTRING : T_STRING, tokStart, (int)(L->current - tokStart), startLine);
    return true;
}

void tokenize(const char* source, TokenList* out, int firstLine) {
    Lexer L;
    L.start = source;
    L.current = source;
    L.line = firstLine;
    L.depth = 0;
    L.indents[0] = 0;
    L.indentCount = 1;
    L.atLineStart = true;
    L.out = out;
    /* about one token per five characters of source: one allocation for most files */
    out->capacity = (int)(strlen(source) / 5) + 64;
    out->tokens = (Token*)malloc(sizeof(Token) * (size_t)out->capacity);
    out->count = 0;
    if (!out->tokens) out->capacity = 0;

    for (;;) {
        if (L.atLineStart && L.depth == 0) {
            int col = 0;
            const char* p = L.current;
            while (*p == ' ' || *p == '\t' || *p == '\r') {
                if (*p == ' ') col++;
                else if (*p == '\t') col += 4;
                p++;
            }
            if (*p == '\0') { L.current = p; break; }
            if (*p == '\n') { L.current = p + 1; L.line++; continue; }
            if (*p == '#') {
                while (*p != '\n' && *p != '\0') p++;
                L.current = p;
                continue;
            }
            if (col > L.indents[L.indentCount - 1]) {
                if (L.indentCount >= 255) { error(&L, "too many indentation levels"); return; }
                L.indents[L.indentCount++] = col;
                push(&L, T_INDENT, p, 0, L.line);
            } else {
                while (col < L.indents[L.indentCount - 1]) {
                    L.indentCount--;
                    push(&L, T_DEDENT, p, 0, L.line);
                }
                if (col != L.indents[L.indentCount - 1]) {
                    error(&L, "unindent does not match any outer indentation level");
                    return;
                }
            }
            L.current = p;
            L.atLineStart = false;
        }

        const char* s = L.current;
        char c = *s;
        if (c == '\0') break;

        if (c == '\n') {
            L.current++;
            L.line++;
            if (L.depth == 0) {
                push(&L, T_NEWLINE, s, 0, L.line - 1);
                L.atLineStart = true;
            }
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r') { L.current++; continue; }
        if (c == '#') {
            while (*L.current != '\n' && *L.current != '\0') L.current++;
            continue;
        }
        if (c == '\\' && (s[1] == '\n' || (s[1] == '\r' && s[2] == '\n'))) {
            L.current += s[1] == '\n' ? 2 : 3;
            L.line++;
            continue;
        }

        /* numbers */
        if (isDigit(c) || (c == '.' && isDigit(s[1]))) {
            const char* p = s;
            bool isFloat = false;
            if (c == '0' && (p[1] == 'x' || p[1] == 'X' || p[1] == 'b' || p[1] == 'B' || p[1] == 'o' || p[1] == 'O')) {
                p += 2;
                while (isDigit(*p) || isAlpha(*p)) p++;
            } else {
                while (isDigit(*p) || *p == '_') p++;
                if (*p == '.' && isDigit(p[1])) {
                    isFloat = true;
                    p++;
                    while (isDigit(*p) || *p == '_') p++;
                } else if (*p == '.' && !isAlpha(p[1]) && p[1] != '.') {
                    isFloat = true;
                    p++;
                }
                if (*p == 'e' || *p == 'E') {
                    const char* q = p + 1;
                    if (*q == '+' || *q == '-') q++;
                    if (isDigit(*q)) {
                        isFloat = true;
                        p = q;
                        while (isDigit(*p)) p++;
                    }
                }
            }
            L.current = p;
            push(&L, isFloat ? T_FLOAT : T_INT, s, (int)(p - s), L.line);
            continue;
        }

        /* strings with optional prefix */
        if ((c == 'f' || c == 'F' || c == 'r' || c == 'R') && (s[1] == '"' || s[1] == '\'')) {
            L.current++;
            if (!lexString(&L, s, c == 'f' || c == 'F')) return;
            continue;
        }
        if ((c == 'f' || c == 'F' || c == 'r' || c == 'R') && (s[1] == 'r' || s[1] == 'R' || s[1] == 'f' || s[1] == 'F') &&
            (s[2] == '"' || s[2] == '\'') && ((c | 32) != (s[1] | 32))) {
            L.current += 2;
            if (!lexString(&L, s, true)) return;
            continue;
        }
        if (c == '"' || c == '\'') {
            if (!lexString(&L, s, false)) return;
            continue;
        }

        if (isAlpha(c)) {
            const char* p = s;
            while (isAlpha(*p) || isDigit(*p)) p++;
            L.current = p;
            push(&L, identType(s, (int)(p - s)), s, (int)(p - s), L.line);
            continue;
        }

        /* operators */
#define OP3(a, b, c3, t) if (s[0] == a && s[1] == b && s[2] == c3) { L.current += 3; push(&L, t, s, 3, L.line); continue; }
#define OP2(a, b, t) if (s[0] == a && s[1] == b) { L.current += 2; push(&L, t, s, 2, L.line); continue; }
        OP3('*', '*', '=', T_STARSTAREQ)
        OP3('/', '/', '=', T_SLASHSLASHEQ)
        OP3('<', '<', '=', T_LSHIFTEQ)
        OP3('>', '>', '=', T_RSHIFTEQ)
        OP2('<', '<', T_LSHIFT)
        OP2('>', '>', T_RSHIFT)
        OP2('&', '=', T_AMPEQ)
        OP2('|', '=', T_PIPEEQ)
        OP2('^', '=', T_CARETEQ)
        OP2(':', '=', T_WALRUS)
        OP2('=', '=', T_EQEQ)
        OP2('!', '=', T_NE)
        OP2('<', '=', T_LE)
        OP2('>', '=', T_GE)
        OP2('+', '=', T_PLUSEQ)
        OP2('-', '=', T_MINUSEQ)
        OP2('*', '=', T_STAREQ)
        OP2('/', '=', T_SLASHEQ)
        OP2('%', '=', T_PERCENTEQ)
        OP2('*', '*', T_STARSTAR)
        OP2('/', '/', T_SLASHSLASH)
        OP2('=', '>', T_FATARROW)
        OP2('-', '>', T_ARROW)
#undef OP2
#undef OP3
        TokenType t;
        switch (c) {
            case '(': t = T_LPAREN; L.depth++; break;
            case ')': t = T_RPAREN; if (L.depth > 0) L.depth--; break;
            case '[': t = T_LBRACKET; L.depth++; break;
            case ']': t = T_RBRACKET; if (L.depth > 0) L.depth--; break;
            case '{': t = T_LBRACE; L.depth++; break;
            case '}': t = T_RBRACE; if (L.depth > 0) L.depth--; break;
            case ',': t = T_COMMA; break;
            case '.': t = T_DOT; break;
            case ':': t = T_COLON; break;
            case ';': t = T_SEMICOLON; break;
            case '@': t = T_AT; break;
            case '+': t = T_PLUS; break;
            case '-': t = T_MINUS; break;
            case '*': t = T_STAR; break;
            case '/': t = T_SLASH; break;
            case '%': t = T_PERCENT; break;
            case '&': t = T_AMP; break;
            case '|': t = T_PIPE; break;
            case '^': t = T_CARET; break;
            case '~': t = T_TILDE; break;
            case '=': t = T_EQ; break;
            case '<': t = T_LT; break;
            case '>': t = T_GT; break;
            default:
                error(&L, "unexpected character");
                return;
        }
        L.current++;
        push(&L, t, s, 1, L.line);
    }

    if (out->count > 0) {
        TokenType last = out->tokens[out->count - 1].type;
        if (last != T_NEWLINE && last != T_DEDENT) push(&L, T_NEWLINE, L.current, 0, L.line);
    }
    while (L.indentCount > 1) {
        L.indentCount--;
        push(&L, T_DEDENT, L.current, 0, L.line);
    }
    push(&L, T_EOF, L.current, 0, L.line);
}

void freeTokens(TokenList* list) {
    free(list->tokens);
    list->tokens = NULL;
    list->count = list->capacity = 0;
}

const char* tokenTypeName(TokenType type) {
    switch (type) {
        case T_NEWLINE: return "newline";
        case T_INDENT: return "indent";
        case T_DEDENT: return "dedent";
        case T_EOF: return "end of file";
        default: return "token";
    }
}
