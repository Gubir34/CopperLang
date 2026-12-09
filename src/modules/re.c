/* re: regular expressions with Python's syntax.

   A pattern is parsed into a tree and compiled to instructions for a backtracking machine that
   works on the UTF-8 bytes of the subject, a code point at a time. Backtracking uses an explicit
   stack (no C recursion, so long subjects are fine); loops over something that can match
   nothing check that they made progress, so (a*)* terminates. Lookbehind needs a fixed width,
   as in Python. Positions given to and returned by the API are code point indices. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../builtins.h"
#include "../memory.h"
#include "../object.h"
#include "../util.h"
#include "../vm.h"

enum { F_IGNORECASE = 2, F_MULTILINE = 8, F_DOTALL = 16, F_VERBOSE = 64, F_ASCII = 256 };

/* ------------------------------------------------------------------ */
/* program                                                             */
/* ------------------------------------------------------------------ */

typedef enum {
    I_CHAR, I_ANY, I_ANYNL, I_CLASS, I_SPLIT, I_JMP, I_SAVE, I_MATCH, I_BOL, I_MBOL, I_EOL, I_MEOL,
    I_BOT, I_EOT, I_WORDB, I_NWORDB, I_BACKREF, I_LOOK, I_MARK, I_PROGRESS
} OpKind;

typedef struct {
    unsigned char op;
    unsigned char icase;   /* CHAR, CLASS, BACKREF: ignore case */
    unsigned char kind;    /* LOOK: 0 ahead, 1 not ahead, 2 behind, 3 not behind */
    int x, y;              /* CHAR: code point; CLASS/SAVE/BACKREF/MARK/PROGRESS: index; SPLIT/JMP: targets; LOOK: width */
} Inst;

typedef struct {
    int lo, hi;
} Range;

typedef struct {
    Range* r;
    int n, cap;
    bool neg;
} CharClass;

typedef struct {
    Inst* code;
    int n, cap;
    CharClass* classes;
    int nclasses, capClasses;
    int ngroups;           /* capturing groups, not counting group 0 */
    int nprogress;
    char** names;          /* names[i]: name of group i, or NULL */
    int flags;
} Prog;

static void freeProg(void* p) {
    Prog* g = (Prog*)p;
    if (!g) return;
    free(g->code);
    for (int i = 0; i < g->nclasses; i++) free(g->classes[i].r);
    free(g->classes);
    if (g->names) {
        for (int i = 0; i <= g->ngroups; i++) free(g->names[i]);
        free(g->names);
    }
    free(g);
}

/* ------------------------------------------------------------------ */
/* parser: pattern -> tree                                             */
/* ------------------------------------------------------------------ */

typedef enum { N_EMPTY, N_CHAR, N_ANY, N_CLASS, N_ASSERT, N_GROUP, N_CAT, N_ALT, N_REPEAT, N_BACKREF, N_LOOK } NodeKind;

typedef struct Node {
    NodeKind kind;
    int c;             /* CHAR: code point; CLASS: index; ASSERT: op; GROUP: group (-1: none); BACKREF: group */
    int min, max;      /* REPEAT; max -1 = no limit */
    bool lazy, icase, dotall, multiline;
    int look;          /* LOOK kind */
    struct Node* a;
    struct Node* b;
} Node;

typedef struct {
    const char* p;     /* pattern bytes */
    int len, pos;
    int flags;         /* flags in effect at this point of the pattern */
    Prog* prog;
    Node** nodes;      /* every node, freed together */
    int nnodes, capNodes;
    const char* error;
    char errbuf[160];
    int groupCount;
    char** names;
    int capNames;
} Parser;

static Node* node(Parser* P, NodeKind k) {
    if (P->nnodes == P->capNodes) {
        P->capNodes = P->capNodes ? P->capNodes * 2 : 64;
        P->nodes = (Node**)realloc(P->nodes, sizeof(Node*) * (size_t)P->capNodes);
    }
    Node* n = (Node*)calloc(1, sizeof(Node));
    n->kind = k;
    n->icase = (P->flags & F_IGNORECASE) != 0;
    n->dotall = (P->flags & F_DOTALL) != 0;
    n->multiline = (P->flags & F_MULTILINE) != 0;
    P->nodes[P->nnodes++] = n;
    return n;
}

static bool fail(Parser* P, const char* msg) {
    if (!P->error) {
        snprintf(P->errbuf, sizeof P->errbuf, "%s at position %d", msg, P->pos);
        P->error = P->errbuf;
    }
    return false;
}

static bool atEnd(Parser* P) { return P->pos >= P->len; }

/* the code point at pos (and its byte length) */
static int peekCp(Parser* P, int* n) {
    int cp;
    *n = utf8Decode(P->p + P->pos, P->len - P->pos, &cp);
    if (*n <= 0) { *n = 1; cp = (unsigned char)P->p[P->pos]; }
    return cp;
}

static int nextCp(Parser* P) {
    int n;
    int cp = peekCp(P, &n);
    P->pos += n;
    return cp;
}

/* verbose mode: whitespace and # comments between tokens are ignored */
static void skipVerbose(Parser* P) {
    if (!(P->flags & F_VERBOSE)) return;
    while (!atEnd(P)) {
        char c = P->p[P->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            P->pos++;
        } else if (c == '#') {
            while (!atEnd(P) && P->p[P->pos] != '\n') P->pos++;
        } else {
            break;
        }
    }
}

static int addClass(Prog* g) {
    if (g->nclasses == g->capClasses) {
        g->capClasses = g->capClasses ? g->capClasses * 2 : 8;
        g->classes = (CharClass*)realloc(g->classes, sizeof(CharClass) * (size_t)g->capClasses);
    }
    CharClass* c = &g->classes[g->nclasses];
    memset(c, 0, sizeof *c);
    return g->nclasses++;
}

static void addRange(CharClass* c, int lo, int hi) {
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 8;
        c->r = (Range*)realloc(c->r, sizeof(Range) * (size_t)c->cap);
    }
    c->r[c->n].lo = lo;
    c->r[c->n].hi = hi;
    c->n++;
}

/* letters and digits outside ASCII that \w and \b count as word characters */
static bool isWordCp(int cp, bool ascii) {
    if (cp < 128) return (cp >= '0' && cp <= '9') || (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || cp == '_';
    if (ascii) return false;
    if (cp == 0xD7 || cp == 0xF7) return false;
    return (cp >= 0xAA && cp <= 0x2FF) || (cp >= 0x370 && cp <= 0x52F) || (cp >= 0x531 && cp <= 0x587) ||
           (cp >= 0x5D0 && cp <= 0x5EA) || (cp >= 0x620 && cp <= 0x64A) || (cp >= 0x660 && cp <= 0x669) ||
           (cp >= 0x900 && cp <= 0xDFF) || (cp >= 0xE01 && cp <= 0xE3A) || (cp >= 0x1E00 && cp <= 0x1FFF) ||
           (cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0x3400 && cp <= 0x9FFF) || (cp >= 0xAC00 && cp <= 0xD7AF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFF10 && cp <= 0xFF5A);
}

static bool isSpaceCp(int cp) {
    return cp == ' ' || (cp >= '\t' && cp <= '\r') || cp == 0x1C || cp == 0x1D || cp == 0x1E || cp == 0x1F ||
           cp == 0x85 || cp == 0xA0 || cp == 0x2028 || cp == 0x2029 || cp == 0x3000 || (cp >= 0x2000 && cp <= 0x200A);
}

/* \d \w \s and their negations inside or outside a class: added as a category marker range */
enum { CAT_DIGIT = -1, CAT_NDIGIT = -2, CAT_WORD = -3, CAT_NWORD = -4, CAT_SPACE = -5, CAT_NSPACE = -6,
       CAT_WORD_ASCII = -7, CAT_NWORD_ASCII = -8 };

static bool catMatch(int cat, int cp) {
    switch (cat) {
        case CAT_DIGIT: return cp >= '0' && cp <= '9';
        case CAT_NDIGIT: return !(cp >= '0' && cp <= '9');
        case CAT_WORD: return isWordCp(cp, false);
        case CAT_NWORD: return !isWordCp(cp, false);
        case CAT_WORD_ASCII: return isWordCp(cp, true);
        case CAT_NWORD_ASCII: return !isWordCp(cp, true);
        case CAT_SPACE: return isSpaceCp(cp);
        default: return !isSpaceCp(cp);
    }
}

static int escapeCategory(char e, bool ascii) {
    switch (e) {
        case 'd': return CAT_DIGIT;
        case 'D': return CAT_NDIGIT;
        case 'w': return ascii ? CAT_WORD_ASCII : CAT_WORD;
        case 'W': return ascii ? CAT_NWORD_ASCII : CAT_NWORD;
        case 's': return CAT_SPACE;
        case 'S': return CAT_NSPACE;
        default: return 0;
    }
}

static int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* a character escape after '\' (not a category, group reference or assertion): code point or -1 */
static int charEscape(Parser* P, char e, bool inClass) {
    switch (e) {
        case 'n': return '\n';
        case 't': return '\t';
        case 'r': return '\r';
        case 'f': return '\f';
        case 'v': return '\v';
        case 'a': return '\a';
        case 'b': return inClass ? '\b' : -1;
        case '0': {
            int v = 0;
            for (int k = 0; k < 2 && !atEnd(P) && P->p[P->pos] >= '0' && P->p[P->pos] <= '7'; k++) v = v * 8 + (P->p[P->pos++] - '0');
            return v;
        }
        case 'x': case 'u': case 'U': {
            int digits = e == 'x' ? 2 : e == 'u' ? 4 : 8, v = 0;
            for (int k = 0; k < digits; k++) {
                int h = atEnd(P) ? -1 : hexDigit(P->p[P->pos]);
                if (h < 0) { fail(P, "incomplete escape"); return -1; }
                v = v * 16 + h;
                P->pos++;
            }
            return v;
        }
        default:
            if ((e >= 'a' && e <= 'z') || (e >= 'A' && e <= 'Z') || (e >= '0' && e <= '9')) {
                fail(P, "bad escape");
                return -1;
            }
            return (unsigned char)e;
    }
}

static Node* parseAlt(Parser* P);

static Node* parseClass(Parser* P) {
    int idx = addClass(P->prog);
    CharClass* c = &P->prog->classes[idx];
    bool ascii = (P->flags & F_ASCII) != 0;
    if (!atEnd(P) && P->p[P->pos] == '^') {
        c->neg = true;
        P->pos++;
    }
    bool first = true;
    for (;;) {
        if (atEnd(P)) { fail(P, "unterminated character set"); return NULL; }
        if (P->p[P->pos] == ']' && !first) { P->pos++; break; }
        first = false;
        int lo;
        if (P->p[P->pos] == '\\') {
            P->pos++;
            if (atEnd(P)) { fail(P, "bad escape (end of pattern)"); return NULL; }
            char e = P->p[P->pos++];
            int cat = escapeCategory(e, ascii);
            if (cat) {
                c = &P->prog->classes[idx];
                addRange(c, cat, cat);
                continue;
            }
            lo = charEscape(P, e, true);
            if (lo < 0) return NULL;
        } else {
            lo = nextCp(P);
        }
        int hi = lo;
        if (P->pos + 1 < P->len && P->p[P->pos] == '-' && P->p[P->pos + 1] != ']') {
            P->pos++;
            if (P->p[P->pos] == '\\') {
                P->pos++;
                if (atEnd(P)) { fail(P, "bad escape (end of pattern)"); return NULL; }
                char e = P->p[P->pos++];
                if (escapeCategory(e, ascii)) { fail(P, "bad character range"); return NULL; }
                hi = charEscape(P, e, true);
                if (hi < 0) return NULL;
            } else {
                hi = nextCp(P);
            }
            if (hi < lo) { fail(P, "bad character range"); return NULL; }
        }
        c = &P->prog->classes[idx];
        addRange(c, lo, hi);
    }
    Node* n = node(P, N_CLASS);
    n->c = idx;
    return n;
}

static bool isDigitCh(char c) { return c >= '0' && c <= '9'; }

static int groupByName(Parser* P, const char* name, int len) {
    for (int i = 1; i <= P->groupCount; i++)
        if (P->names[i] && (int)strlen(P->names[i]) == len && memcmp(P->names[i], name, (size_t)len) == 0) return i;
    return -1;
}

static void setName(Parser* P, int group, const char* name, int len) {
    if (group >= P->capNames) {
        int cap = P->capNames ? P->capNames * 2 : 16;
        while (cap <= group) cap *= 2;
        P->names = (char**)realloc(P->names, sizeof(char*) * (size_t)cap);
        for (int i = P->capNames; i < cap; i++) P->names[i] = NULL;
        P->capNames = cap;
    }
    if (name) {
        P->names[group] = (char*)malloc((size_t)len + 1);
        memcpy(P->names[group], name, (size_t)len);
        P->names[group][len] = '\0';
    }
}

/* (?aiLmsux) flags letters; returns false on an unknown letter */
static bool flagLetter(char ch, int* flags) {
    switch (ch) {
        case 'i': *flags |= F_IGNORECASE; return true;
        case 'm': *flags |= F_MULTILINE; return true;
        case 's': *flags |= F_DOTALL; return true;
        case 'x': *flags |= F_VERBOSE; return true;
        case 'a': *flags |= F_ASCII; return true;
        case 'u': case 'L': return true;
        default: return false;
    }
}

static Node* parseGroup(Parser* P) {
    /* after '(' */
    int open = P->pos - 1;
    int savedFlags = P->flags;
    Node* n = NULL;
    if (!atEnd(P) && P->p[P->pos] == '?') {
        P->pos++;
        if (atEnd(P)) { fail(P, "unexpected end of pattern"); return NULL; }
        char c = P->p[P->pos];
        if (c == ':') {
            P->pos++;
            n = node(P, N_GROUP);
            n->c = -1;
        } else if (c == 'P' && P->pos + 1 < P->len && P->p[P->pos + 1] == '<') {
            P->pos += 2;
            int start = P->pos;
            while (!atEnd(P) && P->p[P->pos] != '>') P->pos++;
            if (atEnd(P) || P->pos == start) { fail(P, "bad group name"); return NULL; }
            int len = P->pos - start;
            P->pos++;
            if (groupByName(P, P->p + start, len) > 0) { fail(P, "redefinition of group name"); return NULL; }
            n = node(P, N_GROUP);
            n->c = ++P->groupCount;
            setName(P, n->c, P->p + start, len);
        } else if (c == 'P' && P->pos + 1 < P->len && P->p[P->pos + 1] == '=') {
            P->pos += 2;
            int start = P->pos;
            while (!atEnd(P) && P->p[P->pos] != ')') P->pos++;
            if (atEnd(P)) { fail(P, "missing ), unterminated name"); return NULL; }
            int g = groupByName(P, P->p + start, P->pos - start);
            if (g < 0) { fail(P, "unknown group name"); return NULL; }
            P->pos++;
            Node* b = node(P, N_BACKREF);
            b->c = g;
            return b;
        } else if (c == '=' || c == '!') {
            P->pos++;
            n = node(P, N_LOOK);
            n->look = c == '=' ? 0 : 1;
        } else if (c == '<' && P->pos + 1 < P->len && (P->p[P->pos + 1] == '=' || P->p[P->pos + 1] == '!')) {
            n = node(P, N_LOOK);
            n->look = P->p[P->pos + 1] == '=' ? 2 : 3;
            P->pos += 2;
        } else if (c == '#') {
            while (!atEnd(P) && P->p[P->pos] != ')') P->pos++;
            if (atEnd(P)) { fail(P, "missing ), unterminated comment"); return NULL; }
            P->pos++;
            return node(P, N_EMPTY);
        } else {
            /* inline flags: (?ims) for the rest of the enclosing group, (?ims:...) scoped */
            int flags = P->flags;
            while (!atEnd(P) && P->p[P->pos] != ')' && P->p[P->pos] != ':' && P->p[P->pos] != '-') {
                if (!flagLetter(P->p[P->pos], &flags)) { fail(P, "unknown extension"); return NULL; }
                P->pos++;
            }
            if (!atEnd(P) && P->p[P->pos] == '-') {
                P->pos++;
                int off = 0;
                while (!atEnd(P) && P->p[P->pos] != ':' && P->p[P->pos] != ')') {
                    if (!flagLetter(P->p[P->pos], &off)) { fail(P, "unknown flag"); return NULL; }
                    P->pos++;
                }
                flags &= ~off;
            }
            if (atEnd(P)) { fail(P, "missing ), unterminated flags"); return NULL; }
            if (P->p[P->pos] == ')') {
                P->pos++;
                P->flags = flags;   /* stays in effect */
                return node(P, N_EMPTY);
            }
            P->pos++;   /* ':' */
            P->flags = flags;
            n = node(P, N_GROUP);
            n->c = -1;
        }
    } else {
        n = node(P, N_GROUP);
        n->c = ++P->groupCount;
        setName(P, n->c, NULL, 0);
    }
    Node* body = parseAlt(P);
    if (!body) return NULL;
    if (atEnd(P) || P->p[P->pos] != ')') {
        P->pos = open;   /* Python reports where the group starts */
        fail(P, "missing ), unterminated subpattern");
        return NULL;
    }
    P->pos++;
    P->flags = savedFlags;
    n->a = body;
    return n;
}

static Node* parseAtom(Parser* P) {
    skipVerbose(P);
    char c = P->p[P->pos];
    bool ascii = (P->flags & F_ASCII) != 0;
    switch (c) {
        case '(': P->pos++; return parseGroup(P);
        case '[': P->pos++; return parseClass(P);
        case '.': P->pos++; return node(P, N_ANY);
        case '^': {
            P->pos++;
            Node* n = node(P, N_ASSERT);
            n->c = (P->flags & F_MULTILINE) ? I_MBOL : I_BOL;
            return n;
        }
        case '$': {
            P->pos++;
            Node* n = node(P, N_ASSERT);
            n->c = (P->flags & F_MULTILINE) ? I_MEOL : I_EOL;
            return n;
        }
        case '\\': {
            P->pos++;
            if (atEnd(P)) { fail(P, "bad escape (end of pattern)"); return NULL; }
            char e = P->p[P->pos++];
            int cat = escapeCategory(e, ascii);
            if (cat) {
                int idx = addClass(P->prog);
                addRange(&P->prog->classes[idx], cat, cat);
                Node* n = node(P, N_CLASS);
                n->c = idx;
                return n;
            }
            if (e == 'A' || e == 'Z' || e == 'b' || e == 'B') {
                Node* n = node(P, N_ASSERT);
                n->c = e == 'A' ? I_BOT : e == 'Z' ? I_EOT : e == 'b' ? I_WORDB : I_NWORDB;
                return n;
            }
            if (e >= '1' && e <= '9') {
                int g = e - '0';
                if (!atEnd(P) && isDigitCh(P->p[P->pos])) g = g * 10 + (P->p[P->pos++] - '0');
                if (g > P->groupCount) { fail(P, "invalid group reference"); return NULL; }
                Node* n = node(P, N_BACKREF);
                n->c = g;
                return n;
            }
            int cp = charEscape(P, e, false);
            if (cp < 0) return NULL;
            Node* n = node(P, N_CHAR);
            n->c = cp;
            return n;
        }
        case '*': case '+': case '?':
            fail(P, "nothing to repeat");
            return NULL;
        default: {
            Node* n = node(P, N_CHAR);
            n->c = nextCp(P);
            return n;
        }
    }
}

/* {n}, {n,}, {,m}, {n,m}; false (pos unchanged) when it is not a repetition */
static bool parseBraces(Parser* P, int* min, int* max) {
    int i = P->pos + 1;
    int a = -1, b = -1;
    if (i < P->len && isDigitCh(P->p[i])) {
        a = 0;
        while (i < P->len && isDigitCh(P->p[i])) a = a * 10 + (P->p[i++] - '0');
    }
    if (i < P->len && P->p[i] == '}') {
        if (a < 0) return false;
        *min = *max = a;
        P->pos = i + 1;
        return true;
    }
    if (i >= P->len || P->p[i] != ',') return false;
    i++;
    if (i < P->len && isDigitCh(P->p[i])) {
        b = 0;
        while (i < P->len && isDigitCh(P->p[i])) b = b * 10 + (P->p[i++] - '0');
    }
    if (i >= P->len || P->p[i] != '}') return false;
    *min = a < 0 ? 0 : a;
    *max = b;
    P->pos = i + 1;
    return true;
}

static Node* parseRepeat(Parser* P) {
    Node* atom = parseAtom(P);
    if (!atom) return NULL;
    for (;;) {
        skipVerbose(P);
        if (atEnd(P)) break;
        char c = P->p[P->pos];
        int min, max;
        if (c == '*') { min = 0; max = -1; P->pos++; }
        else if (c == '+') { min = 1; max = -1; P->pos++; }
        else if (c == '?') { min = 0; max = 1; P->pos++; }
        else if (c == '{' && parseBraces(P, &min, &max)) {
            if (max >= 0 && max < min) { fail(P, "min repeat greater than max repeat"); return NULL; }
            if (min > 10000 || max > 10000) { fail(P, "repetition count too large"); return NULL; }
        } else break;
        if (atom->kind == N_ASSERT || atom->kind == N_LOOK || atom->kind == N_EMPTY) {
            fail(P, "nothing to repeat");
            return NULL;
        }
        if (atom->kind == N_REPEAT && atom->a && P->pos > 0) {
            /* a**: Python calls it a multiple repeat */
        }
        Node* r = node(P, N_REPEAT);
        r->min = min;
        r->max = max;
        r->a = atom;
        if (!atEnd(P) && P->p[P->pos] == '?') {
            r->lazy = true;
            P->pos++;
        }
        atom = r;
    }
    return atom;
}

static Node* parseCat(Parser* P) {
    Node* result = node(P, N_EMPTY);
    for (;;) {
        skipVerbose(P);
        if (atEnd(P) || P->p[P->pos] == '|' || P->p[P->pos] == ')') break;
        Node* r = parseRepeat(P);
        if (!r) return NULL;
        if (result->kind == N_EMPTY) {
            result = r;
        } else {
            Node* cat = node(P, N_CAT);
            cat->a = result;
            cat->b = r;
            result = cat;
        }
    }
    return result;
}

static Node* parseAlt(Parser* P) {
    Node* left = parseCat(P);
    if (!left) return NULL;
    while (!atEnd(P) && P->p[P->pos] == '|') {
        P->pos++;
        Node* right = parseCat(P);
        if (!right) return NULL;
        Node* alt = node(P, N_ALT);
        alt->a = left;
        alt->b = right;
        left = alt;
    }
    return left;
}

/* ------------------------------------------------------------------ */
/* compiler: tree -> instructions                                      */
/* ------------------------------------------------------------------ */

#define MAX_INSTS 200000

static int emit(Parser* P, OpKind op, int x, int y) {
    Prog* g = P->prog;
    if (g->n >= MAX_INSTS) {
        fail(P, "pattern too large");
        return 0;
    }
    if (g->n == g->cap) {
        g->cap = g->cap ? g->cap * 2 : 64;
        g->code = (Inst*)realloc(g->code, sizeof(Inst) * (size_t)g->cap);
    }
    Inst* in = &g->code[g->n];
    memset(in, 0, sizeof *in);
    in->op = (unsigned char)op;
    in->x = x;
    in->y = y;
    return g->n++;
}

static bool nullable(Node* n) {
    switch (n->kind) {
        case N_CHAR: case N_ANY: case N_CLASS: return false;
        case N_CAT: return nullable(n->a) && nullable(n->b);
        case N_ALT: return nullable(n->a) || nullable(n->b);
        case N_GROUP: return nullable(n->a);
        case N_REPEAT: return n->min == 0 || nullable(n->a);
        default: return true;
    }
}

/* width in code points, or -1 if it varies (lookbehind needs a fixed one) */
static int fixedWidth(Node* n) {
    switch (n->kind) {
        case N_CHAR: case N_ANY: case N_CLASS: return 1;
        case N_EMPTY: case N_ASSERT: case N_LOOK: return 0;
        case N_GROUP: return fixedWidth(n->a);
        case N_CAT: {
            int a = fixedWidth(n->a), b = fixedWidth(n->b);
            return a < 0 || b < 0 ? -1 : a + b;
        }
        case N_ALT: {
            int a = fixedWidth(n->a), b = fixedWidth(n->b);
            return a == b ? a : -1;
        }
        case N_REPEAT: {
            int a = fixedWidth(n->a);
            return n->max == n->min && a >= 0 ? a * n->min : -1;
        }
        default: return -1;
    }
}

static void gen(Parser* P, Node* n);

static void genRepeatCopies(Parser* P, Node* n) {
    for (int i = 0; i < n->min && !P->error; i++) gen(P, n->a);
    if (n->max < 0) {
        bool canBeEmpty = nullable(n->a);
        int loop = emit(P, I_SPLIT, 0, 0);
        int body = P->prog->n;
        int mark = -1;
        if (canBeEmpty) {
            mark = P->prog->nprogress++;
            emit(P, I_MARK, mark, 0);
        }
        gen(P, n->a);
        if (canBeEmpty) emit(P, I_PROGRESS, mark, 0);
        emit(P, I_JMP, loop, 0);
        int after = P->prog->n;
        if (P->error) return;
        P->prog->code[loop].x = n->lazy ? after : body;
        P->prog->code[loop].y = n->lazy ? body : after;
        return;
    }
    int optional = n->max - n->min;
    int* splits = (int*)malloc(sizeof(int) * (size_t)(optional > 0 ? optional : 1));
    for (int i = 0; i < optional && !P->error; i++) {
        splits[i] = emit(P, I_SPLIT, 0, 0);
        gen(P, n->a);
    }
    int after = P->prog->n;
    if (!P->error) {
        for (int i = 0; i < optional; i++) {
            int body = splits[i] + 1;
            P->prog->code[splits[i]].x = n->lazy ? after : body;
            P->prog->code[splits[i]].y = n->lazy ? body : after;
        }
    }
    free(splits);
}

static void gen(Parser* P, Node* n) {
    if (P->error) return;
    switch (n->kind) {
        case N_EMPTY: break;
        case N_CHAR: {
            int i = emit(P, I_CHAR, n->c, 0);
            if (!P->error) P->prog->code[i].icase = n->icase;
            break;
        }
        case N_ANY: emit(P, n->dotall ? I_ANYNL : I_ANY, 0, 0); break;
        case N_CLASS: {
            int i = emit(P, I_CLASS, n->c, 0);
            if (!P->error) P->prog->code[i].icase = n->icase;
            break;
        }
        case N_ASSERT: emit(P, (OpKind)n->c, 0, 0); break;
        case N_GROUP:
            if (n->c >= 0) emit(P, I_SAVE, 2 * n->c, 0);
            gen(P, n->a);
            if (n->c >= 0) emit(P, I_SAVE, 2 * n->c + 1, 0);
            break;
        case N_CAT:
            gen(P, n->a);
            gen(P, n->b);
            break;
        case N_ALT: {
            int split = emit(P, I_SPLIT, 0, 0);
            int first = P->prog->n;
            gen(P, n->a);
            int jmp = emit(P, I_JMP, 0, 0);
            int second = P->prog->n;
            gen(P, n->b);
            if (P->error) return;
            P->prog->code[split].x = first;
            P->prog->code[split].y = second;
            P->prog->code[jmp].x = P->prog->n;
            break;
        }
        case N_REPEAT: genRepeatCopies(P, n); break;
        case N_BACKREF: {
            int i = emit(P, I_BACKREF, n->c, 0);
            if (!P->error) P->prog->code[i].icase = n->icase;
            break;
        }
        case N_LOOK: {
            int width = 0;
            if (n->look >= 2) {
                width = fixedWidth(n->a);
                if (width < 0) {
                    fail(P, "look-behind requires fixed-width pattern");
                    return;
                }
            }
            int look = emit(P, I_LOOK, width, 0);
            int jmp = emit(P, I_JMP, 0, 0);
            gen(P, n->a);
            emit(P, I_MATCH, 0, 0);
            if (P->error) return;
            P->prog->code[look].kind = (unsigned char)n->look;
            P->prog->code[jmp].x = P->prog->n;
            break;
        }
    }
}

/* NULL with *error set on a bad pattern */
static Prog* compilePattern(const char* pat, int len, int flags, const char** error, char* errbuf, size_t errSize) {
    Parser P;
    memset(&P, 0, sizeof P);
    P.p = pat;
    P.len = len;
    P.flags = flags;
    P.prog = (Prog*)calloc(1, sizeof(Prog));
    setName(&P, 0, NULL, 0);
    /* global flags at the very start, (?i)... */
    Node* root = parseAlt(&P);
    if (root && !atEnd(&P)) fail(&P, P.p[P.pos] == ')' ? "unbalanced parenthesis" : "unexpected character");
    if (!P.error) {
        P.prog->flags = P.flags | flags;
        P.prog->ngroups = P.groupCount;
        emit(&P, I_SAVE, 0, 0);
        gen(&P, root);
        emit(&P, I_SAVE, 1, 0);
        emit(&P, I_MATCH, 0, 0);
    }
    for (int i = 0; i < P.nnodes; i++) free(P.nodes[i]);
    free(P.nodes);
    setName(&P, P.groupCount, NULL, 0);   /* names has an entry for every group */
    P.prog->names = P.names;
    if (P.error) {
        P.prog->ngroups = P.groupCount;
        snprintf(errbuf, errSize, "%s", P.error);
        *error = errbuf;
        freeProg(P.prog);
        return NULL;
    }
    return P.prog;
}

/* ------------------------------------------------------------------ */
/* matcher                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    int kind;   /* 0: try pc at pos, 1: restore capture, 2: restore progress */
    int a, b;
} BT;

typedef struct {
    const Prog* g;
    const char* s;
    int len;
    int* caps;       /* 2 * (ngroups + 1) byte offsets, -1: unset */
    int* progress;
    BT* st;
    int top, cap;
} Matcher;

static void btPush(Matcher* m, int kind, int a, int b) {
    if (m->top == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 256;
        m->st = (BT*)realloc(m->st, sizeof(BT) * (size_t)m->cap);
    }
    m->st[m->top].kind = kind;
    m->st[m->top].a = a;
    m->st[m->top].b = b;
    m->top++;
}

static int cpAt(const Matcher* m, int pos, int* n) {
    int cp;
    *n = utf8Decode(m->s + pos, m->len - pos, &cp);
    if (*n <= 0) { *n = 1; cp = (unsigned char)m->s[pos]; }
    return cp;
}

/* code point before pos, or -1 at the start */
static int cpBefore(const Matcher* m, int pos) {
    if (pos <= 0) return -1;
    int p = pos - 1;
    while (p > 0 && ((unsigned char)m->s[p] & 0xC0) == 0x80) p--;
    int n;
    return cpAt(m, p, &n);
}

static bool sameFolded(int a, int b) {
    return a == b || unicode_lower(a) == unicode_lower(b) || unicode_upper(a) == unicode_upper(b);
}

static bool classMatch(const CharClass* c, int cp, bool icase) {
    bool in = false;
    for (int i = 0; i < c->n && !in; i++) {
        const Range* r = &c->r[i];
        if (r->lo < 0) in = catMatch(r->lo, cp);
        else if (cp >= r->lo && cp <= r->hi) in = true;
        else if (icase) {
            int l = unicode_lower(cp), u = unicode_upper(cp);
            in = (l >= r->lo && l <= r->hi) || (u >= r->lo && u <= r->hi);
        }
    }
    return in != c->neg;
}

static bool isWordAt(const Matcher* m, int cp) { return cp >= 0 && isWordCp(cp, (m->g->flags & F_ASCII) != 0); }

static int runAt(Matcher* m, int pc, int pos, int mustEnd, bool rejectEmpty);

/* lookaround at pos: true when the assertion holds */
static bool lookaround(Matcher* m, const Inst* in, int pc, int pos) {
    int ncaps = 2 * (m->g->ngroups + 1);
    int* saved = (int*)malloc(sizeof(int) * (size_t)ncaps);
    memcpy(saved, m->caps, sizeof(int) * (size_t)ncaps);
    bool behind = in->kind >= 2, negative = in->kind == 1 || in->kind == 3;
    int start = pos, end = -1;
    bool ok = true;
    if (behind) {
        for (int k = 0; k < in->x && ok; k++) {
            if (start <= 0) ok = false;
            else {
                start--;
                while (start > 0 && ((unsigned char)m->s[start] & 0xC0) == 0x80) start--;
            }
        }
        end = pos;
    }
    bool found = ok && runAt(m, pc + 2, start, end, false) >= 0;
    if (negative || !found) {
        memcpy(m->caps, saved, sizeof(int) * (size_t)ncaps);
    } else {
        /* keep captures made inside a positive lookaround, undoable on backtracking */
        for (int i = 0; i < ncaps; i++)
            if (m->caps[i] != saved[i]) btPush(m, 1, i, saved[i]);
    }
    free(saved);
    return negative ? !found : found;
}

/* runs from pc at pos; returns the end of the match, or -1. mustEnd >= 0: the match must end
   exactly there; rejectEmpty: an empty match does not count (backtracking goes on for another).
   On success the captures hold the match; on failure they are as before. */
static int runAt(Matcher* m, int pc, int pos, int mustEnd, bool rejectEmpty) {
    int base = m->top;
    int startPos = pos;
    btPush(m, 0, pc, pos);
    const Inst* code = m->g->code;
    while (m->top > base) {
        BT e = m->st[--m->top];
        if (e.kind == 1) { m->caps[e.a] = e.b; continue; }
        if (e.kind == 2) { m->progress[e.a] = e.b; continue; }
        pc = e.a;
        pos = e.b;
        for (;;) {
            const Inst* in = &code[pc];
            bool ok = true;
            switch ((OpKind)in->op) {
                case I_CHAR: {
                    if (pos >= m->len) { ok = false; break; }
                    int n, cp = cpAt(m, pos, &n);
                    if (cp == in->x || (in->icase && sameFolded(cp, in->x))) { pos += n; pc++; }
                    else ok = false;
                    break;
                }
                case I_ANY: case I_ANYNL: {
                    if (pos >= m->len) { ok = false; break; }
                    int n, cp = cpAt(m, pos, &n);
                    if (cp == '\n' && in->op == I_ANY) { ok = false; break; }
                    pos += n;
                    pc++;
                    break;
                }
                case I_CLASS: {
                    if (pos >= m->len) { ok = false; break; }
                    int n, cp = cpAt(m, pos, &n);
                    if (classMatch(&m->g->classes[in->x], cp, in->icase)) { pos += n; pc++; }
                    else ok = false;
                    break;
                }
                case I_SPLIT:
                    btPush(m, 0, in->y, pos);
                    pc = in->x;
                    break;
                case I_JMP: pc = in->x; break;
                case I_SAVE:
                    btPush(m, 1, in->x, m->caps[in->x]);
                    m->caps[in->x] = pos;
                    pc++;
                    break;
                case I_MARK:
                    btPush(m, 2, in->x, m->progress[in->x]);
                    m->progress[in->x] = pos;
                    pc++;
                    break;
                case I_PROGRESS:
                    if (m->progress[in->x] == pos) ok = false;   /* an empty iteration: stop looping */
                    else pc++;
                    break;
                case I_MATCH:
                    if ((mustEnd >= 0 && pos != mustEnd) || (rejectEmpty && pos == startPos)) { ok = false; break; }
                    m->top = base;   /* the remaining alternatives (and their restores) are dropped */
                    return pos;
                case I_BOL: if (pos != 0) ok = false; else pc++; break;
                case I_MBOL: if (pos != 0 && m->s[pos - 1] != '\n') ok = false; else pc++; break;
                case I_EOL:
                    if (pos == m->len || (pos == m->len - 1 && m->s[pos] == '\n')) pc++;
                    else ok = false;
                    break;
                case I_MEOL: if (pos == m->len || m->s[pos] == '\n') pc++; else ok = false; break;
                case I_BOT: if (pos != 0) ok = false; else pc++; break;
                case I_EOT: if (pos != m->len) ok = false; else pc++; break;
                case I_WORDB: case I_NWORDB: {
                    int n, after = pos < m->len ? cpAt(m, pos, &n) : -1;
                    bool b = isWordAt(m, cpBefore(m, pos)) != isWordAt(m, after);
                    if (b == (in->op == I_WORDB)) pc++;
                    else ok = false;
                    break;
                }
                case I_BACKREF: {
                    int s0 = m->caps[2 * in->x], s1 = m->caps[2 * in->x + 1];
                    if (s0 < 0 || s1 < 0) { ok = false; break; }   /* unset group: no match */
                    int len = s1 - s0;
                    if (!in->icase) {
                        if (pos + len > m->len || memcmp(m->s + s0, m->s + pos, (size_t)len) != 0) { ok = false; break; }
                        pos += len;
                    } else {
                        int a = s0, b = pos;
                        while (a < s1 && ok) {
                            if (b >= m->len) { ok = false; break; }
                            int na, nb, ca = cpAt(m, a, &na), cb = cpAt(m, b, &nb);
                            if (!sameFolded(ca, cb)) ok = false;
                            a += na;
                            b += nb;
                        }
                        if (!ok) break;
                        pos = b;
                    }
                    pc++;
                    break;
                }
                case I_LOOK:
                    if (lookaround(m, in, pc, pos)) pc++;
                    else ok = false;
                    break;
            }
            if (!ok) break;
        }
    }
    return -1;
}

static void initMatcher(Matcher* m, const Prog* g, const char* s, int len) {
    memset(m, 0, sizeof *m);
    m->g = g;
    m->s = s;
    m->len = len;
    int ncaps = 2 * (g->ngroups + 1);
    m->caps = (int*)malloc(sizeof(int) * (size_t)ncaps);
    m->progress = (int*)malloc(sizeof(int) * (size_t)(g->nprogress > 0 ? g->nprogress : 1));
}

static void freeMatcher(Matcher* m) {
    free(m->caps);
    free(m->progress);
    free(m->st);
}

/* tries starting positions from `from` to endpos (code point boundaries); anchored: only from.
   An empty match at notEmptyAt is not accepted (after an empty match there, as in Python). */
static bool findMatch(Matcher* m, int from, int endpos, bool anchored, bool full, int notEmptyAt) {
    int ncaps = 2 * (m->g->ngroups + 1);
    int savedLen = m->len;
    m->len = endpos;
    bool found = false;
    for (int start = from; start <= m->len;) {
        for (int i = 0; i < ncaps; i++) m->caps[i] = -1;
        for (int i = 0; i < m->g->nprogress; i++) m->progress[i] = -1;
        if (runAt(m, 0, start, full ? m->len : -1, start == notEmptyAt) >= 0) {
            found = true;
            break;
        }
        if (anchored || start >= m->len) break;
        int n;
        cpAt(m, start, &n);
        start += n;
    }
    m->len = savedLen;
    return found;
}

/* ------------------------------------------------------------------ */
/* Pattern and Match objects                                           */
/* ------------------------------------------------------------------ */

static ObjClass* patternClass;
static ObjClass* matchClass;
static ObjClass* reError;

typedef struct {
    int ngroups;
    int* caps;     /* byte offsets */
} MatchData;

static void freeMatchData(void* p) {
    MatchData* d = (MatchData*)p;
    if (d) free(d->caps);
    free(d);
}

static Value field(Value inst, const char* name) {
    Value v = NIL_VAL;
    tableGetStr(&AS_INSTANCE(inst)->fields, cstr(name), &v);
    return v;
}

static void setField(ObjInstance* in, const char* name, Value v) {
    vm_pushRoot(v);
    tableSetStr(&in->fields, cstr(name), v);
    vm_popRoot();
}

static bool getProg(Value self, Prog** out) {
    if (!IS_INSTANCE(self) || AS_INSTANCE(self)->klass != patternClass || !AS_INSTANCE(self)->foreign)
        return vm_raise(vm.typeError, "expected a compiled pattern");
    *out = (Prog*)AS_INSTANCE(self)->foreign;
    return true;
}

static bool getMatch(Value self, MatchData** out) {
    if (!IS_INSTANCE(self) || AS_INSTANCE(self)->klass != matchClass || !AS_INSTANCE(self)->foreign)
        return vm_raise(vm.typeError, "expected a match object");
    *out = (MatchData*)AS_INSTANCE(self)->foreign;
    return true;
}

/* byte offset -> code point index in s */
static int64_t cpIndex(ObjString* s, int byteOff) {
    if (byteOff < 0) return -1;
    if (s->cpLength == s->length) return byteOff;
    return utf8Count(s->chars, byteOff);
}

static int byteOffset(ObjString* s, int64_t cp) {
    if (cp <= 0) return 0;
    if (cp >= s->cpLength) return s->length;
    if (s->cpLength == s->length) return (int)cp;
    return utf8Offset(s, cp);
}

static Value makeMatch(Value pattern, ObjString* subject, Matcher* m, int64_t pos, int64_t endpos) {
    MatchData* d = (MatchData*)malloc(sizeof(MatchData));
    int ncaps = 2 * (m->g->ngroups + 1);
    d->ngroups = m->g->ngroups;
    d->caps = (int*)malloc(sizeof(int) * (size_t)ncaps);
    memcpy(d->caps, m->caps, sizeof(int) * (size_t)ncaps);
    ObjInstance* in = newInstance(matchClass);
    in->foreign = d;
    in->foreignFree = freeMatchData;
    vm_pushRoot(OBJ_VAL(in));
    setField(in, "string", OBJ_VAL(subject));
    setField(in, "re", pattern);
    setField(in, "pos", INT_VAL(pos));
    setField(in, "endpos", INT_VAL(endpos));
    int last = -1;
    for (int g = 1; g <= d->ngroups; g++)
        if (d->caps[2 * g + 1] >= 0 && (last < 0 || d->caps[2 * g + 1] >= d->caps[2 * last + 1])) last = g;
    setField(in, "lastindex", last > 0 ? INT_VAL(last) : NIL_VAL);
    const Prog* g = m->g;
    setField(in, "lastgroup", last > 0 && g->names[last] ? OBJ_VAL(cstr(g->names[last])) : NIL_VAL);
    vm_popRoot();
    return OBJ_VAL(in);
}

/* group number from an int or a name */
static bool groupIndex(Value self, MatchData* d, Value g, int* out) {
    if (IS_INT(g)) {
        if (AS_INT(g) < 0 || AS_INT(g) > d->ngroups) return vm_raise(vm.indexError, "no such group");
        *out = (int)AS_INT(g);
        return true;
    }
    if (IS_STRING(g)) {
        Prog* p;
        if (!getProg(field(self, "re"), &p)) return false;
        for (int i = 1; i <= p->ngroups; i++)
            if (p->names[i] && strcmp(p->names[i], AS_CSTRING(g)) == 0) { *out = i; return true; }
    }
    return vm_raise(vm.indexError, "no such group");
}

static Value groupValue(Value self, MatchData* d, int g, Value dflt) {
    int s0 = d->caps[2 * g], s1 = d->caps[2 * g + 1];
    if (s0 < 0 || s1 < 0) return dflt;
    ObjString* s = AS_STRING(field(self, "string"));
    return OBJ_VAL(copyString(s->chars + s0, s1 - s0));
}

NATIVE(m_group) {
    MatchData* d;
    if (!getMatch(args[0], &d)) return false;
    if (argc <= 2) {
        int g = 0;
        if (argc == 2 && !groupIndex(args[0], d, args[1], &g)) return false;
        RETURN(groupValue(args[0], d, g, NIL_VAL));
    }
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (int i = 1; i < argc; i++) {
        int g;
        if (!groupIndex(args[0], d, args[i], &g)) { vm_popRoot(); return false; }
        listAppend(l, groupValue(args[0], d, g, NIL_VAL));
    }
    ObjTuple* t = newTuple(l->items.count, l->items.values);
    vm_popRoot();
    RETURN(OBJ_VAL(t));
}

NATIVE(m_getitem) {
    UNUSED;
    MatchData* d;
    int g;
    if (!getMatch(args[0], &d) || !groupIndex(args[0], d, args[1], &g)) return false;
    RETURN(groupValue(args[0], d, g, NIL_VAL));
}

NATIVE(m_groups) {
    MatchData* d;
    if (!getMatch(args[0], &d)) return false;
    Value dflt = argc > 1 ? args[1] : NIL_VAL;
    getKwarg("default", &dflt);
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (int g = 1; g <= d->ngroups; g++) listAppend(l, groupValue(args[0], d, g, dflt));
    ObjTuple* t = newTuple(l->items.count, l->items.values);
    vm_popRoot();
    RETURN(OBJ_VAL(t));
}

NATIVE(m_groupdict) {
    MatchData* d;
    Prog* p;
    if (!getMatch(args[0], &d) || !getProg(field(args[0], "re"), &p)) return false;
    Value dflt = argc > 1 ? args[1] : NIL_VAL;
    getKwarg("default", &dflt);
    ObjDict* r = newDict();
    vm_pushRoot(OBJ_VAL(r));
    for (int g = 1; g <= d->ngroups; g++) {
        if (!p->names[g]) continue;
        Value k = OBJ_VAL(cstr(p->names[g]));
        vm_pushRoot(k);
        Value v = groupValue(args[0], d, g, dflt);
        vm_pushRoot(v);
        tableSet(&r->table, k, v);
        vm_popRoot();
        vm_popRoot();
    }
    vm_popRoot();
    RETURN(OBJ_VAL(r));
}

static bool spanOf(int argc, Value* args, int which, Value* result) {
    MatchData* d;
    int g = 0;
    if (!getMatch(args[0], &d)) return false;
    if (argc > 1 && !groupIndex(args[0], d, args[1], &g)) return false;
    ObjString* s = AS_STRING(field(args[0], "string"));
    int64_t a = cpIndex(s, d->caps[2 * g]), b = cpIndex(s, d->caps[2 * g + 1]);
    if (which == 0) RETURN(INT_VAL(a));
    if (which == 1) RETURN(INT_VAL(b));
    Value items[2] = {INT_VAL(a), INT_VAL(b)};
    RETURN(OBJ_VAL(newTuple(2, items)));
}

NATIVE(m_start) { return spanOf(argc, args, 0, result); }
NATIVE(m_end) { return spanOf(argc, args, 1, result); }
NATIVE(m_span) { return spanOf(argc, args, 2, result); }

NATIVE(m_repr) {
    UNUSED;
    MatchData* d;
    if (!getMatch(args[0], &d)) return false;
    ObjString* s = AS_STRING(field(args[0], "string"));
    Value whole = groupValue(args[0], d, 0, NIL_VAL);
    ObjString* r = vm_repr(whole);
    if (!r) return false;
    char buf[160];
    snprintf(buf, sizeof buf, "<re.Match object; span=(%lld, %lld), match=", (long long)cpIndex(s, d->caps[0]),
             (long long)cpIndex(s, d->caps[1]));
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, buf);
    sb_append(&sb, r->chars, r->length);
    sb_putc(&sb, '>');
    ObjString* out = copyString(sb.data, sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(out));
}

NATIVE(m_bool) { UNUSED; RETURN(BOOL_VAL(true)); }

/* ---- matching entry points ---- */

/* pattern argument of the module functions: a string (compiled and cached) or a Pattern */
static Value moduleCache = {VAL_NIL, {0}};

static bool compileValue(Value pattern, int flags, Value* out);

static bool argSubject(Value v, ObjString** out) {
    if (!IS_STRING(v)) return vm_raise(vm.typeError, "expected string, got %s", valueTypeName(v));
    *out = AS_STRING(v);
    return true;
}

/* pos/endpos arguments (code points) as byte offsets */
static void posArgs(int argc, Value* args, int first, ObjString* s, int64_t* pos, int64_t* endpos) {
    *pos = 0;
    *endpos = s->cpLength;
    Value v;
    if (argc > first && IS_INT(args[first])) *pos = AS_INT(args[first]);
    else if (getKwarg("pos", &v) && IS_INT(v)) *pos = AS_INT(v);
    if (argc > first + 1 && IS_INT(args[first + 1])) *endpos = AS_INT(args[first + 1]);
    else if (getKwarg("endpos", &v) && IS_INT(v)) *endpos = AS_INT(v);
    if (*pos < 0) *pos = 0;
    if (*endpos > s->cpLength) *endpos = s->cpLength;
    if (*endpos < *pos) *endpos = *pos;
}

/* mode: 0 match, 1 search, 2 fullmatch */
static bool doMatch(Value pattern, ObjString* s, int64_t pos, int64_t endpos, int mode, Value* result) {
    Prog* p;
    if (!getProg(pattern, &p)) return false;
    Matcher m;
    initMatcher(&m, p, s->chars, s->length);
    bool found = findMatch(&m, byteOffset(s, pos), byteOffset(s, endpos), mode != 1, mode == 2, -1);
    *result = found ? makeMatch(pattern, s, &m, pos, endpos) : NIL_VAL;
    freeMatcher(&m);
    return true;
}

static bool patternMethod(int argc, Value* args, Value* result, int mode) {
    ObjString* s;
    if (!argSubject(args[1], &s)) return false;
    int64_t pos, endpos;
    posArgs(argc, args, 2, s, &pos, &endpos);
    return doMatch(args[0], s, pos, endpos, mode, result);
}

NATIVE(p_match) { return patternMethod(argc, args, result, 0); }
NATIVE(p_search) { return patternMethod(argc, args, result, 1); }
NATIVE(p_fullmatch) { return patternMethod(argc, args, result, 2); }

/* calls fn(matcher) for every non-overlapping match, Python's rules for empty matches */
typedef bool (*EachFn)(Matcher* m, void* ctx);

static bool eachMatch(Prog* p, ObjString* s, int64_t limit, EachFn fn, void* ctx) {
    Matcher m;
    initMatcher(&m, p, s->chars, s->length);
    int pos = 0, notEmptyAt = -1;
    int64_t count = 0;
    bool ok = true;
    while (pos <= s->length && (limit <= 0 || count < limit)) {
        if (!findMatch(&m, pos, s->length, false, false, notEmptyAt)) break;
        int start = m.caps[0], end = m.caps[1];
        count++;
        if (!fn(&m, ctx)) { ok = false; break; }
        /* after an empty match the next one must not be empty at the same place; after a
           non-empty one an empty match may follow right away */
        notEmptyAt = end == start ? end : -1;
        pos = end;
    }
    freeMatcher(&m);
    return ok;
}

typedef struct {
    Value pattern;
    ObjString* s;
    ObjList* out;
    int mode;   /* 0 findall, 1 finditer */
} CollectCtx;

static bool collectOne(Matcher* m, void* vctx) {
    CollectCtx* c = (CollectCtx*)vctx;
    if (c->mode == 1) {
        Value mv = makeMatch(c->pattern, c->s, m, 0, c->s->cpLength);
        listAppend(c->out, mv);
        return true;
    }
    int ng = m->g->ngroups;
    if (ng == 0) {
        listAppend(c->out, OBJ_VAL(copyString(c->s->chars + m->caps[0], m->caps[1] - m->caps[0])));
        return true;
    }
    ObjList* items = newList();
    vm_pushRoot(OBJ_VAL(items));
    for (int g = 1; g <= ng; g++) {
        int a = m->caps[2 * g], b = m->caps[2 * g + 1];
        listAppend(items, OBJ_VAL(a < 0 || b < 0 ? copyString("", 0) : copyString(c->s->chars + a, b - a)));
    }
    Value v = ng == 1 ? items->items.values[0] : OBJ_VAL(newTuple(items->items.count, items->items.values));
    listAppend(c->out, v);
    vm_popRoot();
    return true;
}

static bool collect(Value pattern, ObjString* s, int mode, Value* result) {
    Prog* p;
    if (!getProg(pattern, &p)) return false;
    ObjList* out = newList();
    vm_pushRoot(OBJ_VAL(out));
    CollectCtx c = {pattern, s, out, mode};
    bool ok = eachMatch(p, s, 0, collectOne, &c);
    vm_popRoot();
    if (!ok) return false;
    RETURN(OBJ_VAL(out));
}

NATIVE(p_findall) {
    UNUSED;
    ObjString* s;
    if (!argSubject(args[1], &s)) return false;
    return collect(args[0], s, 0, result);
}

NATIVE(p_finditer) {
    UNUSED;
    ObjString* s;
    if (!argSubject(args[1], &s)) return false;
    return collect(args[0], s, 1, result);
}

/* replacement template: \1, \g<1>, \g<name>, \n ... */
static bool expandTemplate(Prog* p, ObjString* tmpl, ObjString* s, const int* caps, StrBuf* out) {
    const char* t = tmpl->chars;
    int n = tmpl->length;
    for (int i = 0; i < n; i++) {
        char c = t[i];
        if (c != '\\' || i + 1 >= n) { sb_putc(out, c); continue; }
        char e = t[++i];
        int g = -1;
        if (e >= '0' && e <= '9') {
            g = e - '0';
            if (i + 1 < n && t[i + 1] >= '0' && t[i + 1] <= '9' && g * 10 + (t[i + 1] - '0') <= p->ngroups) g = g * 10 + (t[++i] - '0');
        } else if (e == 'g' && i + 1 < n && t[i + 1] == '<') {
            int start = i + 2, end = start;
            while (end < n && t[end] != '>') end++;
            if (end >= n) return vm_raise(reError, "missing >, unterminated name");
            int len = end - start;
            bool numeric = len > 0;
            for (int k = start; k < end; k++)
                if (t[k] < '0' || t[k] > '9') numeric = false;
            if (numeric) {
                g = 0;
                for (int k = start; k < end; k++) g = g * 10 + (t[k] - '0');
            } else {
                for (int k = 1; k <= p->ngroups; k++)
                    if (p->names[k] && (int)strlen(p->names[k]) == len && memcmp(p->names[k], t + start, (size_t)len) == 0) g = k;
                if (g < 0) return vm_raise(vm.indexError, "unknown group name '%.*s'", len, t + start);
            }
            i = end;
        } else {
            switch (e) {
                case 'n': sb_putc(out, '\n'); break;
                case 't': sb_putc(out, '\t'); break;
                case 'r': sb_putc(out, '\r'); break;
                case '\\': sb_putc(out, '\\'); break;
                default: sb_putc(out, '\\'); sb_putc(out, e); break;
            }
            continue;
        }
        if (g > p->ngroups) return vm_raise(reError, "invalid group reference %d", g);
        int a = caps[2 * g], b = caps[2 * g + 1];
        if (a >= 0 && b >= 0) sb_append(out, s->chars + a, b - a);
    }
    return true;
}

typedef struct {
    Value pattern;
    Value repl;
    ObjString* s;
    StrBuf out;
    int last;        /* byte offset copied up to */
    int64_t count;
} SubCtx;

static bool subOne(Matcher* m, void* vctx) {
    SubCtx* c = (SubCtx*)vctx;
    sb_append(&c->out, c->s->chars + c->last, m->caps[0] - c->last);
    if (IS_STRING(c->repl)) {
        if (!expandTemplate((Prog*)m->g, AS_STRING(c->repl), c->s, m->caps, &c->out)) return false;
    } else {
        Value mv = makeMatch(c->pattern, c->s, m, 0, c->s->cpLength), r;
        vm_pushRoot(mv);
        bool ok = vm_call(c->repl, 1, &mv, &r);
        vm_popRoot();
        if (!ok) return false;
        ObjString* rs = vm_toString(r);
        if (!rs) return false;
        sb_append(&c->out, rs->chars, rs->length);
    }
    c->last = m->caps[1];
    c->count++;
    return true;
}

static bool doSub(Value pattern, Value repl, ObjString* s, int64_t count, bool withCount, Value* result) {
    Prog* p;
    if (!getProg(pattern, &p)) return false;
    SubCtx c;
    c.pattern = pattern;
    c.repl = repl;
    c.s = s;
    sb_init(&c.out);
    c.last = 0;
    c.count = 0;
    if (!eachMatch(p, s, count, subOne, &c)) {
        sb_free(&c.out);
        return false;
    }
    sb_append(&c.out, s->chars + c.last, s->length - c.last);
    ObjString* r = copyString(c.out.data ? c.out.data : "", c.out.length);
    sb_free(&c.out);
    if (!withCount) RETURN(OBJ_VAL(r));
    vm_pushRoot(OBJ_VAL(r));
    Value items[2] = {OBJ_VAL(r), INT_VAL(c.count)};
    ObjTuple* t = newTuple(2, items);
    vm_popRoot();
    RETURN(OBJ_VAL(t));
}

static int64_t countArg(int argc, Value* args, int idx) {
    Value v;
    if (argc > idx && IS_INT(args[idx])) return AS_INT(args[idx]);
    if (getKwarg("count", &v) && IS_INT(v)) return AS_INT(v);
    return 0;
}

NATIVE(p_sub) {
    ObjString* s;
    if (!argSubject(args[2], &s)) return false;
    return doSub(args[0], args[1], s, countArg(argc, args, 3), false, result);
}

NATIVE(p_subn) {
    ObjString* s;
    if (!argSubject(args[2], &s)) return false;
    return doSub(args[0], args[1], s, countArg(argc, args, 3), true, result);
}

typedef struct {
    ObjString* s;
    ObjList* out;
    int last;
} SplitCtx;

static bool splitOne(Matcher* m, void* vctx) {
    SplitCtx* c = (SplitCtx*)vctx;
    listAppend(c->out, OBJ_VAL(copyString(c->s->chars + c->last, m->caps[0] - c->last)));
    for (int g = 1; g <= m->g->ngroups; g++) {
        int a = m->caps[2 * g], b = m->caps[2 * g + 1];
        listAppend(c->out, a < 0 || b < 0 ? NIL_VAL : OBJ_VAL(copyString(c->s->chars + a, b - a)));
    }
    c->last = m->caps[1];
    return true;
}

static bool doSplit(Value pattern, ObjString* s, int64_t maxsplit, Value* result) {
    Prog* p;
    if (!getProg(pattern, &p)) return false;
    ObjList* out = newList();
    vm_pushRoot(OBJ_VAL(out));
    SplitCtx c = {s, out, 0};
    bool ok = eachMatch(p, s, maxsplit, splitOne, &c);
    if (ok) listAppend(out, OBJ_VAL(copyString(s->chars + c.last, s->length - c.last)));
    vm_popRoot();
    if (!ok) return false;
    RETURN(OBJ_VAL(out));
}

static int64_t maxsplitArg(int argc, Value* args, int idx) {
    Value v;
    if (argc > idx && IS_INT(args[idx])) return AS_INT(args[idx]);
    if (getKwarg("maxsplit", &v) && IS_INT(v)) return AS_INT(v);
    return 0;
}

NATIVE(p_split) {
    ObjString* s;
    if (!argSubject(args[1], &s)) return false;
    return doSplit(args[0], s, maxsplitArg(argc, args, 2), result);
}

NATIVE(p_repr) {
    UNUSED;
    ObjString* r = vm_repr(field(args[0], "pattern"));
    if (!r) return false;
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "re.compile(");
    sb_append(&sb, r->chars, r->length);
    sb_putc(&sb, ')');
    ObjString* out = copyString(sb.data, sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(out));
}

/* ---- module functions ---- */

static bool compileValue(Value pattern, int flags, Value* out) {
    if (IS_INSTANCE(pattern) && AS_INSTANCE(pattern)->klass == patternClass) {
        *out = pattern;
        return true;
    }
    if (!IS_STRING(pattern)) return vm_raise(vm.typeError, "first argument must be string or compiled pattern");
    ObjString* ps = AS_STRING(pattern);
    /* cache: (pattern, flags) -> Pattern */
    ObjDict* cache = IS_DICT(moduleCache) ? AS_DICT(moduleCache) : NULL;
    Value key = NIL_VAL;
    if (cache) {
        Value items[2] = {pattern, INT_VAL(flags)};
        key = OBJ_VAL(newTuple(2, items));
        Value hit;
        if (tableGet(&cache->table, key, &hit)) {
            *out = hit;
            return true;
        }
    }
    vm_pushRoot(key);
    const char* err = NULL;
    char errbuf[200];
    Prog* p = compilePattern(ps->chars, ps->length, flags, &err, errbuf, sizeof errbuf);
    if (!p) {
        vm_popRoot();
        return vm_raise(reError, "%s", err);
    }
    ObjInstance* in = newInstance(patternClass);
    in->foreign = p;
    in->foreignFree = freeProg;
    vm_pushRoot(OBJ_VAL(in));
    setField(in, "pattern", pattern);
    setField(in, "flags", INT_VAL(p->flags));
    setField(in, "groups", INT_VAL(p->ngroups));
    ObjDict* gi = newDict();
    setField(in, "groupindex", OBJ_VAL(gi));
    for (int i = 1; i <= p->ngroups; i++) {
        if (!p->names[i]) continue;
        Value k = OBJ_VAL(cstr(p->names[i]));
        vm_pushRoot(k);
        tableSet(&gi->table, k, INT_VAL(i));
        vm_popRoot();
    }
    if (cache) {
        if (cache->table.count > 512) {
            freeTable(&cache->table);
            initTable(&cache->table);
        }
        tableSet(&cache->table, key, OBJ_VAL(in));
    }
    vm_popRoot();
    vm_popRoot();
    *out = OBJ_VAL(in);
    return true;
}

static int flagsArg(int argc, Value* args, int idx) {
    Value v;
    if (argc > idx && IS_INT(args[idx])) return (int)AS_INT(args[idx]);
    if (getKwarg("flags", &v) && IS_INT(v)) return (int)AS_INT(v);
    return 0;
}

NATIVE(re_compile) {
    Value p;
    if (!compileValue(args[0], flagsArg(argc, args, 1), &p)) return false;
    RETURN(p);
}

static bool moduleMatch(int argc, Value* args, Value* result, int mode) {
    Value p;
    ObjString* s;
    if (!compileValue(args[0], flagsArg(argc, args, 2), &p) || !argSubject(args[1], &s)) return false;
    vm_pushRoot(p);
    bool ok = doMatch(p, s, 0, s->cpLength, mode, result);
    vm_popRoot();
    return ok;
}

NATIVE(re_match) { return moduleMatch(argc, args, result, 0); }
NATIVE(re_search) { return moduleMatch(argc, args, result, 1); }
NATIVE(re_fullmatch) { return moduleMatch(argc, args, result, 2); }

static bool moduleCollect(int argc, Value* args, Value* result, int mode) {
    Value p;
    ObjString* s;
    if (!compileValue(args[0], flagsArg(argc, args, 2), &p) || !argSubject(args[1], &s)) return false;
    vm_pushRoot(p);
    bool ok = collect(p, s, mode, result);
    vm_popRoot();
    return ok;
}

NATIVE(re_findall) { return moduleCollect(argc, args, result, 0); }
NATIVE(re_finditer) { return moduleCollect(argc, args, result, 1); }

static bool moduleSub(int argc, Value* args, Value* result, bool withCount) {
    Value p;
    ObjString* s;
    if (!compileValue(args[0], flagsArg(argc, args, 4), &p) || !argSubject(args[2], &s)) return false;
    vm_pushRoot(p);
    bool ok = doSub(p, args[1], s, countArg(argc, args, 3), withCount, result);
    vm_popRoot();
    return ok;
}

NATIVE(re_sub) { return moduleSub(argc, args, result, false); }
NATIVE(re_subn) { return moduleSub(argc, args, result, true); }

NATIVE(re_split) {
    Value p;
    ObjString* s;
    if (!compileValue(args[0], flagsArg(argc, args, 3), &p) || !argSubject(args[1], &s)) return false;
    vm_pushRoot(p);
    bool ok = doSplit(p, s, maxsplitArg(argc, args, 2), result);
    vm_popRoot();
    return ok;
}

NATIVE(re_escape) {
    UNUSED;
    ObjString* s;
    if (!argSubject(args[0], &s)) return false;
    StrBuf sb;
    sb_init(&sb);
    for (int i = 0; i < s->length; i++) {
        char c = s->chars[i];
        if (strchr("()[]{}?*+-|^$\\.&~# \t\n\r\v\f", c) && c != '\0') sb_putc(&sb, '\\');
        sb_putc(&sb, c);
    }
    ObjString* r = copyString(sb.data ? sb.data : "", sb.length);
    sb_free(&sb);
    RETURN(OBJ_VAL(r));
}

NATIVE(re_purge) {
    UNUSED;
    if (IS_DICT(moduleCache)) {
        freeTable(&AS_DICT(moduleCache)->table);
        initTable(&AS_DICT(moduleCache)->table);
    }
    RETURN(NIL_VAL);
}

static ObjModule* initRe(void) {
    ObjString* name = cstr("re");
    vm_push(OBJ_VAL(name));
    ObjModule* m = newModule(name, name);
    vm_push(OBJ_VAL(m));
    Table* g = &m->globals;
    reError = defineNativeClass(g, "error", vm.errorClass);
    patternClass = defineNativeClass(g, "Pattern", NULL);
    matchClass = defineNativeClass(g, "Match", NULL);
    vm_addObjRoot((Obj**)&reError);
    vm_addObjRoot((Obj**)&patternClass);
    vm_addObjRoot((Obj**)&matchClass);
    Table* pm = &patternClass->methods;
    defineNative(pm, "match", p_match, 2, 4);
    defineNative(pm, "search", p_search, 2, 4);
    defineNative(pm, "fullmatch", p_fullmatch, 2, 4);
    defineNative(pm, "findall", p_findall, 2, 4);
    defineNative(pm, "finditer", p_finditer, 2, 4);
    defineNative(pm, "sub", p_sub, 3, 4);
    defineNative(pm, "subn", p_subn, 3, 4);
    defineNative(pm, "split", p_split, 2, 3);
    defineNative(pm, "__repr__", p_repr, 1, 1);
    Table* mm = &matchClass->methods;
    defineNative(mm, "group", m_group, 1, -1);
    defineNative(mm, "groups", m_groups, 1, 2);
    defineNative(mm, "groupdict", m_groupdict, 1, 2);
    defineNative(mm, "start", m_start, 1, 2);
    defineNative(mm, "end", m_end, 1, 2);
    defineNative(mm, "span", m_span, 1, 2);
    defineNative(mm, "__getitem__", m_getitem, 2, 2);
    defineNative(mm, "__repr__", m_repr, 1, 1);
    defineNative(mm, "__bool__", m_bool, 1, 1);
    defineNative(g, "compile", re_compile, 1, 2);
    defineNative(g, "match", re_match, 2, 3);
    defineNative(g, "search", re_search, 2, 3);
    defineNative(g, "fullmatch", re_fullmatch, 2, 3);
    defineNative(g, "findall", re_findall, 2, 3);
    defineNative(g, "finditer", re_finditer, 2, 3);
    defineNative(g, "sub", re_sub, 3, 5);
    defineNative(g, "subn", re_subn, 3, 5);
    defineNative(g, "split", re_split, 2, 4);
    defineNative(g, "escape", re_escape, 1, 1);
    defineNative(g, "purge", re_purge, 0, 0);
    static const struct { const char* n; int v; } flags[] = {
        {"I", F_IGNORECASE}, {"IGNORECASE", F_IGNORECASE}, {"M", F_MULTILINE}, {"MULTILINE", F_MULTILINE},
        {"S", F_DOTALL}, {"DOTALL", F_DOTALL}, {"X", F_VERBOSE}, {"VERBOSE", F_VERBOSE}, {"A", F_ASCII},
        {"ASCII", F_ASCII}, {"U", 32}, {"UNICODE", 32}, {NULL, 0}};
    for (int i = 0; flags[i].n; i++) defineValue(g, flags[i].n, INT_VAL(flags[i].v));
    ObjDict* cache = newDict();
    moduleCache = OBJ_VAL(cache);
    vm_addValueRoot(&moduleCache);
    defineValue(g, "_cache", moduleCache);
    vm_pop();
    vm_pop();
    return m;
}

void registerRe(void) { registerNativeModule("re", initRe); }
