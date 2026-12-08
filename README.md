# CopperLang

A small, Python-like programming language written in C, with a bytecode VM, a garbage
collector, a terminal UI library and native desktop widgets. Source files use the `.cppr`
extension.

```python
import gui

win = gui.Window("Hello", 320, 120)
label = gui.Label("Click the button")
def clicked():
    label.text = "Hello from CopperLang!"
win.child = gui.VBox(label, gui.Button("Click", on_click=clicked))
gui.run()
```

## Building

Requirements: a C11 compiler, CMake 3.13+ and (for the `gui` module on Linux) the GTK3
development files (`libgtk-3-dev` on Debian/Ubuntu, `gtk3-devel` on Fedora).

```sh
cmake -S . -B build -G Ninja      # or any generator
cmake --build build
cd build && ctest                 # run the test suite
```

* Windows (MSVC or MinGW) and macOS (Xcode command line tools) need nothing extra: the
  gui module uses Win32 / Cocoa directly.
* `-DCOPPER_GUI=OFF` builds without the gui module. If GTK3 is missing on Linux the
  module is skipped automatically, and `import gui` raises an `ImportError` explaining why.
* On Linux the gui module is a plugin (`libcopper_gui.so`, next to `copper` or in
  `lib/copper/` when installed) that is loaded on `import gui`: `copper` itself and the
  programs it builds only need GTK3 when they use the gui module. Programs built with
  `copper build` that import `gui` carry the plugin inside, so they stay a single file.

## Usage

```sh
copper                         # interactive REPL
copper script.cppr [args...]   # run a script
copper check script.cppr       # syntax check only
copper build script.cppr -o app   # standalone executable (bytecode embedded)
```

`copper build` compiles the script and every module it imports to bytecode and appends
it to a copy of the `copper` executable, so the result runs on machines without
CopperLang installed.

## The language

CopperLang follows Python closely: indentation blocks, dynamic typing, `def`/`class`,
`if/elif/else`, `while`/`for ... else`, `try/except/else/finally`, list/dict
comprehensions, slicing, f-strings with format specs, tuple
unpacking, `*args` and keyword arguments, default parameters, decorators, closures with
`nonlocal`/`global`, `match/case`, `assert`, `del`, `lambda x: x * 2` (also written `fn(x) => x * 2`), `f(*args)` spreading.

Classes support inheritance, `super()`, `@property` with setters and operator overloading
through dunder methods (`__add__`, `__eq__`, `__lt__`, `__len__`, `__getitem__`,
`__iter__`/`__next__`, `__call__`, `__str__`, ...).

`True/False/None` and `true/false/nil` are both accepted.

Differences from Python worth knowing: integers are 64-bit (overflow turns into float),
tuples are lists, there are no set literals or generator expressions yet.

### Standard modules

| module   | contents |
|----------|----------|
| `math`   | `sqrt`, trigonometry, `log`, `floor`/`ceil`, `gcd`, `factorial`, `pi`, `e`, `inf` ... |
| `time`   | `time`, `sleep`, `perf_counter`, `strftime`, `date` |
| `random` | `random`, `randint`, `uniform`, `choice`, `shuffle`, `sample`, `seed` |
| `os`     | `getenv`, `system`, `listdir`, `exists`, `mkdir`, `remove`, `join`, `args` |
| `json`   | `dumps(obj, indent=)`, `loads(text)` |
| `tui`    | terminal UI (below) |
| `gui`    | native desktop widgets (below) |

Built-in functions include `print`, `input`, `len`, `range`, `enumerate`, `zip`, `map`,
`filter`, `sorted`, `min`/`max`, `sum`, `isinstance`, `getattr`/`setattr`, `read_file`,
`write_file` and more.

Modules are plain `.cppr` files: `import helpers` loads `helpers.cppr` from the script's
directory, the current directory or `COPPER_PATH`; `import pkg.mod` loads `pkg/mod.cppr`.

## tui: terminal interfaces

Pure ANSI escape codes (no ncurses), works on Linux, macOS and Windows 10+ terminals.

```python
import tui

choice = tui.menu("Pick one", ["Apples", "Pears", "Plums"])      # index or nil
name = tui.input("Your name?", default="Copper")
if tui.confirm("Continue?"):
    langs = tui.select_many("Languages", ["C", "Python", "CopperLang"], checked=[2])
tui.message("Done!", title="Info")

print(tui.color("warning", "yellow", bold=true))
tui.table([["Ada", 36], ["Linus", 54]], header=["name", "age"])
for i in range(101):
    tui.progress(i, 100, label="loading")
```

For full-screen apps, `tui.run(fn)` switches to the alternate screen, puts the terminal
in raw mode and always restores it afterwards. `fn` receives a `Screen` with a
double-buffered canvas that only redraws changed cells:

```python
def app(scr):
    while true:
        scr.clear()
        scr.box(0, 0, scr.width(), scr.height(), title="Demo", style="round", fg="cyan")
        scr.write(2, 2, "press q to quit", fg="#ff8800", bold=true)
        scr.progress(2, 4, 30, 0.7)
        scr.render()
        if scr.key(timeout=0.1) == "q":
            return
tui.run(app)
```

Screen methods: `width()`, `height()`, `clear(bg=)`, `write(x, y, text, fg=, bg=, bold=,
underline=, reverse=, dim=, italic=)`, `center(y, text)`, `fill(x, y, w, h, ch)`,
`box(x, y, w, h, title=, style="single|double|round|heavy")`, `hline`, `vline`,
`progress(x, y, w, value)`, `cursor(x, y)` / `cursor(nil)`, `render()`, `key(timeout=)`.
Keys come back as names: `"up"`, `"enter"`, `"esc"`, `"ctrl+a"`, `"f5"`, `"a"`, `"ş"` ...
Colors are names (`"red"`, `"bright_blue"`, `"gray"`), 0-255 palette indexes or `"#rrggbb"`.

See `examples/tui_demo.cppr`.

## gui: native desktop widgets

Built on [libui-ng](https://github.com/libui-ng/libui-ng) (vendored in `third_party/`):
GTK3 on Linux, Win32 on Windows, Cocoa on macOS.

Widgets: `Window`, `Button`, `Label`, `Entry` (`password=`, `search=`), `TextArea`,
`Checkbox`, `VBox`/`HBox`, `Group`, `Tabs`, `Form`, `Grid`, `Slider`, `Spinbox`,
`ProgressBar`, `Combobox`, `Radio`, `Separator`, `Canvas`, `Menu`.

State is exposed as properties (`entry.text`, `slider.value`, `check.checked`,
`combo.selected`, `win.title`, `win.size`, `widget.enabled`, `widget.visible`), events as
callback attributes (`on_click`, `on_change`, `on_toggle`, `on_select`, `on_close`,
`on_draw`, `on_mouse`, `on_key`) that can be passed to the constructor or assigned later.
A callback may take the widget as its argument or no argument at all.

```python
import gui

menu = gui.Menu("File")          # menus must be created before the first window
menu.quit_item()

canvas = gui.Canvas()
points = []
def draw(p):
    p.clear("white")
    for x, y in points:
        p.circle(x, y, 5, fill="copper")
    p.text(10, 10, f"{len(points)} points", color="gray", size=14)
def mouse(e):
    if e.type == "down":
        points.append([e.x, e.y])
        canvas.redraw()
canvas.on_draw = draw
canvas.on_mouse = mouse

win = gui.Window("Canvas", 400, 300, child=canvas)
gui.run()                         # returns when the last window closes
```

Other functions: `gui.timer(ms, fn)` (repeats while `fn` returns true), `gui.later(ms, fn)`,
`gui.quit()`, `gui.update()` (non-blocking event processing for custom loops),
`gui.message(text, title)`, `gui.error(text, title)`, `gui.open_file()`,
`gui.save_file()`, `gui.open_folder()`.

Painter methods (inside `on_draw`): `clear(color)`, `rect(x, y, w, h, fill=, stroke=,
width=)`, `line(x1, y1, x2, y2, color=, width=)`, `circle(x, y, r, ...)`,
`polygon(points, closed=)`, `text(x, y, text, color=, size=, bold=, font=)`,
`text_size(text)`, and the `width`/`height` properties. Colors are names, `"#rgb"`,
`"#rrggbb(aa)"` or `[r, g, b(, a)]`.

An exception raised inside a callback stops the event loop and propagates out of
`gui.run()` with its traceback.

See `examples/gui_demo.cppr` (form, notes editor with file dialogs, paint canvas and an
animation).

## Project layout

```
src/            lexer, compiler, VM, GC, builtins, bundler, platform layer
src/modules/    stdlib (math, time, random, os, json), tui, gui
third_party/    libui-ng (MIT)
tests/          *.cppr scripts with expected *.out output (run by ctest)
examples/       demo programs
```

## Status

* Done: interpreter, REPL, standard library, tui, gui, `copper build` (bytecode bundles).
* Next: `copper build --native` (translate bytecode to C and compile it with the system C
  compiler), then an LLVM backend.

## License

MIT, see [LICENSE](LICENSE). The vendored libui-ng in `third_party/libui-ng` is also MIT
licensed (see its `LICENSE.md`).
