/* gui: native desktop widgets through libui-ng (GTK3 on Linux, Win32 on Windows,
   Cocoa on macOS). */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "ui.h"

#include "../builtins.h"
#include "../memory.h"
#include "modules.h"

typedef enum {
    W_WINDOW, W_BUTTON, W_LABEL, W_ENTRY, W_TEXTAREA, W_CHECKBOX, W_BOX, W_GROUP,
    W_TABS, W_SLIDER, W_SPINBOX, W_PROGRESS, W_COMBO, W_RADIO, W_SEPARATOR, W_FORM,
    W_GRID, W_CANVAS, W_MENU, W_MENUITEM,
} Kind;

typedef struct {
    uiAreaHandler ah;   /* must stay first: canvas callbacks get a pointer to it */
    void* handle;       /* uiControl*, uiMenu* or uiMenuItem* */
    Kind kind;
    bool dead;          /* native object destroyed (window closed) */
    bool parented;      /* attached to a container */
    bool autoShow;      /* windows: show on gui.run() unless shown/hidden explicitly */
    ObjInstance* self;  /* back pointer; the instance is kept reachable while it can fire */
} Widget;

#define CTRL(w) ((uiControl*)(w)->handle)

static ObjModule* guiModule = NULL;
static bool guiInited = false;
static bool guiRunning = false;
static bool guiFailed = false;     /* a callback raised: vm.exception holds it */
static bool menusFrozen = false;   /* libui: menus must exist before the first window */
static bool haveMenus = false;

static ObjClass *controlClass, *windowClass, *buttonClass, *labelClass, *entryClass,
    *textAreaClass, *checkboxClass, *vboxClass, *hboxClass, *groupClass, *tabsClass,
    *sliderClass, *spinboxClass, *progressClass, *comboClass, *radioClass, *separatorClass,
    *formClass, *gridClass, *canvasClass, *menuClass, *menuItemClass, *painterClass,
    *mouseEventClass, *keyEventClass;

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

static bool ensureInit(void) {
    if (guiInited) return true;
    uiInitOptions o;
    memset(&o, 0, sizeof o);
    const char* err = uiInit(&o);
    if (err != NULL) {
        bool r = vm_raise(vm.errorClass, "cannot start the GUI: %s", err);
        uiFreeInitError(err);
        return r;
    }
    guiInited = true;
    return true;
}

static Value moduleList(const char* name) {
    Value v = NIL_VAL;
    tableGetStr(&guiModule->globals, cstr(name), &v);
    return v;
}

static void listRemoveIdentical(ObjList* l, Value v) {
    for (int i = 0; i < l->items.count; i++) {
        if (valuesIdentical(l->items.values[i], v)) {
            memmove(&l->items.values[i], &l->items.values[i + 1], sizeof(Value) * (size_t)(l->items.count - i - 1));
            l->items.count--;
            return;
        }
    }
}

static Value getField(ObjInstance* in, const char* name) {
    Value v = NIL_VAL;
    tableGetStr(&in->fields, cstr(name), &v);
    return v;
}

static void setField(ObjInstance* in, const char* name, Value v) {
    vm_pushRoot(v);
    ObjString* key = cstr(name);
    vm_pushRoot(OBJ_VAL(key));
    tableSetStr(&in->fields, key, v);
    vm_popRoot();
    vm_popRoot();
}

static ObjList* childList(ObjInstance* in) {
    Value v = getField(in, "_children");
    if (IS_LIST(v)) return AS_LIST(v);
    ObjList* l = newList();
    setField(in, "_children", OBJ_VAL(l));
    return l;
}

static void widgetFree(void* p) { free(p); }

static Widget* newWidget(ObjInstance* self, Kind kind, void* handle) {
    Widget* w = (Widget*)calloc(1, sizeof(Widget));
    w->kind = kind;
    w->handle = handle;
    w->self = self;
    self->foreign = w;
    self->foreignFree = widgetFree;
    return w;
}

static bool getWidget(Value v, Widget** out) {
    if (!IS_INSTANCE(v) || AS_INSTANCE(v)->foreign == NULL || !classIsSubclass(AS_INSTANCE(v)->klass, controlClass))
        if (!(IS_INSTANCE(v) && AS_INSTANCE(v)->foreign &&
              (AS_INSTANCE(v)->klass == menuClass || AS_INSTANCE(v)->klass == menuItemClass)))
            return vm_raise(vm.typeError, "expected a gui widget, got %s", valueTypeName(v));
    Widget* w = (Widget*)AS_INSTANCE(v)->foreign;
    if (w->dead) return vm_raise(vm.errorClass, "this widget's window was closed");
    *out = w;
    return true;
}

static bool getKind(Value v, Kind kind, Widget** out) {
    if (!getWidget(v, out)) return false;
    if ((*out)->kind != kind) return vm_raise(vm.typeError, "wrong widget type");
    return true;
}

/* mark a widget and everything inside it as destroyed */
static void markDead(Value v) {
    if (!IS_INSTANCE(v) || AS_INSTANCE(v)->foreign == NULL) return;
    ObjInstance* in = AS_INSTANCE(v);
    Widget* w = (Widget*)in->foreign;
    if (w->dead) return;
    w->dead = true;
    Value c = getField(in, "_child");
    markDead(c);
    Value kids = getField(in, "_children");
    if (IS_LIST(kids)) {
        ObjList* l = AS_LIST(kids);
        for (int i = 0; i < l->items.count; i++) markDead(l->items.values[i]);
    }
}

static int liveWindows(void) {
    Value wl = moduleList("_windows");
    return IS_LIST(wl) ? AS_LIST(wl)->items.count : 0;
}

static void forgetWindow(Widget* w) {
    Value self = OBJ_VAL(w->self);
    markDead(self);
    Value wl = moduleList("_windows");
    if (IS_LIST(wl)) listRemoveIdentical(AS_LIST(wl), self);
    if (liveWindows() == 0 && guiRunning) uiQuit();
}

/* how many arguments a callback wants (0 or 1): handlers may ignore the sender */
static int wantsArgs(Value cb) {
    if (IS_BOUND_METHOD(cb)) cb = AS_BOUND_METHOD(cb)->method;
    if (IS_CLOSURE(cb)) {
        ObjFunction* f = AS_CLOSURE(cb)->function;
        if (f->hasRest) return 99;
        return f->arity;
    }
    return 99;
}

/* call widget.<field>(args...) if set; failures stop the event loop and resurface in gui.run() */
static bool fire(Widget* w, const char* field, int argc, Value* args, Value* result) {
    *result = NIL_VAL;
    if (guiFailed || w->dead || w->self == NULL) return false;
    Value cb = getField(w->self, field);
    if (IS_NIL(cb)) return false;
    int want = wantsArgs(cb);
    if (argc > want) argc = want < 0 ? 0 : want;
    vm_pushRoot(cb);
    bool ok = vm_call(cb, argc, args, result);
    vm_popRoot();
    if (!ok) {
        guiFailed = true;
        *result = NIL_VAL;
        if (guiRunning) uiQuit();
        return false;
    }
    return true;
}

static void fireSimple(Widget* w, const char* field) {
    Value self = OBJ_VAL(w->self);
    Value r;
    fire(w, field, 1, &self, &r);
}

static bool takeFailure(void) {
    if (guiFailed) {
        guiFailed = false;
        return true;
    }
    return false;
}

static bool kwBool(const char* name, bool def) {
    Value v;
    if (getKwarg(name, &v)) return !isFalsey(v);
    return def;
}

static bool kwString(const char* name, const char* def, const char** out) {
    Value v;
    *out = def;
    if (getKwarg(name, &v)) {
        if (!IS_STRING(v)) return vm_raise(vm.typeError, "'%s' must be a string", name);
        *out = AS_CSTRING(v);
    }
    return true;
}

static bool kwInt(const char* name, int64_t def, int64_t* out) {
    Value v;
    *out = def;
    if (getKwarg(name, &v)) return argInt(v, name, 0, out);
    return true;
}

/* positional or keyword argument */
static bool optArg(int argc, Value* args, int idx, const char* name, Value* out) {
    if (getKwarg(name, out)) return true;
    if (argc > idx) { *out = args[idx]; return true; }
    return false;
}

static void storeCallbacks(ObjInstance* self, const char** names) {
    for (int i = 0; names[i]; i++) {
        Value v;
        if (getKwarg(names[i], &v)) setField(self, names[i], v);
    }
}

static Value takeText(char* s) {
    Value v = OBJ_VAL(copyString(s ? s : "", s ? (int)strlen(s) : 0));
    if (s) uiFreeText(s);
    return v;
}

/* attach child under parent: refuses widgets that already have a parent (libui would abort) */
static bool adopt(Value parent, Value child, Widget** childOut) {
    Widget* c;
    if (!getWidget(child, &c)) return false;
    if (c->kind == W_WINDOW) return vm_raise(vm.typeError, "a Window cannot be put inside another widget");
    if (c->kind == W_MENU || c->kind == W_MENUITEM) return vm_raise(vm.typeError, "menus are not widgets");
    if (c->parented) return vm_raise(vm.valueError, "widget is already inside another container");
    c->parented = true;
    listAppend(childList(AS_INSTANCE(parent)), child);
    *childOut = c;
    return true;
}

/* ------------------------------------------------------------------ */
/* event trampolines                                                   */
/* ------------------------------------------------------------------ */

static void cbButton(uiButton* b, void* d) { (void)b; fireSimple((Widget*)d, "on_click"); }
static void cbEntry(uiEntry* e, void* d) { (void)e; fireSimple((Widget*)d, "on_change"); }
static void cbTextArea(uiMultilineEntry* e, void* d) { (void)e; fireSimple((Widget*)d, "on_change"); }
static void cbCheckbox(uiCheckbox* c, void* d) { (void)c; fireSimple((Widget*)d, "on_toggle"); }
static void cbSlider(uiSlider* s, void* d) { (void)s; fireSimple((Widget*)d, "on_change"); }
static void cbSpinbox(uiSpinbox* s, void* d) { (void)s; fireSimple((Widget*)d, "on_change"); }
static void cbCombo(uiCombobox* c, void* d) { (void)c; fireSimple((Widget*)d, "on_select"); }
static void cbRadio(uiRadioButtons* r, void* d) { (void)r; fireSimple((Widget*)d, "on_select"); }
static void cbTabs(uiTab* t, void* d) { (void)t; fireSimple((Widget*)d, "on_select"); }
static void cbMenuItem(uiMenuItem* m, uiWindow* win, void* d) { (void)m; (void)win; fireSimple((Widget*)d, "on_click"); }

static int cbClosing(uiWindow* win, void* d) {
    (void)win;
    Widget* w = (Widget*)d;
    if (w->dead) return 0;
    Value self = OBJ_VAL(w->self);
    Value r;
    if (fire(w, "on_close", 1, &self, &r) && IS_BOOL(r) && !AS_BOOL(r)) return 0;  /* handler said no */
    if (guiFailed) {
        /* keep the window: the loop is stopping to report the error */
        return 0;
    }
    forgetWindow(w);
    return 1;   /* libui destroys the window */
}

static int cbShouldQuit(void* d) {
    (void)d;
    /* app-level quit (Quit menu item, Cmd+Q): close every window */
    Value wl = moduleList("_windows");
    if (IS_LIST(wl)) {
        ObjList* l = AS_LIST(wl);
        while (l->items.count > 0) {
            Value v = l->items.values[l->items.count - 1];
            Widget* w = (Widget*)AS_INSTANCE(v)->foreign;
            l->items.count--;
            markDead(v);
            uiControlDestroy(CTRL(w));
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* constructors                                                        */
/* ------------------------------------------------------------------ */

#define SELF AS_INSTANCE(args[0])

static bool setTextLike(Widget* w, const char* s);

NATIVE(w_window) {
    if (!ensureInit()) return false;
    Value v;
    const char* title = "CopperLang";
    int64_t width = 640, height = 480;
    if (optArg(argc, args, 1, "title", &v)) {
        if (!IS_STRING(v)) return vm_raise(vm.typeError, "title must be a string");
        title = AS_CSTRING(v);
    }
    if (optArg(argc, args, 2, "width", &v) && !argInt(v, "Window", 2, &width)) return false;
    if (optArg(argc, args, 3, "height", &v) && !argInt(v, "Window", 3, &height)) return false;
    menusFrozen = true;
    uiWindow* win = uiNewWindow(title, (int)width, (int)height, haveMenus ? 1 : 0);
    Widget* w = newWidget(SELF, W_WINDOW, win);
    w->autoShow = true;
    uiWindowOnClosing(win, cbClosing, w);
    uiWindowSetMargined(win, kwBool("margined", true) ? 1 : 0);
    if (getKwarg("resizable", &v)) uiWindowSetResizeable(win, isFalsey(v) ? 0 : 1);
    const char* cbs[] = {"on_close", NULL};
    storeCallbacks(SELF, cbs);
    Value wl = moduleList("_windows");
    if (IS_LIST(wl)) listAppend(AS_LIST(wl), args[0]);
    if (getKwarg("child", &v) && !IS_NIL(v)) {
        Widget* c;
        if (!adopt(args[0], v, &c)) return false;
        setField(SELF, "_child", v);
        uiWindowSetChild(win, CTRL(c));
    }
    RETURN(NIL_VAL);
}

NATIVE(w_button) {
    if (!ensureInit()) return false;
    Value v;
    const char* text = "";
    if (optArg(argc, args, 1, "text", &v)) {
        ObjString* s = vm_toString(v);
        if (!s) return false;
        text = s->chars;
    }
    uiButton* b = uiNewButton(text);
    Widget* w = newWidget(SELF, W_BUTTON, b);
    uiButtonOnClicked(b, cbButton, w);
    if (optArg(argc, args, 2, "on_click", &v)) setField(SELF, "on_click", v);
    RETURN(NIL_VAL);
}

NATIVE(w_label) {
    if (!ensureInit()) return false;
    Value v;
    const char* text = "";
    if (optArg(argc, args, 1, "text", &v)) {
        ObjString* s = vm_toString(v);
        if (!s) return false;
        text = s->chars;
    }
    newWidget(SELF, W_LABEL, uiNewLabel(text));
    RETURN(NIL_VAL);
}

NATIVE(w_entry) {
    if (!ensureInit()) return false;
    uiEntry* e = kwBool("password", false) ? uiNewPasswordEntry()
               : kwBool("search", false)   ? uiNewSearchEntry()
                                           : uiNewEntry();
    Widget* w = newWidget(SELF, W_ENTRY, e);
    Value v;
    if (optArg(argc, args, 1, "text", &v)) {
        ObjString* s = vm_toString(v);
        if (!s) return false;
        uiEntrySetText(e, s->chars);
    }
    uiEntrySetReadOnly(e, kwBool("read_only", false));
    uiEntryOnChanged(e, cbEntry, w);
    const char* cbs[] = {"on_change", NULL};
    storeCallbacks(SELF, cbs);
    RETURN(NIL_VAL);
}

NATIVE(w_textarea) {
    if (!ensureInit()) return false;
    uiMultilineEntry* e = kwBool("wrap", true) ? uiNewMultilineEntry() : uiNewNonWrappingMultilineEntry();
    Widget* w = newWidget(SELF, W_TEXTAREA, e);
    Value v;
    if (optArg(argc, args, 1, "text", &v)) {
        ObjString* s = vm_toString(v);
        if (!s) return false;
        uiMultilineEntrySetText(e, s->chars);
    }
    uiMultilineEntrySetReadOnly(e, kwBool("read_only", false));
    uiMultilineEntryOnChanged(e, cbTextArea, w);
    const char* cbs[] = {"on_change", NULL};
    storeCallbacks(SELF, cbs);
    RETURN(NIL_VAL);
}

NATIVE(w_checkbox) {
    if (!ensureInit()) return false;
    Value v;
    const char* text = "";
    if (optArg(argc, args, 1, "text", &v)) {
        ObjString* s = vm_toString(v);
        if (!s) return false;
        text = s->chars;
    }
    uiCheckbox* c = uiNewCheckbox(text);
    Widget* w = newWidget(SELF, W_CHECKBOX, c);
    uiCheckboxSetChecked(c, kwBool("checked", false));
    uiCheckboxOnToggled(c, cbCheckbox, w);
    const char* cbs[] = {"on_toggle", NULL};
    storeCallbacks(SELF, cbs);
    RETURN(NIL_VAL);
}

static bool boxAppend(Value box, Value child, bool stretch) {
    Widget *b, *c;
    if (!getKind(box, W_BOX, &b)) return false;
    if (!adopt(box, child, &c)) return false;
    uiBoxAppend((uiBox*)b->handle, CTRL(c), stretch ? 1 : 0);
    return true;
}

static bool makeBox(int argc, Value* args, bool vertical) {
    if (!ensureInit()) return false;
    uiBox* b = vertical ? uiNewVerticalBox() : uiNewHorizontalBox();
    newWidget(SELF, W_BOX, b);
    uiBoxSetPadded(b, kwBool("padded", true));
    bool stretch = kwBool("stretch", false);
    for (int i = 1; i < argc; i++)
        if (!boxAppend(args[0], args[i], stretch)) return false;
    return true;
}

NATIVE(w_vbox) { if (!makeBox(argc, args, true)) return false; RETURN(NIL_VAL); }
NATIVE(w_hbox) { if (!makeBox(argc, args, false)) return false; RETURN(NIL_VAL); }

NATIVE(m_box_add) {
    Value st = NIL_VAL;
    bool stretch = optArg(argc, args, 2, "stretch", &st) && !isFalsey(st);
    if (!boxAppend(args[0], args[1], stretch)) return false;
    RETURN(args[1]);
}

NATIVE(m_box_remove) {
    UNUSED;
    Widget* b;
    if (!getKind(args[0], W_BOX, &b)) return false;
    ObjList* kids = childList(SELF);
    int64_t idx = -1;
    if (IS_INT(args[1])) {
        idx = AS_INT(args[1]);
        if (idx < 0) idx += kids->items.count;
    } else {
        for (int i = 0; i < kids->items.count; i++)
            if (valuesIdentical(kids->items.values[i], args[1])) idx = i;
    }
    if (idx < 0 || idx >= kids->items.count) return vm_raise(vm.indexError, "no such child");
    Value child = kids->items.values[idx];
    uiBoxDelete((uiBox*)b->handle, (int)idx);
    ((Widget*)AS_INSTANCE(child)->foreign)->parented = false;
    memmove(&kids->items.values[idx], &kids->items.values[idx + 1], sizeof(Value) * (size_t)(kids->items.count - idx - 1));
    kids->items.count--;
    RETURN(child);
}

NATIVE(w_group) {
    if (!ensureInit()) return false;
    Value v;
    const char* title = "";
    if (optArg(argc, args, 1, "title", &v)) {
        ObjString* s = vm_toString(v);
        if (!s) return false;
        title = s->chars;
    }
    uiGroup* g = uiNewGroup(title);
    newWidget(SELF, W_GROUP, g);
    uiGroupSetMargined(g, kwBool("margined", true));
    if (optArg(argc, args, 2, "child", &v) && !IS_NIL(v)) {
        Widget* c;
        if (!adopt(args[0], v, &c)) return false;
        setField(SELF, "_child", v);
        uiGroupSetChild(g, CTRL(c));
    }
    RETURN(NIL_VAL);
}

NATIVE(w_tabs) {
    UNUSED;
    if (!ensureInit()) return false;
    uiTab* t = uiNewTab();
    Widget* w = newWidget(SELF, W_TABS, t);
    uiTabOnSelected(t, cbTabs, w);
    const char* cbs[] = {"on_select", NULL};
    storeCallbacks(SELF, cbs);
    RETURN(NIL_VAL);
}

NATIVE(m_tabs_add) {
    Widget *t, *c;
    if (!getKind(args[0], W_TABS, &t)) return false;
    ObjString* name = vm_toString(args[1]);
    if (!name) return false;
    if (!adopt(args[0], args[2], &c)) return false;
    uiTab* tab = (uiTab*)t->handle;
    uiTabAppend(tab, name->chars, CTRL(c));
    Value m;
    bool margined = optArg(argc, args, 3, "margined", &m) ? !isFalsey(m) : true;
    uiTabSetMargined(tab, uiTabNumPages(tab) - 1, margined);
    RETURN(args[2]);
}

static bool rangeArgs(int argc, Value* args, int64_t* mn, int64_t* mx, int64_t* val) {
    Value v;
    *mn = 0;
    *mx = 100;
    if (optArg(argc, args, 1, "min", &v) && !argInt(v, "min", 1, mn)) return false;
    if (optArg(argc, args, 2, "max", &v) && !argInt(v, "max", 2, mx)) return false;
    *val = *mn;
    if (optArg(argc, args, 3, "value", &v) && !argInt(v, "value", 3, val)) return false;
    if (*mn > *mx) return vm_raise(vm.valueError, "min must not be greater than max");
    return true;
}

NATIVE(w_slider) {
    if (!ensureInit()) return false;
    int64_t mn, mx, val;
    if (!rangeArgs(argc, args, &mn, &mx, &val)) return false;
    uiSlider* s = uiNewSlider((int)mn, (int)mx);
    Widget* w = newWidget(SELF, W_SLIDER, s);
    uiSliderSetValue(s, (int)val);
    uiSliderOnChanged(s, cbSlider, w);
    const char* cbs[] = {"on_change", NULL};
    storeCallbacks(SELF, cbs);
    RETURN(NIL_VAL);
}

NATIVE(w_spinbox) {
    if (!ensureInit()) return false;
    int64_t mn, mx, val;
    if (!rangeArgs(argc, args, &mn, &mx, &val)) return false;
    uiSpinbox* s = uiNewSpinbox((int)mn, (int)mx);
    Widget* w = newWidget(SELF, W_SPINBOX, s);
    uiSpinboxSetValue(s, (int)val);
    uiSpinboxOnChanged(s, cbSpinbox, w);
    const char* cbs[] = {"on_change", NULL};
    storeCallbacks(SELF, cbs);
    RETURN(NIL_VAL);
}

NATIVE(w_progress) {
    if (!ensureInit()) return false;
    uiProgressBar* p = uiNewProgressBar();
    newWidget(SELF, W_PROGRESS, p);
    Value v;
    int64_t val = 0;
    if (optArg(argc, args, 1, "value", &v) && !argInt(v, "value", 1, &val)) return false;
    uiProgressBarSetValue(p, (int)val);
    RETURN(NIL_VAL);
}

static bool fillItems(Value self, Value items, bool combo) {
    if (IS_NIL(items)) return true;
    if (!IS_SEQ(items)) return vm_raise(vm.typeError, "items must be a list");
    Widget* w = (Widget*)AS_INSTANCE(self)->foreign;
    ObjList* src = AS_LIST(items);
    ObjList* store = AS_LIST(getField(AS_INSTANCE(self), "_items"));
    for (int i = 0; i < src->items.count; i++) {
        ObjString* s = vm_toString(src->items.values[i]);
        if (!s) return false;
        vm_pushRoot(OBJ_VAL(s));
        if (combo) uiComboboxAppend((uiCombobox*)w->handle, s->chars);
        else uiRadioButtonsAppend((uiRadioButtons*)w->handle, s->chars);
        listAppend(store, OBJ_VAL(s));
        vm_popRoot();
    }
    return true;
}

static bool makeChoice(int argc, Value* args, bool combo) {
    if (!ensureInit()) return false;
    Widget* w;
    if (combo) {
        uiCombobox* c = uiNewCombobox();
        w = newWidget(SELF, W_COMBO, c);
        uiComboboxOnSelected(c, cbCombo, w);
    } else {
        uiRadioButtons* r = uiNewRadioButtons();
        w = newWidget(SELF, W_RADIO, r);
        uiRadioButtonsOnSelected(r, cbRadio, w);
    }
    setField(SELF, "_items", OBJ_VAL(newList()));
    Value items = NIL_VAL;
    optArg(argc, args, 1, "items", &items);
    if (!fillItems(args[0], items, combo)) return false;
    int64_t sel = (combo && IS_SEQ(items) && AS_LIST(items)->items.count > 0) ? 0 : -1;
    if (!kwInt("selected", sel, &sel)) return false;
    if (combo) uiComboboxSetSelected((uiCombobox*)w->handle, (int)sel);
    else uiRadioButtonsSetSelected((uiRadioButtons*)w->handle, (int)sel);
    const char* cbs[] = {"on_select", NULL};
    storeCallbacks(SELF, cbs);
    return true;
}

NATIVE(w_combo) { if (!makeChoice(argc, args, true)) return false; RETURN(NIL_VAL); }
NATIVE(w_radio) { if (!makeChoice(argc, args, false)) return false; RETURN(NIL_VAL); }

NATIVE(m_combo_add) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    ObjList* tmp = newList();
    vm_pushRoot(OBJ_VAL(tmp));
    listAppend(tmp, args[1]);
    bool ok = fillItems(args[0], OBJ_VAL(tmp), w->kind == W_COMBO);
    vm_popRoot();
    if (!ok) return false;
    RETURN(NIL_VAL);
}

NATIVE(m_combo_clear) {
    UNUSED;
    Widget* w;
    if (!getKind(args[0], W_COMBO, &w)) return false;
    uiComboboxClear((uiCombobox*)w->handle);
    AS_LIST(getField(SELF, "_items"))->items.count = 0;
    RETURN(NIL_VAL);
}

NATIVE(w_separator) {
    if (!ensureInit()) return false;
    Value v;
    bool vertical = optArg(argc, args, 1, "vertical", &v) && !isFalsey(v);
    newWidget(SELF, W_SEPARATOR, vertical ? uiNewVerticalSeparator() : uiNewHorizontalSeparator());
    RETURN(NIL_VAL);
}

NATIVE(w_form) {
    UNUSED;
    if (!ensureInit()) return false;
    uiForm* f = uiNewForm();
    newWidget(SELF, W_FORM, f);
    uiFormSetPadded(f, kwBool("padded", true));
    RETURN(NIL_VAL);
}

NATIVE(m_form_add) {
    Widget *f, *c;
    if (!getKind(args[0], W_FORM, &f)) return false;
    ObjString* label = vm_toString(args[1]);
    if (!label) return false;
    if (!adopt(args[0], args[2], &c)) return false;
    Value st;
    bool stretch = optArg(argc, args, 3, "stretch", &st) && !isFalsey(st);
    uiFormAppend((uiForm*)f->handle, label->chars, CTRL(c), stretch);
    RETURN(args[2]);
}

NATIVE(w_grid) {
    UNUSED;
    if (!ensureInit()) return false;
    uiGrid* g = uiNewGrid();
    newWidget(SELF, W_GRID, g);
    uiGridSetPadded(g, kwBool("padded", true));
    RETURN(NIL_VAL);
}

static bool parseAlign(const char* name, uiAlign* out) {
    const char* s;
    if (!kwString(name, "fill", &s)) return false;
    if (strcmp(s, "fill") == 0) *out = uiAlignFill;
    else if (strcmp(s, "start") == 0) *out = uiAlignStart;
    else if (strcmp(s, "center") == 0) *out = uiAlignCenter;
    else if (strcmp(s, "end") == 0) *out = uiAlignEnd;
    else return vm_raise(vm.valueError, "%s must be 'fill', 'start', 'center' or 'end'", name);
    return true;
}

/* grid.add(child, x, y, w=1, h=1, hexpand=false, vexpand=false, halign="fill", valign="fill") */
NATIVE(m_grid_add) {
    Widget *g, *c;
    if (!getKind(args[0], W_GRID, &g)) return false;
    int64_t x, y, w = 1, h = 1;
    if (!argInt(args[2], "add", 2, &x) || !argInt(args[3], "add", 3, &y)) return false;
    Value v;
    if (optArg(argc, args, 4, "w", &v) && !argInt(v, "add", 4, &w)) return false;
    if (optArg(argc, args, 5, "h", &v) && !argInt(v, "add", 5, &h)) return false;
    uiAlign ha, va;
    if (!parseAlign("halign", &ha) || !parseAlign("valign", &va)) return false;
    if (!adopt(args[0], args[1], &c)) return false;
    uiGridAppend((uiGrid*)g->handle, CTRL(c), (int)x, (int)y, (int)w, (int)h,
                 kwBool("hexpand", false), ha, kwBool("vexpand", false), va);
    RETURN(args[1]);
}

/* ------------------------------------------------------------------ */
/* properties                                                          */
/* ------------------------------------------------------------------ */

static bool setTextLike(Widget* w, const char* s) {
    switch (w->kind) {
        case W_WINDOW: uiWindowSetTitle((uiWindow*)w->handle, s); return true;
        case W_BUTTON: uiButtonSetText((uiButton*)w->handle, s); return true;
        case W_LABEL: uiLabelSetText((uiLabel*)w->handle, s); return true;
        case W_ENTRY: uiEntrySetText((uiEntry*)w->handle, s); return true;
        case W_TEXTAREA: uiMultilineEntrySetText((uiMultilineEntry*)w->handle, s); return true;
        case W_CHECKBOX: uiCheckboxSetText((uiCheckbox*)w->handle, s); return true;
        case W_GROUP: uiGroupSetTitle((uiGroup*)w->handle, s); return true;
        default: return vm_raise(vm.attrError, "this widget has no settable text");
    }
}

NATIVE(p_text_get) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    switch (w->kind) {
        case W_WINDOW: RETURN(takeText(uiWindowTitle((uiWindow*)w->handle)));
        case W_BUTTON: RETURN(takeText(uiButtonText((uiButton*)w->handle)));
        case W_LABEL: RETURN(takeText(uiLabelText((uiLabel*)w->handle)));
        case W_ENTRY: RETURN(takeText(uiEntryText((uiEntry*)w->handle)));
        case W_TEXTAREA: RETURN(takeText(uiMultilineEntryText((uiMultilineEntry*)w->handle)));
        case W_CHECKBOX: RETURN(takeText(uiCheckboxText((uiCheckbox*)w->handle)));
        case W_GROUP: RETURN(takeText(uiGroupTitle((uiGroup*)w->handle)));
        case W_COMBO:
        case W_RADIO: {
            int sel = w->kind == W_COMBO ? uiComboboxSelected((uiCombobox*)w->handle)
                                         : uiRadioButtonsSelected((uiRadioButtons*)w->handle);
            ObjList* items = AS_LIST(getField(SELF, "_items"));
            if (sel < 0 || sel >= items->items.count) RETURN(NIL_VAL);
            RETURN(items->items.values[sel]);
        }
        default: return vm_raise(vm.attrError, "this widget has no text");
    }
}

NATIVE(p_text_set) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    ObjString* s = vm_toString(args[1]);
    if (!s) return false;
    if (!setTextLike(w, s->chars)) return false;
    RETURN(NIL_VAL);
}

NATIVE(m_textarea_append) {
    UNUSED;
    Widget* w;
    if (!getKind(args[0], W_TEXTAREA, &w)) return false;
    ObjString* s = vm_toString(args[1]);
    if (!s) return false;
    uiMultilineEntryAppend((uiMultilineEntry*)w->handle, s->chars);
    RETURN(NIL_VAL);
}

NATIVE(p_value_get) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    switch (w->kind) {
        case W_SLIDER: RETURN(INT_VAL(uiSliderValue((uiSlider*)w->handle)));
        case W_SPINBOX: RETURN(INT_VAL(uiSpinboxValue((uiSpinbox*)w->handle)));
        case W_PROGRESS: RETURN(INT_VAL(uiProgressBarValue((uiProgressBar*)w->handle)));
        default: return vm_raise(vm.attrError, "this widget has no value");
    }
}

NATIVE(p_value_set) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    double d;
    if (!argNumber(args[1], "value", 1, &d)) return false;
    int v = (int)d;
    switch (w->kind) {
        case W_SLIDER: uiSliderSetValue((uiSlider*)w->handle, v); break;
        case W_SPINBOX: uiSpinboxSetValue((uiSpinbox*)w->handle, v); break;
        case W_PROGRESS:
            if (v < -1) v = -1;
            if (v > 100) v = 100;
            uiProgressBarSetValue((uiProgressBar*)w->handle, v);
            break;
        default: return vm_raise(vm.attrError, "this widget has no value");
    }
    RETURN(NIL_VAL);
}

NATIVE(p_checked_get) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    if (w->kind == W_CHECKBOX) RETURN(BOOL_VAL(uiCheckboxChecked((uiCheckbox*)w->handle)));
    if (w->kind == W_MENUITEM) RETURN(BOOL_VAL(uiMenuItemChecked((uiMenuItem*)w->handle)));
    return vm_raise(vm.attrError, "this widget cannot be checked");
}

NATIVE(p_checked_set) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    int on = !isFalsey(args[1]);
    if (w->kind == W_CHECKBOX) uiCheckboxSetChecked((uiCheckbox*)w->handle, on);
    else if (w->kind == W_MENUITEM) uiMenuItemSetChecked((uiMenuItem*)w->handle, on);
    else return vm_raise(vm.attrError, "this widget cannot be checked");
    RETURN(NIL_VAL);
}

NATIVE(p_selected_get) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    switch (w->kind) {
        case W_COMBO: RETURN(INT_VAL(uiComboboxSelected((uiCombobox*)w->handle)));
        case W_RADIO: RETURN(INT_VAL(uiRadioButtonsSelected((uiRadioButtons*)w->handle)));
        case W_TABS: RETURN(INT_VAL(uiTabSelected((uiTab*)w->handle)));
        default: return vm_raise(vm.attrError, "this widget has no selection");
    }
}

NATIVE(p_selected_set) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    int64_t i;
    if (!argInt(args[1], "selected", 1, &i)) return false;
    switch (w->kind) {
        case W_COMBO: uiComboboxSetSelected((uiCombobox*)w->handle, (int)i); break;
        case W_RADIO: uiRadioButtonsSetSelected((uiRadioButtons*)w->handle, (int)i); break;
        case W_TABS:
            if (i < 0 || i >= uiTabNumPages((uiTab*)w->handle)) return vm_raise(vm.indexError, "tab index out of range");
            uiTabSetSelected((uiTab*)w->handle, (int)i);
            break;
        default: return vm_raise(vm.attrError, "this widget has no selection");
    }
    RETURN(NIL_VAL);
}

NATIVE(p_enabled_get) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    RETURN(BOOL_VAL(uiControlEnabled(CTRL(w))));
}

NATIVE(p_enabled_set) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    if (w->kind == W_MENUITEM) {
        if (isFalsey(args[1])) uiMenuItemDisable((uiMenuItem*)w->handle);
        else uiMenuItemEnable((uiMenuItem*)w->handle);
    } else if (isFalsey(args[1])) {
        uiControlDisable(CTRL(w));
    } else {
        uiControlEnable(CTRL(w));
    }
    RETURN(NIL_VAL);
}

NATIVE(p_visible_get) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    RETURN(BOOL_VAL(uiControlVisible(CTRL(w))));
}

NATIVE(p_visible_set) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    w->autoShow = false;
    if (isFalsey(args[1])) uiControlHide(CTRL(w));
    else uiControlShow(CTRL(w));
    RETURN(NIL_VAL);
}

NATIVE(m_show) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    w->autoShow = false;
    uiControlShow(CTRL(w));
    RETURN(NIL_VAL);
}

NATIVE(m_hide) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    w->autoShow = false;
    uiControlHide(CTRL(w));
    RETURN(NIL_VAL);
}

NATIVE(p_readonly_get) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    if (w->kind == W_ENTRY) RETURN(BOOL_VAL(uiEntryReadOnly((uiEntry*)w->handle)));
    if (w->kind == W_TEXTAREA) RETURN(BOOL_VAL(uiMultilineEntryReadOnly((uiMultilineEntry*)w->handle)));
    return vm_raise(vm.attrError, "no read_only attribute");
}

NATIVE(p_readonly_set) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    int on = !isFalsey(args[1]);
    if (w->kind == W_ENTRY) uiEntrySetReadOnly((uiEntry*)w->handle, on);
    else if (w->kind == W_TEXTAREA) uiMultilineEntrySetReadOnly((uiMultilineEntry*)w->handle, on);
    else return vm_raise(vm.attrError, "no read_only attribute");
    RETURN(NIL_VAL);
}

NATIVE(p_child_get) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    RETURN(getField(SELF, "_child"));
}

NATIVE(p_child_set) {
    UNUSED;
    Widget *w, *c;
    if (!getWidget(args[0], &w)) return false;
    Value old = getField(SELF, "_child");
    if (!IS_NIL(old)) return vm_raise(vm.valueError, "child is already set (put several widgets in a VBox)");
    if (!adopt(args[0], args[1], &c)) return false;
    setField(SELF, "_child", args[1]);
    if (w->kind == W_WINDOW) uiWindowSetChild((uiWindow*)w->handle, CTRL(c));
    else uiGroupSetChild((uiGroup*)w->handle, CTRL(c));
    RETURN(NIL_VAL);
}

NATIVE(p_size_get) {
    UNUSED;
    Widget* w;
    if (!getKind(args[0], W_WINDOW, &w)) return false;
    int width, height;
    uiWindowContentSize((uiWindow*)w->handle, &width, &height);
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    listAppend(l, INT_VAL(width));
    listAppend(l, INT_VAL(height));
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

NATIVE(p_size_set) {
    UNUSED;
    Widget* w;
    if (!getKind(args[0], W_WINDOW, &w)) return false;
    if (!IS_SEQ(args[1]) || AS_LIST(args[1])->items.count != 2)
        return vm_raise(vm.typeError, "size must be [width, height]");
    int64_t width, height;
    if (!argInt(AS_LIST(args[1])->items.values[0], "size", 1, &width) ||
        !argInt(AS_LIST(args[1])->items.values[1], "size", 2, &height)) return false;
    uiWindowSetContentSize((uiWindow*)w->handle, (int)width, (int)height);
    RETURN(NIL_VAL);
}

#define WINDOW_BOOL_PROP(name, getter, setter)                              \
    NATIVE(p_##name##_get) {                                                \
        UNUSED;                                                             \
        Widget* w;                                                          \
        if (!getKind(args[0], W_WINDOW, &w)) return false;                  \
        RETURN(BOOL_VAL(getter((uiWindow*)w->handle)));                     \
    }                                                                       \
    NATIVE(p_##name##_set) {                                                \
        UNUSED;                                                             \
        Widget* w;                                                          \
        if (!getKind(args[0], W_WINDOW, &w)) return false;                  \
        setter((uiWindow*)w->handle, !isFalsey(args[1]));                   \
        RETURN(NIL_VAL);                                                    \
    }

WINDOW_BOOL_PROP(fullscreen, uiWindowFullscreen, uiWindowSetFullscreen)
WINDOW_BOOL_PROP(borderless, uiWindowBorderless, uiWindowSetBorderless)
WINDOW_BOOL_PROP(resizable, uiWindowResizeable, uiWindowSetResizeable)

NATIVE(p_margined_get) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    if (w->kind == W_WINDOW) RETURN(BOOL_VAL(uiWindowMargined((uiWindow*)w->handle)));
    if (w->kind == W_GROUP) RETURN(BOOL_VAL(uiGroupMargined((uiGroup*)w->handle)));
    return vm_raise(vm.attrError, "no margined attribute");
}

NATIVE(p_margined_set) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    int on = !isFalsey(args[1]);
    if (w->kind == W_WINDOW) uiWindowSetMargined((uiWindow*)w->handle, on);
    else if (w->kind == W_GROUP) uiGroupSetMargined((uiGroup*)w->handle, on);
    else return vm_raise(vm.attrError, "no margined attribute");
    RETURN(NIL_VAL);
}

NATIVE(p_padded_get) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    if (w->kind == W_BOX) RETURN(BOOL_VAL(uiBoxPadded((uiBox*)w->handle)));
    if (w->kind == W_FORM) RETURN(BOOL_VAL(uiFormPadded((uiForm*)w->handle)));
    if (w->kind == W_GRID) RETURN(BOOL_VAL(uiGridPadded((uiGrid*)w->handle)));
    return vm_raise(vm.attrError, "no padded attribute");
}

NATIVE(p_padded_set) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    int on = !isFalsey(args[1]);
    if (w->kind == W_BOX) uiBoxSetPadded((uiBox*)w->handle, on);
    else if (w->kind == W_FORM) uiFormSetPadded((uiForm*)w->handle, on);
    else if (w->kind == W_GRID) uiGridSetPadded((uiGrid*)w->handle, on);
    else return vm_raise(vm.attrError, "no padded attribute");
    RETURN(NIL_VAL);
}

NATIVE(p_children_get) {
    UNUSED;
    Widget* w;
    if (!getWidget(args[0], &w)) return false;
    ObjList* src = childList(SELF);
    ObjList* copy = newList();
    vm_pushRoot(OBJ_VAL(copy));
    for (int i = 0; i < src->items.count; i++) listAppend(copy, src->items.values[i]);
    vm_popRoot();
    RETURN(OBJ_VAL(copy));
}

NATIVE(m_window_close) {
    UNUSED;
    if (!IS_INSTANCE(args[0]) || AS_INSTANCE(args[0])->foreign == NULL) RETURN(NIL_VAL);
    Widget* w = (Widget*)AS_INSTANCE(args[0])->foreign;
    if (w->dead) RETURN(NIL_VAL);
    uiControl* c = CTRL(w);
    forgetWindow(w);
    uiControlDestroy(c);
    RETURN(NIL_VAL);
}

/* ------------------------------------------------------------------ */
/* menus                                                               */
/* ------------------------------------------------------------------ */

NATIVE(w_menu) {
    if (!ensureInit()) return false;
    if (menusFrozen) return vm_raise(vm.errorClass, "menus must be created before the first Window");
    ObjString* name = argc > 1 ? vm_toString(args[1]) : cstr("Menu");
    if (!name) return false;
    haveMenus = true;
    newWidget(SELF, W_MENU, uiNewMenu(name->chars));
    Value ml = moduleList("_menus");
    if (IS_LIST(ml)) listAppend(AS_LIST(ml), args[0]);
    RETURN(NIL_VAL);
}

static bool menuItem(Value menu, uiMenuItem* item, Value onClick, bool clickable, Value* result) {
    Value inst;
    if (!vm_call(OBJ_VAL(menuItemClass), 0, NULL, &inst)) return false;
    vm_pushRoot(inst);
    Widget* w = newWidget(AS_INSTANCE(inst), W_MENUITEM, item);
    if (clickable) uiMenuItemOnClicked(item, cbMenuItem, w);
    if (!IS_NIL(onClick)) setField(AS_INSTANCE(inst), "on_click", onClick);
    listAppend(childList(AS_INSTANCE(menu)), inst);
    vm_popRoot();
    *result = inst;
    return true;
}

static bool menuCheck(Value v, uiMenu** out) {
    Widget* w;
    if (!getKind(v, W_MENU, &w)) return false;
    if (menusFrozen) return vm_raise(vm.errorClass, "menu items must be added before the first Window");
    *out = (uiMenu*)w->handle;
    return true;
}

NATIVE(m_menu_item) {
    uiMenu* m;
    if (!menuCheck(args[0], &m)) return false;
    ObjString* name = vm_toString(args[1]);
    if (!name) return false;
    Value cb = NIL_VAL;
    optArg(argc, args, 2, "on_click", &cb);
    return menuItem(args[0], uiMenuAppendItem(m, name->chars), cb, true, result);
}

NATIVE(m_menu_check_item) {
    uiMenu* m;
    if (!menuCheck(args[0], &m)) return false;
    ObjString* name = vm_toString(args[1]);
    if (!name) return false;
    Value cb = NIL_VAL;
    optArg(argc, args, 2, "on_click", &cb);
    uiMenuItem* it = uiMenuAppendCheckItem(m, name->chars);
    uiMenuItemSetChecked(it, kwBool("checked", false));
    return menuItem(args[0], it, cb, true, result);
}

NATIVE(m_menu_separator) {
    UNUSED;
    uiMenu* m;
    if (!menuCheck(args[0], &m)) return false;
    uiMenuAppendSeparator(m);
    RETURN(NIL_VAL);
}

NATIVE(m_menu_quit_item) {
    UNUSED;
    uiMenu* m;
    if (!menuCheck(args[0], &m)) return false;
    return menuItem(args[0], uiMenuAppendQuitItem(m), NIL_VAL, false, result);
}

NATIVE(m_menu_about_item) {
    uiMenu* m;
    if (!menuCheck(args[0], &m)) return false;
    Value cb = NIL_VAL;
    optArg(argc, args, 1, "on_click", &cb);
    return menuItem(args[0], uiMenuAppendAboutItem(m), cb, true, result);
}

NATIVE(m_menu_prefs_item) {
    uiMenu* m;
    if (!menuCheck(args[0], &m)) return false;
    Value cb = NIL_VAL;
    optArg(argc, args, 1, "on_click", &cb);
    return menuItem(args[0], uiMenuAppendPreferencesItem(m), cb, true, result);
}

/* ------------------------------------------------------------------ */
/* canvas                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    uiAreaDrawParams* p;
} PainterState;

static void painterFree(void* p) { free(p); }

typedef struct { double r, g, b, a; } RGBA;

static const struct { const char* name; unsigned rgb; } cssColors[] = {
    {"black", 0x000000}, {"white", 0xffffff}, {"red", 0xe53935}, {"green", 0x43a047},
    {"blue", 0x1e88e5}, {"yellow", 0xfdd835}, {"orange", 0xfb8c00}, {"purple", 0x8e24aa},
    {"pink", 0xec407a}, {"cyan", 0x00acc1}, {"magenta", 0xd81b60}, {"brown", 0x6d4c41},
    {"gray", 0x9e9e9e}, {"grey", 0x9e9e9e}, {"lightgray", 0xe0e0e0}, {"darkgray", 0x424242},
    {"navy", 0x1a237e}, {"teal", 0x00897b}, {"lime", 0xc0ca33}, {"gold", 0xffb300},
    {"copper", 0xb87333}, {NULL, 0},
};

static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parseRGBA(Value v, RGBA* out) {
    out->a = 1.0;
    if (IS_STRING(v)) {
        const char* s = AS_CSTRING(v);
        size_t n = strlen(s);
        if (s[0] == '#' && (n == 4 || n == 7 || n == 9)) {
            int d[8];
            for (size_t i = 1; i < n; i++) {
                d[i - 1] = hexv(s[i]);
                if (d[i - 1] < 0) return vm_raise(vm.valueError, "invalid color '%s'", s);
            }
            if (n == 4) {
                out->r = d[0] * 17 / 255.0;
                out->g = d[1] * 17 / 255.0;
                out->b = d[2] * 17 / 255.0;
            } else {
                out->r = (d[0] * 16 + d[1]) / 255.0;
                out->g = (d[2] * 16 + d[3]) / 255.0;
                out->b = (d[4] * 16 + d[5]) / 255.0;
                if (n == 9) out->a = (d[6] * 16 + d[7]) / 255.0;
            }
            return true;
        }
        for (int i = 0; cssColors[i].name; i++) {
            if (strcmp(cssColors[i].name, s) == 0) {
                unsigned c = cssColors[i].rgb;
                out->r = ((c >> 16) & 255) / 255.0;
                out->g = ((c >> 8) & 255) / 255.0;
                out->b = (c & 255) / 255.0;
                return true;
            }
        }
        return vm_raise(vm.valueError, "unknown color '%s'", s);
    }
    if (IS_SEQ(v) && (AS_LIST(v)->items.count == 3 || AS_LIST(v)->items.count == 4)) {
        ValueArray* a = &AS_LIST(v)->items;
        double c[4] = {0, 0, 0, 255};
        for (int i = 0; i < a->count; i++) {
            if (!argNumber(a->values[i], "color", i + 1, &c[i])) return false;
        }
        out->r = c[0] / 255.0;
        out->g = c[1] / 255.0;
        out->b = c[2] / 255.0;
        out->a = (a->count == 4 && IS_FLOAT(a->values[3])) ? c[3] : c[3] / 255.0;
        return true;
    }
    return vm_raise(vm.typeError, "color must be a name, '#rrggbb' or [r, g, b(, a)]");
}

static void setBrush(uiDrawBrush* b, RGBA c) {
    memset(b, 0, sizeof *b);
    b->Type = uiDrawBrushTypeSolid;
    b->R = c.r;
    b->G = c.g;
    b->B = c.b;
    b->A = c.a;
}

static bool getPainter(Value v, uiAreaDrawParams** out) {
    if (!IS_INSTANCE(v) || AS_INSTANCE(v)->klass != painterClass || !AS_INSTANCE(v)->foreign)
        return vm_raise(vm.typeError, "expected a painter");
    PainterState* s = (PainterState*)AS_INSTANCE(v)->foreign;
    if (s->p == NULL) return vm_raise(vm.errorClass, "a painter can only be used inside on_draw");
    *out = s->p;
    return true;
}

/* fills/strokes the path according to fill=, stroke=/color=, width= */
static bool paintPath(uiAreaDrawParams* p, uiDrawPath* path, bool strokeDefault) {
    Value fillV = NIL_VAL, strokeV = NIL_VAL, v;
    getKwarg("fill", &fillV);
    if (getKwarg("stroke", &v)) strokeV = v;
    if (getKwarg("color", &v)) strokeV = v;
    double width = 1.0;
    if (getKwarg("width", &v) && !argNumber(v, "width", 0, &width)) return false;
    if (IS_NIL(fillV) && IS_NIL(strokeV)) {
        if (strokeDefault) strokeV = OBJ_VAL(cstr("black"));
        else fillV = OBJ_VAL(cstr("black"));
    }
    uiDrawBrush brush;
    RGBA c;
    if (!IS_NIL(fillV)) {
        if (!parseRGBA(fillV, &c)) return false;
        setBrush(&brush, c);
        uiDrawFill(p->Context, path, &brush);
    }
    if (!IS_NIL(strokeV)) {
        if (!parseRGBA(strokeV, &c)) return false;
        setBrush(&brush, c);
        uiDrawStrokeParams sp;
        memset(&sp, 0, sizeof sp);
        sp.Cap = uiDrawLineCapRound;
        sp.Join = uiDrawLineJoinRound;
        sp.Thickness = width;
        sp.MiterLimit = uiDrawDefaultMiterLimit;
        uiDrawStroke(p->Context, path, &brush, &sp);
    }
    return true;
}

static bool nums(Value* args, int from, int n, double* out) {
    for (int i = 0; i < n; i++)
        if (!argNumber(args[from + i], "draw", i + 1, &out[i])) return false;
    return true;
}

NATIVE(d_clear) {
    uiAreaDrawParams* p;
    if (!getPainter(args[0], &p)) return false;
    RGBA c = {1, 1, 1, 1};
    if (argc > 1 && !parseRGBA(args[1], &c)) return false;
    uiDrawPath* path = uiDrawNewPath(uiDrawFillModeWinding);
    uiDrawPathAddRectangle(path, 0, 0, p->AreaWidth, p->AreaHeight);
    uiDrawPathEnd(path);
    uiDrawBrush b;
    setBrush(&b, c);
    uiDrawFill(p->Context, path, &b);
    uiDrawFreePath(path);
    RETURN(NIL_VAL);
}

NATIVE(d_rect) {
    UNUSED;
    uiAreaDrawParams* p;
    double r[4];
    if (!getPainter(args[0], &p) || !nums(args, 1, 4, r)) return false;
    uiDrawPath* path = uiDrawNewPath(uiDrawFillModeWinding);
    uiDrawPathAddRectangle(path, r[0], r[1], r[2], r[3]);
    uiDrawPathEnd(path);
    bool ok = paintPath(p, path, false);
    uiDrawFreePath(path);
    if (!ok) return false;
    RETURN(NIL_VAL);
}

NATIVE(d_line) {
    UNUSED;
    uiAreaDrawParams* p;
    double r[4];
    if (!getPainter(args[0], &p) || !nums(args, 1, 4, r)) return false;
    uiDrawPath* path = uiDrawNewPath(uiDrawFillModeWinding);
    uiDrawPathNewFigure(path, r[0], r[1]);
    uiDrawPathLineTo(path, r[2], r[3]);
    uiDrawPathEnd(path);
    bool ok = paintPath(p, path, true);
    uiDrawFreePath(path);
    if (!ok) return false;
    RETURN(NIL_VAL);
}

NATIVE(d_circle) {
    UNUSED;
    uiAreaDrawParams* p;
    double r[3];
    if (!getPainter(args[0], &p) || !nums(args, 1, 3, r)) return false;
    uiDrawPath* path = uiDrawNewPath(uiDrawFillModeWinding);
    uiDrawPathNewFigureWithArc(path, r[0], r[1], r[2], 0, 2 * M_PI, 0);
    uiDrawPathCloseFigure(path);
    uiDrawPathEnd(path);
    bool ok = paintPath(p, path, false);
    uiDrawFreePath(path);
    if (!ok) return false;
    RETURN(NIL_VAL);
}

/* painter.polygon([[x, y], ...], fill=, stroke=) ; closed=false draws a polyline */
NATIVE(d_polygon) {
    UNUSED;
    uiAreaDrawParams* p;
    if (!getPainter(args[0], &p)) return false;
    if (!IS_SEQ(args[1])) return vm_raise(vm.typeError, "points must be a list of [x, y]");
    ObjList* pts = AS_LIST(args[1]);
    if (pts->items.count < 2) RETURN(NIL_VAL);
    bool closed = kwBool("closed", true);
    uiDrawPath* path = uiDrawNewPath(uiDrawFillModeWinding);
    for (int i = 0; i < pts->items.count; i++) {
        Value pt = pts->items.values[i];
        double xy[2];
        if (!IS_SEQ(pt) || AS_LIST(pt)->items.count != 2 ||
            !argNumber(AS_LIST(pt)->items.values[0], "x", 1, &xy[0]) ||
            !argNumber(AS_LIST(pt)->items.values[1], "y", 2, &xy[1])) {
            uiDrawFreePath(path);
            if (IS_NIL(vm.exception)) vm_raise(vm.typeError, "points must be a list of [x, y]");
            return false;
        }
        if (i == 0) uiDrawPathNewFigure(path, xy[0], xy[1]);
        else uiDrawPathLineTo(path, xy[0], xy[1]);
    }
    if (closed) uiDrawPathCloseFigure(path);
    uiDrawPathEnd(path);
    bool ok = paintPath(p, path, !closed);
    uiDrawFreePath(path);
    if (!ok) return false;
    RETURN(NIL_VAL);
}

static uiDrawTextLayout* makeLayout(const char* text, RGBA* color, double size, bool bold, const char* family) {
    uiAttributedString* as = uiNewAttributedString(text);
    if (color) uiAttributedStringSetAttribute(as, uiNewColorAttribute(color->r, color->g, color->b, color->a), 0, strlen(text));
    uiFontDescriptor fd;
    memset(&fd, 0, sizeof fd);
    fd.Family = (char*)family;
    fd.Size = size;
    fd.Weight = bold ? uiTextWeightBold : uiTextWeightNormal;
    fd.Italic = uiTextItalicNormal;
    fd.Stretch = uiTextStretchNormal;
    uiDrawTextLayoutParams lp;
    memset(&lp, 0, sizeof lp);
    lp.String = as;
    lp.DefaultFont = &fd;
    lp.Width = -1;
    lp.Align = uiDrawTextAlignLeft;
    uiDrawTextLayout* tl = uiDrawNewTextLayout(&lp);
    uiFreeAttributedString(as);
    return tl;
}

static bool textOptions(double* size, bool* bold, const char** family) {
    Value v;
    *size = 12;
    if (getKwarg("size", &v) && !argNumber(v, "size", 0, size)) return false;
    *bold = kwBool("bold", false);
    return kwString("font", "sans-serif", family);
}

NATIVE(d_text) {
    UNUSED;
    uiAreaDrawParams* p;
    double xy[2];
    if (!getPainter(args[0], &p) || !nums(args, 1, 2, xy)) return false;
    ObjString* s = vm_toString(args[3]);
    if (!s) return false;
    RGBA c = {0, 0, 0, 1};
    Value v;
    if (getKwarg("color", &v) && !parseRGBA(v, &c)) return false;
    double size;
    bool bold;
    const char* family;
    if (!textOptions(&size, &bold, &family)) return false;
    uiDrawTextLayout* tl = makeLayout(s->chars, &c, size, bold, family);
    uiDrawText(p->Context, tl, xy[0], xy[1]);
    uiDrawFreeTextLayout(tl);
    RETURN(NIL_VAL);
}

NATIVE(d_text_size) {
    UNUSED;
    uiAreaDrawParams* p;
    if (!getPainter(args[0], &p)) return false;
    ObjString* s = vm_toString(args[1]);
    if (!s) return false;
    double size;
    bool bold;
    const char* family;
    if (!textOptions(&size, &bold, &family)) return false;
    uiDrawTextLayout* tl = makeLayout(s->chars, NULL, size, bold, family);
    double w, h;
    uiDrawTextLayoutExtents(tl, &w, &h);
    uiDrawFreeTextLayout(tl);
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    listAppend(l, FLOAT_VAL(w));
    listAppend(l, FLOAT_VAL(h));
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

NATIVE(p_painter_width) {
    UNUSED;
    uiAreaDrawParams* p;
    if (!getPainter(args[0], &p)) return false;
    RETURN(FLOAT_VAL(p->AreaWidth));
}

NATIVE(p_painter_height) {
    UNUSED;
    uiAreaDrawParams* p;
    if (!getPainter(args[0], &p)) return false;
    RETURN(FLOAT_VAL(p->AreaHeight));
}

static Widget* areaWidget(uiAreaHandler* ah) { return (Widget*)ah; }

static void cbDraw(uiAreaHandler* ah, uiArea* a, uiAreaDrawParams* p) {
    (void)a;
    Widget* w = areaWidget(ah);
    if (guiFailed || w->dead) return;
    Value painter;
    if (!vm_call(OBJ_VAL(painterClass), 0, NULL, &painter)) {
        guiFailed = true;
        if (guiRunning) uiQuit();
        return;
    }
    vm_pushRoot(painter);
    PainterState* st = (PainterState*)malloc(sizeof(PainterState));
    st->p = p;
    AS_INSTANCE(painter)->foreign = st;
    AS_INSTANCE(painter)->foreignFree = painterFree;
    Value r;
    fire(w, "on_draw", 1, &painter, &r);
    st->p = NULL;   /* invalid after this callback */
    vm_popRoot();
}

static void setBoolField(ObjInstance* in, const char* name, bool v) { setField(in, name, BOOL_VAL(v)); }

static void cbMouse(uiAreaHandler* ah, uiArea* a, uiAreaMouseEvent* e) {
    (void)a;
    Widget* w = areaWidget(ah);
    if (guiFailed || w->dead || IS_NIL(getField(w->self, "on_mouse"))) return;
    ObjInstance* ev = newInstance(mouseEventClass);
    vm_pushRoot(OBJ_VAL(ev));
    setField(ev, "x", FLOAT_VAL(e->X));
    setField(ev, "y", FLOAT_VAL(e->Y));
    const char* type = e->Down ? "down" : e->Up ? "up" : "move";
    setField(ev, "type", OBJ_VAL(cstr(type)));
    setField(ev, "button", INT_VAL(e->Down ? e->Down : e->Up));
    setField(ev, "clicks", INT_VAL(e->Count));
    setBoolField(ev, "held", (e->Held1To64 & 1) != 0);
    setBoolField(ev, "ctrl", (e->Modifiers & uiModifierCtrl) != 0);
    setBoolField(ev, "alt", (e->Modifiers & uiModifierAlt) != 0);
    setBoolField(ev, "shift", (e->Modifiers & uiModifierShift) != 0);
    Value v = OBJ_VAL(ev), r;
    fire(w, "on_mouse", 1, &v, &r);
    vm_popRoot();
}

static void cbCrossed(uiAreaHandler* ah, uiArea* a, int left) { (void)ah; (void)a; (void)left; }
static void cbDragBroken(uiAreaHandler* ah, uiArea* a) { (void)ah; (void)a; }

static const char* extKeyName(uiExtKey k) {
    static const char* names[] = {
        NULL, "escape", "insert", "delete", "home", "end", "pageup", "pagedown", "up", "down",
        "left", "right", "f1", "f2", "f3", "f4", "f5", "f6", "f7", "f8", "f9", "f10", "f11", "f12",
        "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", ".", "enter", "+", "-", "*", "/",
    };
    if ((int)k > 0 && (size_t)k < sizeof names / sizeof names[0]) return names[k];
    return NULL;
}

static const char* modifierName(uiModifiers m) {
    switch (m) {
        case uiModifierCtrl: return "ctrl";
        case uiModifierAlt: return "alt";
        case uiModifierShift: return "shift";
        case uiModifierSuper: return "super";
        default: return NULL;
    }
}

static int cbKey(uiAreaHandler* ah, uiArea* a, uiAreaKeyEvent* e) {
    (void)a;
    Widget* w = areaWidget(ah);
    if (guiFailed || w->dead || IS_NIL(getField(w->self, "on_key"))) return 0;
    char buf[8];
    const char* name = NULL;
    if (e->Key) {
        if (e->Key == ' ') name = "space";
        else if (e->Key == '\n' || e->Key == '\r') name = "enter";
        else if (e->Key == '\t') name = "tab";
        else if (e->Key == '\b' || e->Key == 127) name = "backspace";
        else {
            buf[0] = e->Key;
            buf[1] = '\0';
            name = buf;
        }
    } else if (e->ExtKey) {
        name = extKeyName(e->ExtKey);
    } else if (e->Modifier) {
        name = modifierName(e->Modifier);
    }
    if (!name) return 0;
    ObjInstance* ev = newInstance(keyEventClass);
    vm_pushRoot(OBJ_VAL(ev));
    setField(ev, "key", OBJ_VAL(cstr(name)));
    setBoolField(ev, "up", e->Up != 0);
    setBoolField(ev, "ctrl", (e->Modifiers & uiModifierCtrl) != 0);
    setBoolField(ev, "alt", (e->Modifiers & uiModifierAlt) != 0);
    setBoolField(ev, "shift", (e->Modifiers & uiModifierShift) != 0);
    Value v = OBJ_VAL(ev), r;
    fire(w, "on_key", 1, &v, &r);
    vm_popRoot();
    return !isFalsey(r);   /* handler returns true when it consumed the key */
}

NATIVE(w_canvas) {
    UNUSED;
    if (!ensureInit()) return false;
    Widget* w = newWidget(SELF, W_CANVAS, NULL);
    w->ah.Draw = cbDraw;
    w->ah.MouseEvent = cbMouse;
    w->ah.MouseCrossed = cbCrossed;
    w->ah.DragBroken = cbDragBroken;
    w->ah.KeyEvent = cbKey;
    w->handle = uiNewArea(&w->ah);
    const char* cbs[] = {"on_draw", "on_mouse", "on_key", NULL};
    storeCallbacks(SELF, cbs);
    RETURN(NIL_VAL);
}

NATIVE(m_canvas_redraw) {
    UNUSED;
    Widget* w;
    if (!getKind(args[0], W_CANVAS, &w)) return false;
    uiAreaQueueRedrawAll((uiArea*)w->handle);
    RETURN(NIL_VAL);
}

/* ------------------------------------------------------------------ */
/* module functions                                                    */
/* ------------------------------------------------------------------ */

NATIVE(g_run) {
    UNUSED;
    if (!ensureInit()) return false;
    if (guiRunning) return vm_raise(vm.errorClass, "gui.run() is already running");
    Value wl = moduleList("_windows");
    if (IS_LIST(wl)) {
        ObjList* l = AS_LIST(wl);
        for (int i = 0; i < l->items.count; i++) {
            Widget* w = (Widget*)AS_INSTANCE(l->items.values[i])->foreign;
            if (w->autoShow) {
                w->autoShow = false;
                uiControlShow(CTRL(w));
            }
        }
    }
    if (liveWindows() == 0) RETURN(NIL_VAL);
    guiRunning = true;
    uiMain();
    guiRunning = false;
    if (takeFailure()) return false;
    RETURN(NIL_VAL);
}

NATIVE(g_quit) {
    UNUSED;
    if (guiRunning) uiQuit();
    RETURN(NIL_VAL);
}

/* gui.update(): process pending events without blocking; returns false once all windows are closed */
NATIVE(g_update) {
    UNUSED;
    if (!ensureInit()) return false;
    Value wl = moduleList("_windows");
    if (IS_LIST(wl)) {
        ObjList* l = AS_LIST(wl);
        for (int i = 0; i < l->items.count; i++) {
            Widget* w = (Widget*)AS_INSTANCE(l->items.values[i])->foreign;
            if (w->autoShow) {
                w->autoShow = false;
                uiControlShow(CTRL(w));
            }
        }
    }
    while (uiMainStep(0)) {
        if (guiFailed) break;
    }
    if (takeFailure()) return false;
    RETURN(BOOL_VAL(liveWindows() > 0));
}

typedef struct {
    Value fn;     /* kept alive through the module's _keep list */
    bool once;
} Timer;

static int cbTimer(void* d) {
    Timer* t = (Timer*)d;
    bool again = false;
    if (!guiFailed) {
        Value r;
        if (!vm_call(t->fn, 0, NULL, &r)) {
            guiFailed = true;
            if (guiRunning) uiQuit();
        } else {
            again = !t->once && !isFalsey(r);
        }
    }
    if (!again) {
        Value keep = moduleList("_keep");
        if (IS_LIST(keep)) listRemoveIdentical(AS_LIST(keep), t->fn);
        free(t);
    }
    return again ? 1 : 0;
}

static bool addTimer(Value fn, int ms, bool once) {
    if (!ensureInit()) return false;
    Value keep = moduleList("_keep");
    if (IS_LIST(keep)) listAppend(AS_LIST(keep), fn);
    Timer* t = (Timer*)malloc(sizeof(Timer));
    t->fn = fn;
    t->once = once;
    uiTimer(ms, cbTimer, t);
    return true;
}

/* gui.timer(ms, fn): calls fn every ms milliseconds while it returns a truthy value */
NATIVE(g_timer) {
    UNUSED;
    int64_t ms;
    if (!argInt(args[0], "timer", 1, &ms)) return false;
    if (ms < 1) ms = 1;
    if (!addTimer(args[1], (int)ms, false)) return false;
    RETURN(NIL_VAL);
}

/* gui.later(ms, fn): calls fn once after ms milliseconds */
NATIVE(g_later) {
    UNUSED;
    int64_t ms;
    if (!argInt(args[0], "later", 1, &ms)) return false;
    if (ms < 1) ms = 1;
    if (!addTimer(args[1], (int)ms, true)) return false;
    RETURN(NIL_VAL);
}

static bool dialogParent(uiWindow** out) {
    Value v;
    if (getKwarg("window", &v) && !IS_NIL(v)) {
        Widget* w;
        if (!getKind(v, W_WINDOW, &w)) return false;
        *out = (uiWindow*)w->handle;
        return true;
    }
    Value wl = moduleList("_windows");
    if (IS_LIST(wl) && AS_LIST(wl)->items.count > 0) {
        Widget* w = (Widget*)AS_INSTANCE(AS_LIST(wl)->items.values[0])->foreign;
        *out = (uiWindow*)w->handle;
        return true;
    }
    return vm_raise(vm.errorClass, "dialogs need an open Window");
}

static bool msgBox(int argc, Value* args, bool error) {
    if (!ensureInit()) return false;
    ObjString* text = vm_toString(args[0]);
    if (!text) return false;
    vm_pushRoot(OBJ_VAL(text));
    Value tv = OBJ_VAL(cstr(error ? "Error" : ""));
    optArg(argc, args, 1, "title", &tv);
    ObjString* title = vm_toString(tv);
    vm_popRoot();
    if (!title) return false;
    uiWindow* parent;
    if (!dialogParent(&parent)) return false;
    if (error) uiMsgBoxError(parent, title->chars, text->chars);
    else uiMsgBox(parent, title->chars, text->chars);
    return true;
}

NATIVE(g_message) { if (!msgBox(argc, args, false)) return false; RETURN(NIL_VAL); }
NATIVE(g_error) { if (!msgBox(argc, args, true)) return false; RETURN(NIL_VAL); }

static bool fileDialog(char* (*fn)(uiWindow*), Value* result) {
    if (!ensureInit()) return false;
    uiWindow* parent;
    if (!dialogParent(&parent)) return false;
    char* path = fn(parent);
    if (!path) {
        *result = NIL_VAL;
        return true;
    }
    *result = takeText(path);
    return true;
}

NATIVE(g_open_file) { UNUSED; return fileDialog(uiOpenFile, result); }
NATIVE(g_open_folder) { UNUSED; return fileDialog(uiOpenFolder, result); }
NATIVE(g_save_file) { UNUSED; return fileDialog(uiSaveFile, result); }

/* ------------------------------------------------------------------ */
/* registration                                                        */
/* ------------------------------------------------------------------ */

static ObjClass* widgetClass(Table* g, const char* name, ObjClass* super, NativeFn init, int maxArgs) {
    ObjClass* k = defineNativeClass(g, name, super);
    if (init) defineNative(&k->methods, "__init__", init, 1, maxArgs);
    return k;
}

static ObjModule* initGui(void) {
    ObjString* name = cstr("gui");
    vm_push(OBJ_VAL(name));
    ObjModule* m = newModule(name, name);
    vm_push(OBJ_VAL(m));
    guiModule = m;
    vm_addObjRoot((Obj**)&guiModule);
    Table* g = &m->globals;

    defineValue(g, "_windows", OBJ_VAL(newList()));
    defineValue(g, "_menus", OBJ_VAL(newList()));
    defineValue(g, "_keep", OBJ_VAL(newList()));

    controlClass = widgetClass(g, "Control", NULL, NULL, 1);
    defineProperty(controlClass, "enabled", p_enabled_get, p_enabled_set);
    defineProperty(controlClass, "visible", p_visible_get, p_visible_set);
    defineNative(&controlClass->methods, "show", m_show, 1, 1);
    defineNative(&controlClass->methods, "hide", m_hide, 1, 1);

    windowClass = widgetClass(g, "Window", controlClass, w_window, 4);
    defineProperty(windowClass, "title", p_text_get, p_text_set);
    defineProperty(windowClass, "child", p_child_get, p_child_set);
    defineProperty(windowClass, "size", p_size_get, p_size_set);
    defineProperty(windowClass, "margined", p_margined_get, p_margined_set);
    defineProperty(windowClass, "fullscreen", p_fullscreen_get, p_fullscreen_set);
    defineProperty(windowClass, "borderless", p_borderless_get, p_borderless_set);
    defineProperty(windowClass, "resizable", p_resizable_get, p_resizable_set);
    defineNative(&windowClass->methods, "close", m_window_close, 1, 1);

    buttonClass = widgetClass(g, "Button", controlClass, w_button, 3);
    defineProperty(buttonClass, "text", p_text_get, p_text_set);

    labelClass = widgetClass(g, "Label", controlClass, w_label, 2);
    defineProperty(labelClass, "text", p_text_get, p_text_set);

    entryClass = widgetClass(g, "Entry", controlClass, w_entry, 2);
    defineProperty(entryClass, "text", p_text_get, p_text_set);
    defineProperty(entryClass, "read_only", p_readonly_get, p_readonly_set);

    textAreaClass = widgetClass(g, "TextArea", controlClass, w_textarea, 2);
    defineProperty(textAreaClass, "text", p_text_get, p_text_set);
    defineProperty(textAreaClass, "read_only", p_readonly_get, p_readonly_set);
    defineNative(&textAreaClass->methods, "append", m_textarea_append, 2, 2);

    checkboxClass = widgetClass(g, "Checkbox", controlClass, w_checkbox, 2);
    defineProperty(checkboxClass, "text", p_text_get, p_text_set);
    defineProperty(checkboxClass, "checked", p_checked_get, p_checked_set);

    vboxClass = widgetClass(g, "VBox", controlClass, w_vbox, -1);
    hboxClass = widgetClass(g, "HBox", controlClass, w_hbox, -1);
    ObjClass* boxes[] = {vboxClass, hboxClass};
    for (int i = 0; i < 2; i++) {
        defineNative(&boxes[i]->methods, "add", m_box_add, 2, 3);
        defineNative(&boxes[i]->methods, "remove", m_box_remove, 2, 2);
        defineProperty(boxes[i], "padded", p_padded_get, p_padded_set);
        defineProperty(boxes[i], "children", p_children_get, NULL);
    }

    groupClass = widgetClass(g, "Group", controlClass, w_group, 3);
    defineProperty(groupClass, "title", p_text_get, p_text_set);
    defineProperty(groupClass, "child", p_child_get, p_child_set);
    defineProperty(groupClass, "margined", p_margined_get, p_margined_set);

    tabsClass = widgetClass(g, "Tabs", controlClass, w_tabs, 1);
    defineNative(&tabsClass->methods, "add", m_tabs_add, 3, 4);
    defineProperty(tabsClass, "selected", p_selected_get, p_selected_set);

    sliderClass = widgetClass(g, "Slider", controlClass, w_slider, 4);
    defineProperty(sliderClass, "value", p_value_get, p_value_set);
    spinboxClass = widgetClass(g, "Spinbox", controlClass, w_spinbox, 4);
    defineProperty(spinboxClass, "value", p_value_get, p_value_set);
    progressClass = widgetClass(g, "ProgressBar", controlClass, w_progress, 2);
    defineProperty(progressClass, "value", p_value_get, p_value_set);

    comboClass = widgetClass(g, "Combobox", controlClass, w_combo, 2);
    defineProperty(comboClass, "selected", p_selected_get, p_selected_set);
    defineProperty(comboClass, "text", p_text_get, NULL);
    defineNative(&comboClass->methods, "add", m_combo_add, 2, 2);
    defineNative(&comboClass->methods, "clear", m_combo_clear, 1, 1);

    radioClass = widgetClass(g, "Radio", controlClass, w_radio, 2);
    defineProperty(radioClass, "selected", p_selected_get, p_selected_set);
    defineProperty(radioClass, "text", p_text_get, NULL);
    defineNative(&radioClass->methods, "add", m_combo_add, 2, 2);

    separatorClass = widgetClass(g, "Separator", controlClass, w_separator, 2);

    formClass = widgetClass(g, "Form", controlClass, w_form, 1);
    defineNative(&formClass->methods, "add", m_form_add, 3, 4);
    defineProperty(formClass, "padded", p_padded_get, p_padded_set);

    gridClass = widgetClass(g, "Grid", controlClass, w_grid, 1);
    defineNative(&gridClass->methods, "add", m_grid_add, 4, 6);
    defineProperty(gridClass, "padded", p_padded_get, p_padded_set);

    canvasClass = widgetClass(g, "Canvas", controlClass, w_canvas, 1);
    defineNative(&canvasClass->methods, "redraw", m_canvas_redraw, 1, 1);

    painterClass = widgetClass(g, "Painter", NULL, NULL, 1);
    defineNative(&painterClass->methods, "clear", d_clear, 1, 2);
    defineNative(&painterClass->methods, "rect", d_rect, 5, 5);
    defineNative(&painterClass->methods, "line", d_line, 5, 5);
    defineNative(&painterClass->methods, "circle", d_circle, 4, 4);
    defineNative(&painterClass->methods, "polygon", d_polygon, 2, 2);
    defineNative(&painterClass->methods, "text", d_text, 4, 4);
    defineNative(&painterClass->methods, "text_size", d_text_size, 2, 2);
    defineProperty(painterClass, "width", p_painter_width, NULL);
    defineProperty(painterClass, "height", p_painter_height, NULL);

    mouseEventClass = widgetClass(g, "MouseEvent", NULL, NULL, 1);
    keyEventClass = widgetClass(g, "KeyEvent", NULL, NULL, 1);

    menuClass = widgetClass(g, "Menu", NULL, w_menu, 2);
    defineNative(&menuClass->methods, "item", m_menu_item, 2, 3);
    defineNative(&menuClass->methods, "check_item", m_menu_check_item, 2, 3);
    defineNative(&menuClass->methods, "separator", m_menu_separator, 1, 1);
    defineNative(&menuClass->methods, "quit_item", m_menu_quit_item, 1, 1);
    defineNative(&menuClass->methods, "about_item", m_menu_about_item, 1, 2);
    defineNative(&menuClass->methods, "preferences_item", m_menu_prefs_item, 1, 2);
    menuItemClass = widgetClass(g, "MenuItem", NULL, NULL, 1);
    defineProperty(menuItemClass, "checked", p_checked_get, p_checked_set);
    defineProperty(menuItemClass, "enabled", NULL, p_enabled_set);

    defineNative(g, "run", g_run, 0, 0);
    defineNative(g, "quit", g_quit, 0, 0);
    defineNative(g, "update", g_update, 0, 0);
    defineNative(g, "timer", g_timer, 2, 2);
    defineNative(g, "later", g_later, 2, 2);
    defineNative(g, "message", g_message, 1, 2);
    defineNative(g, "error", g_error, 1, 2);
    defineNative(g, "open_file", g_open_file, 0, 0);
    defineNative(g, "open_folder", g_open_folder, 0, 0);
    defineNative(g, "save_file", g_save_file, 0, 0);

    vm_pop();
    vm_pop();
    return m;
}

#ifdef COPPER_GUI_PLUGIN
/* entry point looked up by gui_loader.c after dlopen() */
__attribute__((visibility("default"))) ObjModule* copper_gui_init(void) {
    uiOnShouldQuit(cbShouldQuit, NULL);
    return initGui();
}
#else
void registerGui(void) {
    uiOnShouldQuit(cbShouldQuit, NULL);
    registerNativeModule("gui", initGui);
}
#endif
