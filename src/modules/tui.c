/* tui: terminal user interfaces with plain ANSI escape codes (no ncurses).
   Works on Linux, macOS and Windows 10+ terminals. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../builtins.h"
#include "../memory.h"
#include "../platform.h"
#include "../util.h"
#include "modules.h"

/* ------------------------------------------------------------------ */
/* Colors                                                              */
/* ------------------------------------------------------------------ */

#define COLOR_DEFAULT (-1)
#define COLOR_RGB_FLAG 0x1000000

typedef struct {
    uint32_t cp;   /* code point; 0 = continuation of a wide char (unused) */
    int32_t fg;
    int32_t bg;
    uint8_t attr;  /* 1 bold, 2 underline, 4 reverse, 8 dim, 16 italic */
} Cell;

static const struct { const char* name; int code; } colorNames[] = {
    {"black", 0}, {"red", 1}, {"green", 2}, {"yellow", 3}, {"blue", 4}, {"magenta", 5},
    {"cyan", 6}, {"white", 7}, {"gray", 8}, {"grey", 8}, {"bright_red", 9}, {"bright_green", 10},
    {"bright_yellow", 11}, {"bright_blue", 12}, {"bright_magenta", 13}, {"bright_cyan", 14},
    {"bright_white", 15}, {"orange", 208}, {"pink", 213}, {"purple", 93}, {"brown", 130},
    {NULL, 0},
};

static int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parseColor(Value v, int32_t* out) {
    if (IS_NIL(v)) { *out = COLOR_DEFAULT; return true; }
    if (IS_INT(v)) {
        if (AS_INT(v) < 0 || AS_INT(v) > 255) return vm_raise(vm.valueError, "color index must be 0-255");
        *out = (int32_t)AS_INT(v);
        return true;
    }
    if (IS_STRING(v)) {
        const char* s = AS_CSTRING(v);
        if (s[0] == '#' && strlen(s) == 7) {
            int rgb = 0;
            for (int i = 1; i < 7; i++) {
                int d = hexDigit(s[i]);
                if (d < 0) return vm_raise(vm.valueError, "invalid color '%s'", s);
                rgb = rgb * 16 + d;
            }
            *out = COLOR_RGB_FLAG | rgb;
            return true;
        }
        if (strcmp(s, "default") == 0 || s[0] == '\0') { *out = COLOR_DEFAULT; return true; }
        for (int i = 0; colorNames[i].name; i++) {
            if (strcmp(colorNames[i].name, s) == 0) { *out = colorNames[i].code; return true; }
        }
        return vm_raise(vm.valueError, "unknown color '%s'", s);
    }
    return vm_raise(vm.typeError, "color must be a name, '#rrggbb' or 0-255");
}

static void sgrColor(StrBuf* sb, int32_t c, bool bg) {
    if (c == COLOR_DEFAULT) {
        sb_puts(sb, bg ? ";49" : ";39");
    } else if (c & COLOR_RGB_FLAG) {
        int rgb = c & 0xFFFFFF;
        sb_printf(sb, bg ? ";48;2;%d;%d;%d" : ";38;2;%d;%d;%d", (rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255);
    } else if (c < 8) {
        sb_printf(sb, ";%d", (bg ? 40 : 30) + c);
    } else if (c < 16) {
        sb_printf(sb, ";%d", (bg ? 100 : 90) + c - 8);
    } else {
        sb_printf(sb, bg ? ";48;5;%d" : ";38;5;%d", c);
    }
}

static void sgr(StrBuf* sb, int32_t fg, int32_t bg, uint8_t attr) {
    sb_puts(sb, "\x1b[0");
    if (attr & 1) sb_puts(sb, ";1");
    if (attr & 8) sb_puts(sb, ";2");
    if (attr & 16) sb_puts(sb, ";3");
    if (attr & 2) sb_puts(sb, ";4");
    if (attr & 4) sb_puts(sb, ";7");
    sgrColor(sb, fg, false);
    sgrColor(sb, bg, true);
    sb_putc(sb, 'm');
}

/* ------------------------------------------------------------------ */
/* Terminal state                                                      */
/* ------------------------------------------------------------------ */

static bool termActive = false;

static void termEnter(void) {
    if (termActive) return;
    termActive = true;
    platform_enableAnsi();
    platform_rawMode(true);
    fputs("\x1b[?1049h\x1b[?25l\x1b[2J\x1b[H", stdout);
    fflush(stdout);
}

static void termLeave(void) {
    if (!termActive) return;
    termActive = false;
    fputs("\x1b[0m\x1b[?25h\x1b[?1049l", stdout);
    fflush(stdout);
    platform_rawMode(false);
}

static void atexitRestore(void) { termLeave(); }

/* ------------------------------------------------------------------ */
/* Screen                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    int w, h;
    Cell* front;   /* what is on the terminal */
    Cell* back;    /* what we want */
    bool fullRedraw;
    int cursorX, cursorY;  /* -1 = hidden */
    bool closed;
} Screen;

static ObjClass* screenClass = NULL;
static Value activeScreen;   /* instance currently driving the terminal, or nil */

static void screenFree(void* p) {
    Screen* s = (Screen*)p;
    free(s->front);
    free(s->back);
    free(s);
}

static void clearCells(Cell* c, int n, int32_t bg) {
    for (int i = 0; i < n; i++) {
        c[i].cp = ' ';
        c[i].fg = COLOR_DEFAULT;
        c[i].bg = bg;
        c[i].attr = 0;
    }
}

static void screenResize(Screen* s) {
    int w, h;
    platform_termSize(&w, &h);
    if (w == s->w && h == s->h && s->back) return;
    Cell* nb = (Cell*)malloc(sizeof(Cell) * w * h);
    clearCells(nb, w * h, COLOR_DEFAULT);
    if (s->back) {
        for (int y = 0; y < h && y < s->h; y++)
            for (int x = 0; x < w && x < s->w; x++) nb[y * w + x] = s->back[y * s->w + x];
    }
    free(s->back);
    free(s->front);
    s->back = nb;
    s->front = (Cell*)malloc(sizeof(Cell) * w * h);
    clearCells(s->front, w * h, COLOR_DEFAULT);
    s->w = w;
    s->h = h;
    s->fullRedraw = true;
}

static bool getScreen(Value self, Screen** out) {
    if (!IS_INSTANCE(self) || AS_INSTANCE(self)->foreign == NULL)
        return vm_raise(vm.typeError, "expected a tui.Screen");
    Screen* s = (Screen*)AS_INSTANCE(self)->foreign;
    if (s->closed) return vm_raise(vm.valueError, "screen is closed");
    *out = s;
    return true;
}

static void putCell(Screen* s, int x, int y, uint32_t cp, int32_t fg, int32_t bg, uint8_t attr) {
    if (x < 0 || y < 0 || x >= s->w || y >= s->h) return;
    Cell* c = &s->back[y * s->w + x];
    c->cp = cp;
    c->fg = fg;
    if (bg != -2) c->bg = bg;   /* -2 = keep existing background */
    c->attr = attr;
}

typedef struct {
    int32_t fg, bg;
    uint8_t attr;
} Style;

static bool readStyle(Style* st, const char* defaultFg) {
    Value v;
    st->fg = COLOR_DEFAULT;
    st->bg = -2;
    st->attr = 0;
    if (defaultFg) {
        Value d = OBJ_VAL(cstr(defaultFg));
        if (!parseColor(d, &st->fg)) return false;
    }
    if (getKwarg("fg", &v) && !parseColor(v, &st->fg)) return false;
    if (getKwarg("color", &v) && !parseColor(v, &st->fg)) return false;
    if (getKwarg("bg", &v)) {
        if (!parseColor(v, &st->bg)) return false;
    }
    if (getKwarg("bold", &v) && !isFalsey(v)) st->attr |= 1;
    if (getKwarg("underline", &v) && !isFalsey(v)) st->attr |= 2;
    if (getKwarg("reverse", &v) && !isFalsey(v)) st->attr |= 4;
    if (getKwarg("dim", &v) && !isFalsey(v)) st->attr |= 8;
    if (getKwarg("italic", &v) && !isFalsey(v)) st->attr |= 16;
    return true;
}

static int writeText(Screen* s, int x, int y, const char* text, int len, Style* st) {
    int cx = x;
    for (int i = 0; i < len;) {
        int cp;
        int n = utf8Decode(text + i, len - i, &cp);
        i += n;
        if (cp == '\n') { y++; cx = x; continue; }
        if (cp == '\t') { for (int k = 0; k < 4; k++) putCell(s, cx++, y, ' ', st->fg, st->bg, st->attr); continue; }
        if (cp < 32) continue;
        putCell(s, cx++, y, (uint32_t)cp, st->fg, st->bg, st->attr);
    }
    return cx - x;
}

NATIVE(s_init) {
    UNUSED;
    ObjInstance* self = AS_INSTANCE(args[0]);
    Screen* s = (Screen*)calloc(1, sizeof(Screen));
    s->cursorX = s->cursorY = -1;
    screenResize(s);
    self->foreign = s;
    self->foreignFree = screenFree;
    RETURN(NIL_VAL);
}

NATIVE(s_width) { UNUSED; Screen* s; if (!getScreen(args[0], &s)) return false; screenResize(s); RETURN(INT_VAL(s->w)); }
NATIVE(s_height) { UNUSED; Screen* s; if (!getScreen(args[0], &s)) return false; screenResize(s); RETURN(INT_VAL(s->h)); }

NATIVE(s_clear) {
    UNUSED;
    Screen* s;
    if (!getScreen(args[0], &s)) return false;
    screenResize(s);
    int32_t bg = COLOR_DEFAULT;
    Value v;
    if (getKwarg("bg", &v) && !parseColor(v, &bg)) return false;
    if (argc > 1 && !parseColor(args[1], &bg)) return false;
    clearCells(s->back, s->w * s->h, bg);
    RETURN(NIL_VAL);
}

NATIVE(s_write) {
    Screen* s;
    if (!getScreen(args[0], &s)) return false;
    int64_t x, y;
    if (!argInt(args[1], "write", 1, &x) || !argInt(args[2], "write", 2, &y)) return false;
    ObjString* text = vm_toString(argc > 3 ? args[3] : OBJ_VAL(copyString("", 0)));
    if (!text) return false;
    Style st;
    if (!readStyle(&st, NULL)) return false;
    int w = writeText(s, (int)x, (int)y, text->chars, text->length, &st);
    RETURN(INT_VAL(w));
}

NATIVE(s_center) {
    UNUSED;
    Screen* s;
    if (!getScreen(args[0], &s)) return false;
    int64_t y;
    if (!argInt(args[1], "center", 1, &y)) return false;
    ObjString* text = vm_toString(args[2]);
    if (!text) return false;
    Style st;
    if (!readStyle(&st, NULL)) return false;
    int x = (s->w - text->cpLength) / 2;
    writeText(s, x, (int)y, text->chars, text->length, &st);
    RETURN(NIL_VAL);
}

NATIVE(s_fill) {
    Screen* s;
    if (!getScreen(args[0], &s)) return false;
    int64_t x, y, w, h;
    if (!argInt(args[1], "fill", 1, &x) || !argInt(args[2], "fill", 2, &y) ||
        !argInt(args[3], "fill", 3, &w) || !argInt(args[4], "fill", 4, &h)) return false;
    int cp = ' ';
    Value chv;
    if (argc > 5 && IS_STRING(args[5]) && AS_STRING(args[5])->length > 0) utf8Decode(AS_CSTRING(args[5]), AS_STRING(args[5])->length, &cp);
    if (getKwarg("ch", &chv) && IS_STRING(chv) && AS_STRING(chv)->length > 0) utf8Decode(AS_CSTRING(chv), AS_STRING(chv)->length, &cp);
    Style st;
    if (!readStyle(&st, NULL)) return false;
    for (int64_t j = 0; j < h; j++)
        for (int64_t i = 0; i < w; i++) putCell(s, (int)(x + i), (int)(y + j), (uint32_t)cp, st.fg, st.bg, st.attr);
    RETURN(NIL_VAL);
}

static const uint32_t boxStyles[4][6] = {
    /* tl, tr, bl, br, horizontal, vertical */
    {0x250C, 0x2510, 0x2514, 0x2518, 0x2500, 0x2502},  /* single */
    {0x2554, 0x2557, 0x255A, 0x255D, 0x2550, 0x2551},  /* double */
    {0x256D, 0x256E, 0x2570, 0x256F, 0x2500, 0x2502},  /* round */
    {0x250F, 0x2513, 0x2517, 0x251B, 0x2501, 0x2503},  /* heavy */
};

NATIVE(s_box) {
    Screen* s;
    if (!getScreen(args[0], &s)) return false;
    int64_t x, y, w, h;
    if (!argInt(args[1], "box", 1, &x) || !argInt(args[2], "box", 2, &y) ||
        !argInt(args[3], "box", 3, &w) || !argInt(args[4], "box", 4, &h)) return false;
    if (w < 2 || h < 2) RETURN(NIL_VAL);
    Style st;
    if (!readStyle(&st, NULL)) return false;
    int style = 0;
    Value v;
    if (getKwarg("style", &v) && IS_STRING(v)) {
        const char* n = AS_CSTRING(v);
        if (strcmp(n, "double") == 0) style = 1;
        else if (strcmp(n, "round") == 0 || strcmp(n, "rounded") == 0) style = 2;
        else if (strcmp(n, "heavy") == 0 || strcmp(n, "bold") == 0) style = 3;
    }
    bool fill = true;
    if (getKwarg("fill", &v)) fill = !isFalsey(v);
    const uint32_t* b = boxStyles[style];
    int X = (int)x, Y = (int)y, W = (int)w, H = (int)h;
    if (fill)
        for (int j = 1; j < H - 1; j++)
            for (int i = 1; i < W - 1; i++) putCell(s, X + i, Y + j, ' ', st.fg, st.bg == -2 ? COLOR_DEFAULT : st.bg, 0);
    for (int i = 1; i < W - 1; i++) {
        putCell(s, X + i, Y, b[4], st.fg, st.bg, st.attr);
        putCell(s, X + i, Y + H - 1, b[4], st.fg, st.bg, st.attr);
    }
    for (int j = 1; j < H - 1; j++) {
        putCell(s, X, Y + j, b[5], st.fg, st.bg, st.attr);
        putCell(s, X + W - 1, Y + j, b[5], st.fg, st.bg, st.attr);
    }
    putCell(s, X, Y, b[0], st.fg, st.bg, st.attr);
    putCell(s, X + W - 1, Y, b[1], st.fg, st.bg, st.attr);
    putCell(s, X, Y + H - 1, b[2], st.fg, st.bg, st.attr);
    putCell(s, X + W - 1, Y + H - 1, b[3], st.fg, st.bg, st.attr);
    Value title;
    if ((getKwarg("title", &title) || (argc > 5 && (title = args[5], true))) && !IS_NIL(title)) {
        ObjString* t = vm_toString(title);
        if (!t) return false;
        Style ts = st;
        ts.attr |= 1;
        putCell(s, X + 2, Y, ' ', st.fg, st.bg, st.attr);
        int n = writeText(s, X + 3, Y, t->chars, t->length, &ts);
        putCell(s, X + 3 + n, Y, ' ', st.fg, st.bg, st.attr);
    }
    RETURN(NIL_VAL);
}

NATIVE(s_hline) {
    Screen* s;
    if (!getScreen(args[0], &s)) return false;
    int64_t x, y, w;
    if (!argInt(args[1], "hline", 1, &x) || !argInt(args[2], "hline", 2, &y) || !argInt(args[3], "hline", 3, &w)) return false;
    int cp = 0x2500;
    if (argc > 4 && IS_STRING(args[4]) && AS_STRING(args[4])->length > 0) utf8Decode(AS_CSTRING(args[4]), AS_STRING(args[4])->length, &cp);
    Style st;
    if (!readStyle(&st, NULL)) return false;
    for (int64_t i = 0; i < w; i++) putCell(s, (int)(x + i), (int)y, (uint32_t)cp, st.fg, st.bg, st.attr);
    RETURN(NIL_VAL);
}

NATIVE(s_vline) {
    Screen* s;
    if (!getScreen(args[0], &s)) return false;
    int64_t x, y, h;
    if (!argInt(args[1], "vline", 1, &x) || !argInt(args[2], "vline", 2, &y) || !argInt(args[3], "vline", 3, &h)) return false;
    int cp = 0x2502;
    if (argc > 4 && IS_STRING(args[4]) && AS_STRING(args[4])->length > 0) utf8Decode(AS_CSTRING(args[4]), AS_STRING(args[4])->length, &cp);
    Style st;
    if (!readStyle(&st, NULL)) return false;
    for (int64_t j = 0; j < h; j++) putCell(s, (int)x, (int)(y + j), (uint32_t)cp, st.fg, st.bg, st.attr);
    RETURN(NIL_VAL);
}

NATIVE(s_progress) {
    UNUSED;
    Screen* s;
    if (!getScreen(args[0], &s)) return false;
    int64_t x, y, w;
    double v;
    if (!argInt(args[1], "progress", 1, &x) || !argInt(args[2], "progress", 2, &y) ||
        !argInt(args[3], "progress", 3, &w) || !argNumber(args[4], "progress", 4, &v)) return false;
    if (v < 0) v = 0;
    if (v > 1) v = 1;
    Style st;
    if (!readStyle(&st, "green")) return false;
    static const uint32_t parts[] = {0x258F, 0x258E, 0x258D, 0x258C, 0x258B, 0x258A, 0x2589};
    double filled = v * (double)w;
    int full = (int)filled;
    int frac = (int)((filled - full) * 8);
    for (int i = 0; i < w; i++) {
        uint32_t cp = i < full ? 0x2588 : (i == full && frac > 0) ? parts[frac - 1] : 0x2591;
        int32_t fg = i < full || (i == full && frac > 0) ? st.fg : 8;
        putCell(s, (int)x + i, (int)y, cp, fg, st.bg, 0);
    }
    RETURN(NIL_VAL);
}

NATIVE(s_cursor) {
    Screen* s;
    if (!getScreen(args[0], &s)) return false;
    if (argc < 3 || IS_NIL(args[1])) {
        s->cursorX = s->cursorY = -1;
        RETURN(NIL_VAL);
    }
    int64_t x, y;
    if (!argInt(args[1], "cursor", 1, &x) || !argInt(args[2], "cursor", 2, &y)) return false;
    s->cursorX = (int)x;
    s->cursorY = (int)y;
    RETURN(NIL_VAL);
}

static bool cellEq(Cell* a, Cell* b) {
    return a->cp == b->cp && a->fg == b->fg && a->bg == b->bg && a->attr == b->attr;
}

static void renderScreen(Screen* s) {
    StrBuf out;
    sb_init(&out);
    sb_puts(&out, "\x1b[?25l");
    if (s->fullRedraw) sb_puts(&out, "\x1b[0m\x1b[2J");
    int32_t curFg = -99, curBg = -99;
    int curAttr = -1;
    int lastX = -1, lastY = -1;
    for (int y = 0; y < s->h; y++) {
        for (int x = 0; x < s->w; x++) {
            Cell* b = &s->back[y * s->w + x];
            Cell* f = &s->front[y * s->w + x];
            if (!s->fullRedraw && cellEq(b, f)) continue;
            if (y == s->h - 1 && x == s->w - 1) { *f = *b; continue; } /* avoid scrolling */
            if (lastY != y || lastX != x) sb_printf(&out, "\x1b[%d;%dH", y + 1, x + 1);
            if (b->fg != curFg || b->bg != curBg || b->attr != curAttr) {
                sgr(&out, b->fg, b->bg, b->attr);
                curFg = b->fg;
                curBg = b->bg;
                curAttr = b->attr;
            }
            char buf[4];
            int n = utf8Encode((int)b->cp, buf);
            sb_append(&out, buf, n);
            *f = *b;
            lastX = x + 1;
            lastY = y;
        }
    }
    sb_puts(&out, "\x1b[0m");
    if (s->cursorX >= 0) sb_printf(&out, "\x1b[%d;%dH\x1b[?25h", s->cursorY + 1, s->cursorX + 1);
    s->fullRedraw = false;
    fwrite(out.data, 1, out.length, stdout);
    fflush(stdout);
    sb_free(&out);
}

NATIVE(s_render) {
    UNUSED;
    Screen* s;
    if (!getScreen(args[0], &s)) return false;
    int ow = s->w, oh = s->h;
    screenResize(s);
    if (ow != s->w || oh != s->h) s->fullRedraw = true;
    renderScreen(s);
    RETURN(NIL_VAL);
}

/* ---------------- keys ---------------- */

static Value keyName(const char* s) { return OBJ_VAL(cstr(s)); }

static bool inputClosed = false;

static Value readKey(int timeoutMs) {
    fflush(stdout);
    int c = platform_readByte(timeoutMs);
    if (c == -2) {
        inputClosed = true;
        return NIL_VAL;
    }
    if (c < 0) return NIL_VAL;
    if (c == 27) {
        int c2 = platform_readByte(30);
        if (c2 < 0) return keyName("esc");
        if (c2 == '[' || c2 == 'O') {
            char seq[16];
            int n = 0;
            int ch;
            while (n < 15 && (ch = platform_readByte(30)) >= 0) {
                seq[n++] = (char)ch;
                if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '~') break;
            }
            seq[n] = '\0';
            char last = n > 0 ? seq[n - 1] : 0;
            switch (last) {
                case 'A': return keyName("up");
                case 'B': return keyName("down");
                case 'C': return keyName("right");
                case 'D': return keyName("left");
                case 'H': return keyName("home");
                case 'F': return keyName("end");
                case 'Z': return keyName("shift+tab");
                case 'P': return keyName("f1");
                case 'Q': return keyName("f2");
                case 'R': return keyName("f3");
                case 'S': return keyName("f4");
                case '~': {
                    int num = atoi(seq);
                    switch (num) {
                        case 1: case 7: return keyName("home");
                        case 2: return keyName("insert");
                        case 3: return keyName("delete");
                        case 4: case 8: return keyName("end");
                        case 5: return keyName("pageup");
                        case 6: return keyName("pagedown");
                        case 15: return keyName("f5");
                        case 17: return keyName("f6");
                        case 18: return keyName("f7");
                        case 19: return keyName("f8");
                        case 20: return keyName("f9");
                        case 21: return keyName("f10");
                        case 23: return keyName("f11");
                        case 24: return keyName("f12");
                    }
                    break;
                }
            }
            return keyName("unknown");
        }
        char buf[16];
        snprintf(buf, sizeof buf, "alt+%c", (char)c2);
        return keyName(buf);
    }
    if (c == 13 || c == 10) return keyName("enter");
    if (c == 127 || c == 8) return keyName("backspace");
    if (c == 9) return keyName("tab");
    if (c == 32) return keyName("space");
    if (c < 32) {
        char buf[16];
        snprintf(buf, sizeof buf, "ctrl+%c", (char)('a' + c - 1));
        return keyName(buf);
    }
    if (c >= 0x80) {
        char buf[4];
        buf[0] = (char)c;
        int need = (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 0;
        int n = 1;
        for (int i = 0; i < need; i++) {
            int d = platform_readByte(50);
            if (d < 0) break;
            buf[n++] = (char)d;
        }
        return OBJ_VAL(copyString(buf, n));
    }
    char ch = (char)c;
    return OBJ_VAL(copyString(&ch, 1));
}

static bool timeoutArg(int argc, Value* args, int idx, int* ms) {
    Value v = NIL_VAL;
    if (argc > idx) v = args[idx];
    Value kw;
    if (getKwarg("timeout", &kw)) v = kw;
    if (IS_NIL(v)) { *ms = -1; return true; }
    double t;
    if (!argNumber(v, "key", 1, &t)) return false;
    *ms = (int)(t * 1000);
    return true;
}

NATIVE(s_key) {
    Screen* s;
    if (!getScreen(args[0], &s)) return false;
    int ms;
    if (!timeoutArg(argc, args, 1, &ms)) return false;
    inputClosed = false;
    Value k = readKey(ms);
    if (inputClosed) return vm_raise(vm.ioError, "no more keyboard input (stdin is closed)");
    if (IS_STRING(k) && strcmp(AS_CSTRING(k), "ctrl+c") == 0) return vm_raise(vm.errorClass, "KeyboardInterrupt");
    RETURN(k);
}

NATIVE(s_close) {
    UNUSED;
    if (IS_INSTANCE(args[0]) && AS_INSTANCE(args[0])->foreign) {
        Screen* s = (Screen*)AS_INSTANCE(args[0])->foreign;
        s->closed = true;
    }
    if (valuesIdentical(activeScreen, args[0])) {
        termLeave();
        activeScreen = NIL_VAL;
    }
    RETURN(NIL_VAL);
}

/* ------------------------------------------------------------------ */
/* module functions                                                    */
/* ------------------------------------------------------------------ */

static bool openScreen(Value* out) {
    if (!IS_NIL(activeScreen)) {
        *out = activeScreen;
        return true;
    }
    termEnter();
    Value inst;
    if (!vm_call(OBJ_VAL(screenClass), 0, NULL, &inst)) {
        termLeave();
        return false;
    }
    activeScreen = inst;
    *out = inst;
    return true;
}

/* tui.run(fn): runs fn(screen) in full-screen mode and always restores the terminal */
NATIVE(t_run) {
    UNUSED;
    bool nested = !IS_NIL(activeScreen);
    Value scr;
    if (!openScreen(&scr)) return false;
    vm_pushRoot(scr);
    Value r;
    bool ok = vm_call(args[0], 1, &scr, &r);
    vm_popRoot();
    if (!nested) {
        if (IS_INSTANCE(scr) && AS_INSTANCE(scr)->foreign) ((Screen*)AS_INSTANCE(scr)->foreign)->closed = true;
        activeScreen = NIL_VAL;
        termLeave();
    }
    if (!ok) return false;
    RETURN(r);
}

NATIVE(t_screen) {
    UNUSED;
    Value scr;
    if (!openScreen(&scr)) return false;
    RETURN(scr);
}

NATIVE(t_size) {
    UNUSED;
    int w, h;
    platform_termSize(&w, &h);
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    listAppend(l, INT_VAL(w));
    listAppend(l, INT_VAL(h));
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

/* tui.color(text, fg, bg=nil, bold=false, ...) -> ANSI styled string for print() */
NATIVE(t_color) {
    ObjString* text = vm_toString(args[0]);
    if (!text) return false;
    vm_pushRoot(OBJ_VAL(text));
    Style st;
    if (!readStyle(&st, NULL)) { vm_popRoot(); return false; }
    if (argc > 1 && !parseColor(args[1], &st.fg)) { vm_popRoot(); return false; }
    if (argc > 2 && !parseColor(args[2], &st.bg)) { vm_popRoot(); return false; }
    if (st.bg == -2) st.bg = COLOR_DEFAULT;
    StrBuf sb;
    sb_init(&sb);
    sgr(&sb, st.fg, st.bg, st.attr);
    sb_append(&sb, text->chars, text->length);
    sb_puts(&sb, "\x1b[0m");
    ObjString* r = copyString(sb.data, sb.length);
    sb_free(&sb);
    vm_popRoot();
    RETURN(OBJ_VAL(r));
}

NATIVE(t_clear) {
    UNUSED;
    fputs("\x1b[2J\x1b[H", stdout);
    fflush(stdout);
    RETURN(NIL_VAL);
}

NATIVE(t_getkey) {
    int ms;
    if (!timeoutArg(argc, args, 0, &ms)) return false;
    bool wasActive = termActive;
    if (!wasActive) platform_rawMode(true);
    inputClosed = false;
    Value k = readKey(ms);
    if (!wasActive) platform_rawMode(false);
    if (inputClosed) return vm_raise(vm.ioError, "no more keyboard input (stdin is closed)");
    RETURN(k);
}

NATIVE(t_move) {
    UNUSED;
    int64_t x, y;
    if (!argInt(args[0], "move", 1, &x) || !argInt(args[1], "move", 2, &y)) return false;
    printf("\x1b[%d;%dH", (int)y + 1, (int)x + 1);
    RETURN(NIL_VAL);
}

NATIVE(t_show_cursor) {
    UNUSED;
    fputs(argc == 0 || !isFalsey(args[0]) ? "\x1b[?25h" : "\x1b[?25l", stdout);
    fflush(stdout);
    RETURN(NIL_VAL);
}

/* tui.progress(current, total, width=30, label="") prints an updating bar on one line */
NATIVE(t_progress) {
    double cur, total;
    if (!argNumber(args[0], "progress", 1, &cur) || !argNumber(args[1], "progress", 2, &total)) return false;
    int64_t width = 30;
    Value v;
    if (argc > 2 && !argInt(args[2], "progress", 3, &width)) return false;
    if (getKwarg("width", &v) && !argInt(v, "progress", 3, &width)) return false;
    const char* label = "";
    if (argc > 3 && IS_STRING(args[3])) label = AS_CSTRING(args[3]);
    if (getKwarg("label", &v) && IS_STRING(v)) label = AS_CSTRING(v);
    double ratio = total > 0 ? cur / total : 0;
    if (ratio < 0) ratio = 0;
    if (ratio > 1) ratio = 1;
    int full = (int)(ratio * (double)width);
    StrBuf sb;
    sb_init(&sb);
    sb_printf(&sb, "\r%s%s\x1b[32m", label, label[0] ? " " : "");
    for (int i = 0; i < full; i++) sb_puts(&sb, "\xe2\x96\x88");
    sb_puts(&sb, "\x1b[90m");
    for (int i = full; i < width; i++) sb_puts(&sb, "\xe2\x96\x91");
    sb_printf(&sb, "\x1b[0m %3d%%", (int)(ratio * 100 + 0.5));
    if (ratio >= 1) sb_putc(&sb, '\n');
    fwrite(sb.data, 1, sb.length, stdout);
    fflush(stdout);
    sb_free(&sb);
    RETURN(NIL_VAL);
}

/* ------------------------------------------------------------------ */
/* Widgets written in CopperLang itself                                */
/* ------------------------------------------------------------------ */

static const char* tuiPrelude =
"def _center(scr, w, h):\n"
"    return [max(0, (scr.width() - w) // 2), max(0, (scr.height() - h) // 2)]\n"
"\n"
"def menu(title, options, selected=0, color=\"cyan\"):\n"
"    if len(options) == 0:\n"
"        return nil\n"
"    def body(scr):\n"
"        sel = selected\n"
"        while true:\n"
"            scr.clear()\n"
"            w = max([len(str(o)) for o in options] + [len(title) + 4, 24]) + 8\n"
"            h = len(options) + 4\n"
"            x, y = _center(scr, w, h)\n"
"            scr.box(x, y, w, h, title=title, fg=color, style=\"round\")\n"
"            for i, o in enumerate(options):\n"
"                line = (\" > \" if i == sel else \"   \") + str(o)\n"
"                if i == sel:\n"
"                    scr.write(x + 2, y + 2 + i, line.ljust(w - 4), fg=\"black\", bg=color, bold=true)\n"
"                else:\n"
"                    scr.write(x + 2, y + 2 + i, line.ljust(w - 4))\n"
"            scr.write(x + 2, y + h - 1, \" ↑↓ enter · esc \", fg=\"gray\")\n"
"            scr.render()\n"
"            k = scr.key()\n"
"            if k == \"up\" or k == \"k\":\n"
"                sel = (sel - 1) % len(options)\n"
"            elif k == \"down\" or k == \"j\" or k == \"tab\":\n"
"                sel = (sel + 1) % len(options)\n"
"            elif k == \"home\":\n"
"                sel = 0\n"
"            elif k == \"end\":\n"
"                sel = len(options) - 1\n"
"            elif k == \"enter\" or k == \"space\":\n"
"                return sel\n"
"            elif k == \"esc\" or k == \"q\":\n"
"                return nil\n"
"    return run(body)\n"
"\n"
"def select_many(title, options, checked=nil, color=\"cyan\"):\n"
"    marks = [false] * len(options)\n"
"    if checked:\n"
"        for i in checked:\n"
"            marks[i] = true\n"
"    def body(scr):\n"
"        sel = 0\n"
"        while true:\n"
"            scr.clear()\n"
"            w = max([len(str(o)) for o in options] + [len(title) + 4, 28]) + 10\n"
"            h = len(options) + 4\n"
"            x, y = _center(scr, w, h)\n"
"            scr.box(x, y, w, h, title=title, fg=color, style=\"round\")\n"
"            for i, o in enumerate(options):\n"
"                box = \"[x] \" if marks[i] else \"[ ] \"\n"
"                line = (\" > \" if i == sel else \"   \") + box + str(o)\n"
"                if i == sel:\n"
"                    scr.write(x + 2, y + 2 + i, line.ljust(w - 4), fg=\"black\", bg=color)\n"
"                else:\n"
"                    scr.write(x + 2, y + 2 + i, line.ljust(w - 4))\n"
"            scr.write(x + 2, y + h - 1, \" space · enter · esc \", fg=\"gray\")\n"
"            scr.render()\n"
"            k = scr.key()\n"
"            if k == \"up\":\n"
"                sel = (sel - 1) % len(options)\n"
"            elif k == \"down\" or k == \"tab\":\n"
"                sel = (sel + 1) % len(options)\n"
"            elif k == \"space\":\n"
"                marks[sel] = not marks[sel]\n"
"            elif k == \"a\":\n"
"                v = not all(marks)\n"
"                for j in range(len(marks)):\n"
"                    marks[j] = v\n"
"            elif k == \"enter\":\n"
"                return [i for i in range(len(options)) if marks[i]]\n"
"            elif k == \"esc\":\n"
"                return nil\n"
"    return run(body)\n"
"\n"
"def input(prompt, default=\"\", width=40, color=\"cyan\", password=false):\n"
"    def body(scr):\n"
"        chars = default.chars()\n"
"        pos = len(chars)\n"
"        while true:\n"
"            scr.clear()\n"
"            w = max(width, len(prompt) + 6) + 4\n"
"            x, y = _center(scr, w, 5)\n"
"            scr.box(x, y, w, 5, title=prompt, fg=color, style=\"round\")\n"
"            text = \"\".join([\"*\" if password else c for c in chars])\n"
"            start = max(0, pos - (w - 6))\n"
"            visible = text[start:start + w - 6]\n"
"            scr.write(x + 2, y + 2, visible.ljust(w - 4), underline=true)\n"
"            scr.cursor(x + 2 + pos - start, y + 2)\n"
"            scr.render()\n"
"            k = scr.key()\n"
"            if k == \"enter\":\n"
"                scr.cursor(nil)\n"
"                return \"\".join(chars)\n"
"            elif k == \"esc\":\n"
"                scr.cursor(nil)\n"
"                return nil\n"
"            elif k == \"backspace\":\n"
"                if pos > 0:\n"
"                    chars.pop(pos - 1)\n"
"                    pos -= 1\n"
"            elif k == \"delete\":\n"
"                if pos < len(chars):\n"
"                    chars.pop(pos)\n"
"            elif k == \"left\":\n"
"                pos = max(0, pos - 1)\n"
"            elif k == \"right\":\n"
"                pos = min(len(chars), pos + 1)\n"
"            elif k == \"home\":\n"
"                pos = 0\n"
"            elif k == \"end\":\n"
"                pos = len(chars)\n"
"            elif k == \"space\":\n"
"                chars.insert(pos, \" \")\n"
"                pos += 1\n"
"            elif k != nil and len(k) == 1:\n"
"                chars.insert(pos, k)\n"
"                pos += 1\n"
"    return run(body)\n"
"\n"
"def confirm(question, default=true, color=\"cyan\"):\n"
"    def body(scr):\n"
"        yes = default\n"
"        while true:\n"
"            scr.clear()\n"
"            w = max(len(question) + 6, 26)\n"
"            x, y = _center(scr, w, 6)\n"
"            scr.box(x, y, w, 6, fg=color, style=\"round\")\n"
"            scr.write(x + 3, y + 1, question, bold=true)\n"
"            bx = x + (w - 18) // 2\n"
"            if yes:\n"
"                scr.write(bx, y + 3, \"  Yes  \", fg=\"black\", bg=color, bold=true)\n"
"                scr.write(bx + 11, y + 3, \"  No  \")\n"
"            else:\n"
"                scr.write(bx, y + 3, \"  Yes  \")\n"
"                scr.write(bx + 11, y + 3, \"  No  \", fg=\"black\", bg=color, bold=true)\n"
"            scr.render()\n"
"            k = scr.key()\n"
"            if k == \"left\" or k == \"right\" or k == \"tab\":\n"
"                yes = not yes\n"
"            elif k == \"y\":\n"
"                return true\n"
"            elif k == \"n\" or k == \"esc\":\n"
"                return false\n"
"            elif k == \"enter\" or k == \"space\":\n"
"                return yes\n"
"    return run(body)\n"
"\n"
"def message(text, title=\"\", color=\"cyan\"):\n"
"    lines = str(text).splitlines()\n"
"    def body(scr):\n"
"        scr.clear()\n"
"        w = max([len(l) for l in lines] + [len(title) + 4, 20]) + 6\n"
"        h = len(lines) + 4\n"
"        x, y = _center(scr, w, h)\n"
"        scr.box(x, y, w, h, title=title, fg=color, style=\"round\")\n"
"        for i, l in enumerate(lines):\n"
"            scr.write(x + 3, y + 2 + i, l)\n"
"        scr.write(x + w - 12, y + h - 1, \" press key \", fg=\"gray\")\n"
"        scr.render()\n"
"        scr.key()\n"
"    run(body)\n"
"\n"
"def table(rows, header=nil, color=\"cyan\"):\n"
"    all_rows = ([header] if header else []) + rows\n"
"    if len(all_rows) == 0:\n"
"        return\n"
"    cols = max([len(r) for r in all_rows])\n"
"    widths = [0] * cols\n"
"    for r in all_rows:\n"
"        for i, c in enumerate(r):\n"
"            widths[i] = max(widths[i], len(str(c)))\n"
"    def sep(l, m, r):\n"
"        return l + m.join([\"─\" * (w + 2) for w in widths]) + r\n"
"    def fmt(r, bold):\n"
"        cells = [\" \" + str(r[i] if i < len(r) else \"\").ljust(widths[i]) + \" \" for i in range(cols)]\n"
"        if bold:\n"
"            cells = [color_text(c, color, bold=true) for c in cells]\n"
"        return \"│\" + \"│\".join(cells) + \"│\"\n"
"    print(sep(\"┌\", \"┬\", \"┐\"))\n"
"    if header:\n"
"        print(fmt(header, true))\n"
"        print(sep(\"├\", \"┼\", \"┤\"))\n"
"    for r in rows:\n"
"        print(fmt(r, false))\n"
"    print(sep(\"└\", \"┴\", \"┘\"))\n"
"\n"
"color_text = color\n";

static ObjModule* initTui(void) {
    ObjString* name = cstr("tui");
    vm_push(OBJ_VAL(name));
    ObjModule* m = newModule(name, name);
    vm_push(OBJ_VAL(m));
    activeScreen = NIL_VAL;
    static bool registered = false;
    if (!registered) {
        atexit(atexitRestore);
        registered = true;
    }

    screenClass = defineNativeClass(&m->globals, "Screen", NULL);
    vm_addObjRoot((Obj**)&screenClass);
    vm_addValueRoot(&activeScreen);
    Table* sm = &screenClass->methods;
    defineNative(sm, "__init__", s_init, 1, 1);
    defineNative(sm, "width", s_width, 1, 1);
    defineNative(sm, "height", s_height, 1, 1);
    defineNative(sm, "clear", s_clear, 1, 2);
    defineNative(sm, "write", s_write, 3, 4);
    defineNative(sm, "center", s_center, 3, 3);
    defineNative(sm, "fill", s_fill, 5, 6);
    defineNative(sm, "box", s_box, 5, 6);
    defineNative(sm, "hline", s_hline, 4, 5);
    defineNative(sm, "vline", s_vline, 4, 5);
    defineNative(sm, "progress", s_progress, 5, 5);
    defineNative(sm, "cursor", s_cursor, 1, 3);
    defineNative(sm, "render", s_render, 1, 1);
    defineNative(sm, "key", s_key, 1, 2);
    defineNative(sm, "close", s_close, 1, 1);

    Table* g = &m->globals;
    defineNative(g, "run", t_run, 1, 1);
    defineNative(g, "screen", t_screen, 0, 0);
    defineNative(g, "size", t_size, 0, 0);
    defineNative(g, "color", t_color, 1, 3);
    defineNative(g, "clear", t_clear, 0, 0);
    defineNative(g, "getkey", t_getkey, 0, 1);
    defineNative(g, "move", t_move, 2, 2);
    defineNative(g, "show_cursor", t_show_cursor, 0, 1);
    defineNative(g, "progress", t_progress, 2, 4);

    /* the prelude references `screenClass` via `run`, keep the class rooted through the module */
    if (!vm_runSourceInModule(tuiPrelude, "<tui>", m)) {
        vm_pop();
        vm_pop();
        return NULL;
    }
    vm_pop();
    vm_pop();
    return m;
}

void registerTui(void) {
    registerNativeModule("tui", initTui);
}
