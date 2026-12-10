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

## Install

Ready-made `copper` binaries for Linux (x86_64, arm64), macOS (Apple silicon and Intel),
Windows (x64) and Android (arm64, x86_64) are on the
[releases page](https://github.com/Gubir34/CopperLang/releases).

Linux, macOS and Android (in Termux):

```sh
curl -fsSL https://raw.githubusercontent.com/Gubir34/CopperLang/main/install.sh | sh
```

Windows, in PowerShell:

```powershell
irm https://raw.githubusercontent.com/Gubir34/CopperLang/main/install.ps1 | iex
```

* The scripts check the download against the release's `SHA256SUMS`, then put `copper` in
  `~/.copper/bin` (in Termux `$PREFIX/bin`; on Windows `%LOCALAPPDATA%\Programs\copper`,
  which they add to your PATH). `COPPER_VERSION=v0.1.0` installs a given release and
  `COPPER_INSTALL=dir` another folder.
* Android: install Termux (from F-Droid or its GitHub releases), run `pkg install curl`, then
  the line above. `copper build --native` there also needs `pkg install clang`; without a C
  compiler, `copper build` makes bytecode programs.
* By hand: unpack the archive for your system and put `copper` on your PATH (on Linux with
  `libcopper_gui.so` next to it). macOS quarantines a binary downloaded with a browser:
  `xattr -d com.apple.quarantine copper` lets it run.
* The gui module needs GTK3 on Linux (every desktop has it) and is not in the Android build.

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
* `ctest` runs every test with the interpreter and as programs made by `copper build --vm`,
  `--native` and, when clang is installed, `--llvm`. `-DCOPPER_NATIVE_TESTS=OFF` and
  `-DCOPPER_LLVM_TESTS=OFF` skip those runs (on Windows they are off by default outside a
  Visual Studio developer prompt).
* Android: in Termux, `pkg install clang cmake ninja git` and build as above; or cross-compile
  with the NDK: `-DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 -DCOPPER_GUI=OFF`.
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
copper build script.cppr       # standalone executable (see below)
copper build --target avr sketch.cppr   # firmware for a microcontroller (see Microcontrollers)
copper board run app.cppr --port COM3   # run on a board with the CopperLang firmware
copper install user/repo       # install a package (see Packages)
```

### copper build

`copper build` compiles the script and every module it imports and appends them to a copy
of the `copper` executable: the result is a single file that runs on machines without
CopperLang installed.

```sh
copper build app.cppr            # automatic: native code if a C compiler is installed, else --vm
copper build app.cppr --native   # translate to C and compile it (an error without a C compiler)
copper build app.cppr --llvm     # translate to LLVM IR and compile it with clang
copper build app.cppr --vm       # bytecode only, run by the VM
copper build app.cppr -o myapp   # output name (default: app, or app.exe on Windows)
```

* `--normal` is another name for the automatic mode.
* `--cc <compiler>` picks the C compiler. By default copper tries `$CC`, then `cc` (`cl` on
  Windows), `gcc` and `clang`. On Windows `cl` is found in a Visual Studio developer
  prompt; MinGW's `gcc` or `clang` work from any prompt when they are on `PATH`.
* `--emit-c <file.c>` and `--emit-llvm <file.ll>` also write out the generated C or LLVM IR.
* `--llvm` needs clang 15 or newer (`--cc` picks another clang). It makes the same kind of
  program as `--native`, at the same speed, without a C compiler: the IR goes straight to
  LLVM. On Windows run it in a Visual Studio developer prompt, where clang finds its linker.

With native code every function is translated to C: arithmetic and comparisons on ints and
floats, local variables, jumps, loops and calls between compiled functions become plain C,
and everything else (objects, strings, exceptions, imports) calls into the runtime. The C
compiler turns it into a shared library that is stored inside the executable and loaded when
it starts, so the program is still a single file and behaves exactly as under the interpreter:
same errors, same tracebacks, same garbage collector. The generated code needs no CopperLang
headers or libraries, only a C compiler.

Timings on a Linux x86-64 machine (each benchmark is a function, best of three runs):

| benchmark                                 | `--vm` | `--native` |
| ----------------------------------------- | -----: | ---------: |
| `fib(30)`, recursive calls                | 0.13 s |     0.04 s |
| `for` over `range(5000000)`, int math     | 0.29 s |     0.03 s |
| `while`, 3,000,000 iterations, float math | 0.16 s |    0.008 s |

Module-level variables are globals, looked up by name, so code at the top level of a file
gains less than code inside functions: as in Python, hot loops belong in functions.

## The language

CopperLang follows Python closely: indentation blocks, dynamic typing, `def`/`class`,
`if/elif/else`, `while`/`for ... else`, `try/except/else/finally`, `with` (context managers),
list/dict/set comprehensions, generators (`yield`, `yield from`, generator expressions),
slicing (also `xs[1:3] = ...` and `del xs[::2]`), f-strings with format specs, tuples, sets,
unpacking (`a, *rest = xs`, `[*a, *b]`, `{**a, **b}`), default, keyword-only (`def f(a, *, key)`)
and `*args`/`**kwargs` parameters, `f(*args, **kwargs)`, decorators, closures with
`nonlocal`/`global`, `match/case`, `assert`, `del`, `:=`, type annotations (not checked; a
function keeps them as text in `__annotations__`, next to `__doc__` and `__defaults__`, and
`inspect.signature` reads them), `lambda x: x * 2` (also written `fn(x) => x * 2`).

```python
def read_words(path):
    with open(path) as f:
        for line in f:
            yield from line.split()

counts = {}
for w in read_words("notes.txt"):
    counts[w] = counts.get(w, 0) + 1
top = sorted(counts.items(), key=lambda kv: -kv[1])[:3]
print(top, {len(w) for w in counts}, sum(n for _, n in top))
```

Classes support inheritance, `super()`, `@property` with setters, `@staticmethod`,
`@classmethod` and operator overloading through dunder methods (`__add__`, `__eq__`,
`__hash__`, `__lt__`, `__len__`, `__bool__`, `__getitem__`, `__iter__`/`__next__`,
`__call__`, `__str__`, `__format__`, `__getattr__`/`__setattr__`, `__enter__`/`__exit__`,
...). Instances whose class defines `__hash__` and `__eq__` work as dict keys and set members;
`a[1:2, ::3]` hands `slice` objects to `__getitem__`, and `@` calls `__matmul__`.

`True/False/None` and `true/false/nil` are both accepted.

Differences from Python worth knowing: integers are 64-bit (overflow turns into float),
sets keep insertion order, `map`/`filter`/`zip`/`enumerate` return lists, and there is no
`async`.

### Standard library

The standard library is built into the `copper` binary (and into programs made with
`copper build`), so `import` works without any files next to the script. Most modules
follow their Python namesakes:

| area | modules |
|------|---------|
| text | `re`, `string`, `textwrap`, `json`, `csv`, `base64`, `hashlib` (md5, sha1, sha2) |
| data | `collections` (`Counter`, `defaultdict`, `deque`, `namedtuple`, `ChainMap`), `dataclasses`, `heapq`, `bisect`, `copy` |
| functions | `itertools`, `functools` (`lru_cache`, `partial`, `reduce`, `cached_property`, ...), `operator`, `inspect` |
| numbers | `math`, `random`, `statistics`, `secrets` |
| time | `time`, `datetime` (`date`, `time`, `datetime`, `timedelta`, `timezone`, `strftime`/`strptime`) |
| files and system | `os` (with `os.path`, `os.environ`, `os.walk`, `os.stat`), `pathlib`, `shutil`, `glob`, `fnmatch`, `tempfile`, `sys`, `subprocess` |
| binary data | `struct`, `crc`, `binascii`, `serial` (see Talking to boards) |
| boards | `board` (Arduino-style API, simulated on a PC), `mcu` (the compiler), `boardctl` (`copper board`; see Microcontrollers) |
| network | `http` (requests-style client), `web` (Flask-style server), `socket`, `select` (see Web APIs) |
| AI | `llm` (Claude and OpenAI-compatible models, tools, streaming), `tensor`, `nn` (see the sections below) |
| other | `uuid`, `logging` |
| interfaces | `tui` (terminal UI), `gui` (native widgets), both described below |

```python
import re, json
from collections import Counter
from dataclasses import dataclass
from pathlib import Path

@dataclass(frozen=True)
class Hit:
    word: str
    count: int

text = Path("notes.txt").read_text()
counts = Counter(re.findall(r"\w+", text.lower()))
hits = [Hit(w, n) for w, n in counts.most_common(3)]
print(json.dumps([h.word for h in hits]), {hits[0]: "top"})
```

Things that differ from Python on purpose:

* There is no `bytes` type: byte data is a list of ints 0..255. `"ş".encode()` gives
  `[197, 159]`, `str(data, "utf-8")` decodes, and `hashlib`, `base64`, `os.urandom` and
  `secrets` take and return such lists (and accept `str`, as UTF-8).
* `json.dumps` writes what Python writes, except that `ensure_ascii` defaults to `False`, so
  non-ASCII text stays readable; pass `ensure_ascii=True` for Python's `\u` escapes.
* `itertools.groupby` yields lists, `OrderedDict` is `dict`, `os.name` is `"linux"`,
  `"macos"` or `"windows"`, and `type(x)` gives the type's name as a string.
* Annotations are not evaluated: `f.__annotations__` holds their source text, as in Python
  with `from __future__ import annotations`.

Built-in functions include `print`, `input`, `open`, `len`, `range`, `enumerate`, `zip`,
`map`, `filter`, `sorted`, `reversed`, `min`/`max`, `sum`, `any`/`all`, `next`, `iter`,
`tuple`, `set`, `divmod`, `pow`, `format`, `hash`, `isinstance`/`issubclass`,
`getattr`/`setattr`, `dir`, `vars`, `globals`, `exec`, `read_file`, `write_file` and more.
`exec(source)` runs code in the calling module; `exec(source, {"__name__": "__main__"})` runs
it in a namespace made from the dict, and a syntax error in it raises `SyntaxError`.

Your own modules are plain `.cppr` files: `import helpers` loads `helpers.cppr` and
`import pkg.mod` loads `pkg/mod.cppr` (or `pkg/mod/__init__.cppr`). They are looked up in
the importing file's directory, the main script's directory, the current directory, the
directories in `COPPER_PATH`, `copper_modules/` and `~/.copper/packages/` (see Packages);
`__import__(name)` and `importlib.import_module(name)` import by name at run time.

## Packages

`copper` installs CopperLang packages into `copper_modules/`, where `import` finds them:

```sh
copper init                          # copper.json (name, version, main, dependencies)
copper install user/repo             # from GitHub; also user/repo@v1.2 (tag, branch, commit)
copper install https://git.example.org/lib.git
copper install git+../local-repo@dev # a local git repository
copper install ../my-lib             # a local directory (copied)
copper install https://example.org/lib.tar.gz
copper install                       # everything copper.json lists, at copper.lock's commits
copper list | copper update [name] | copper remove name
copper install -g user/repo          # into ~/.copper/packages, for every project
```

A package is a directory of `.cppr` files with a `copper.json`; `import name` loads its
`__init__.cppr`, `name.cppr` or the file `"main"` names. Dependencies of packages are
installed next to them, and `copper.lock` records the exact commit of every git package,
so a fresh `copper install` gets the same code. Git sources need `git`, archives `curl` and
`tar` (all present on current Windows, macOS and Linux).

## Web APIs: a server framework and an HTTP client

`web` writes HTTP APIs in the style of Flask, on the built-in `socket` module; `http` calls
APIs in the style of requests (through the system's `curl`, so HTTPS just works).

```python
import web

app = web.App("shop")
items = {}

@app.get("/items/<int:id>")
def get_item(req, id):
    if id not in items:
        web.abort(404, "no such item")
    return items[id]                       # dicts and lists are sent as JSON

@app.post("/items")
def add_item(req):
    item = req.json                        # also req.args, req.form, req.headers, req.cookies
    items[len(items) + 1] = item
    return item, 201

app.run(port=8000)                         # app.test_client() calls it without a network
```

```python
import http

api = http.Session("https://api.example.com/v1", token="...", retries=3, timeout=10)
user = api.get("/users/42").json()
api.post("/upload", files={"photo": "cat.jpg"}, data={"title": "Cat"})
with http.get("https://example.com/stream", stream=True) as r:   # read as it arrives
    for event in r.iter_sse():                                     # server-sent events
        print(event["data"])
```

* `web`: routes with `<int:id>`, `<float:x>`, `<path:rest>` parameters, `@app.before_request`,
  `@app.after_request`, `@app.errorhandler(404)`, `app.static("/static", "public")`,
  `app.cors()`, cookies, chunked request bodies, keep-alive, JSON errors.
* `http`: `get`/`post`/`put`/`patch`/`delete` with `params`, `json`, `data`, `files`, `headers`,
  `auth=(user, password)`, `token=` (Bearer), `timeout`, `retries` (429/5xx and connection
  errors, honouring `Retry-After`), `stream=True`; `Session` keeps a base URL, headers and
  cookies. Header values never appear on curl's command line.
* `socket` (TCP and UDP, `create_server`, `create_connection`, timeouts, IPv6) and `select`
  are there for other protocols; `subprocess.Popen` talks to programs while they run.

## llm: Claude and other language models

`llm` talks to the Claude API and to any server with an OpenAI-compatible chat API (OpenAI,
Ollama, LM Studio, vLLM, llama.cpp, OpenRouter...), over plain HTTP with no SDK.

```python
import llm, serial

claude = llm.Claude()                     # claude-opus-5-5 unless model= says otherwise
print(claude.ask("Explain PWM in one sentence."))

for text in claude.stream("Write a haiku about solder."):
    print(text, end="")

board = serial.Serial("/dev/ttyUSB0", 115200, timeout=2)

@llm.tool
def read_sensor(pin: int) -> float:
    """Read the voltage on one of the board's analog pins.

    Args:
        pin: The pin number, 0-5.
    """
    board.write_line("READ " + str(pin))  # the board's firmware answers with the voltage
    return float(board.read_line())

print(claude.ask("Is pin 3 above 2.5 V?", tools=[read_sensor]))   # Claude calls it, then answers

chat = claude.chat(system="You are a terse embedded systems expert.")
chat.send("What is a watchdog timer?")
chat.send("And on the ESP32?")            # remembers the conversation

local = llm.Ollama("llama3.2")            # or llm.LMStudio(...), llm.OpenAI("model", base_url=...)
print(local.ask("Hello!"), local.embed("vectors for search"))
```

* Sign in for Claude with `ant auth login`, or set `ANTHROPIC_API_KEY` (also read:
  `ANTHROPIC_AUTH_TOKEN`, `ANTHROPIC_BASE_URL`, and `api_key=`/`base_url=` arguments).
  OpenAI-compatible servers use `OPENAI_API_KEY` and `OPENAI_BASE_URL`; local ones need no key.
* `ask` returns the text, `create` the whole reply (`Message`: `text`, `tool_calls`,
  `stop_reason`, `usage`, `model`, `content`). `schema={...}` (a JSON schema) returns parsed
  JSON, `llm.image("photo.jpg")` goes in a list prompt next to text.
* Tools take their name, description and parameter schema from the function's name,
  docstring (`Args:` section) and annotations; `ask`, `stream` and `chat` run the calls until
  the model answers. A tool's exception goes back to the model as an error result.
* Claude: `effort="low" | "medium" | "high" | "xhigh" | "max"` sets how hard the model thinks
  (the default model's default is `medium`), `thinking="summarized"` returns its reasoning in
  `Message.thinking`. Requests opt into server-side fallbacks: when a safety classifier declines
  one, the API re-runs it on another model (`Message.fell_back`); `fallbacks=nil` turns that off.
  If even that declines, `llm.RefusalError` is raised (`.category` says why).
* Errors are `llm.AuthenticationError`, `RateLimitError`, `OverloadedError`, ... (all
  `llm.APIError`, with `.status`, `.type` and `.request_id`); 429 and 5xx answers are retried
  with backoff first.

## tensor and nn: training models

`tensor` is a numpy-style n-dimensional array of 32-bit floats written in C: broadcasting,
`@`, reductions over axes, slicing and fancy indexing, reshaping, `conv2d`, `max_pool2d`,
`softmax`, random numbers and `save`/`load`. `nn` adds automatic differentiation, layers,
losses and optimizers on top of it, in the style of PyTorch.

```python
import tensor as T, nn

X = T.rand(500, 2) * 2 - 1                         # points in a square
labels = [int(x * y > 0) for x, y in X.tolist()]    # 1 in two of the quadrants

model = nn.Sequential(nn.Linear(2, 16), nn.ReLU(), nn.Linear(16, 2))
opt = nn.Adam(model.parameters(), lr=0.01)
for epoch in range(50):
    for xb, yb in nn.DataLoader(X, labels, batch_size=32):
        loss = nn.cross_entropy(model(xb), yb)
        opt.zero_grad()
        loss.backward()
        opt.step()
print(nn.accuracy(model(X), labels))                # 0.99 or so
model.save("quadrants.bin")                         # model.load(...) reads it back
```

* `tensor`: `T.tensor(nested_lists)`, `zeros`, `ones`, `full`, `arange`, `linspace`, `eye`,
  `rand`, `randn`, `randint`, `permutation`, `seed`; methods `sum`/`mean`/`max`/`min`/`argmax`
  (`axis=`, `keepdims=`), `reshape`, `transpose`, `T`, `squeeze`, `unsqueeze`, `broadcast_to`,
  `exp`, `log`, `sqrt`, `tanh`, `sigmoid`, `relu`, `gelu`, `clip`, `tolist`, `item`, in-place
  `add_`, `mul_`, `fill_`, `copy_`; functions `concatenate`, `stack`, `where`, `maximum`,
  `minimum`, `softmax`, `log_softmax`, `conv2d`, `max_pool2d`. Indexing gives a copy
  (`t[1:, ::2]`, `t[:, 0]`, `t[[3, 1, 2]]`); a 512x512 matrix product takes about 16 ms.
* `nn.Var` holds a tensor and records what is computed from it; `loss.backward()` fills the
  `.grad` of every parameter. Layers: `Linear` (its weight is `(in, out)`), `Conv2d`,
  `MaxPool2d`, `Embedding`, `LayerNorm`, `Dropout`, `Flatten`, `ReLU`, `LeakyReLU`, `GELU`,
  `Sigmoid`, `Tanh`, `Softmax`, `Sequential`; your own models subclass `nn.Module` and define
  `forward`. Losses: `mse_loss`, `l1_loss`, `cross_entropy`, `binary_cross_entropy`,
  `bce_with_logits`. Optimizers: `SGD` (momentum, weight decay), `Adam`, `AdamW`, and
  `clip_grad_norm`. `with nn.no_grad():` skips the bookkeeping for inference.
* `nn.to_sketch(model, "net")` writes a trained `Sequential` of `Linear` layers and activations
  as CopperLang for a microcontroller sketch: save it as `net.cppr` next to the sketch, which
  then does `import net` and calls `net.net_forward(inputs, outputs)` or `net.net_predict(inputs)`
  (see Microcontrollers). `nn.to_c(model, "net")` writes it as plain C for a C program instead:
  `net_forward(const float* in, float* out)`, with the weights in flash on AVR.

## Talking to boards: serial ports and binary data

`serial` talks to Arduino, ESP32 and other boards over their USB serial port (termios on
Linux/macOS, COM ports on Windows), in the style of pyserial; `struct` packs and unpacks
binary records as Python's does; `crc` and `binascii` add checksums and framing.

```python
import serial, struct, crc

port = serial.find("Arduino") or serial.find()        # USB vendor ids tell boards apart
with serial.Serial(port, 115200, timeout=1) as board:
    board.reset_board()                               # DTR pulse + bootloader wait
    board.write_line("READ")
    print(board.read_line())                          # "temp=21.5" from Serial.println
    frame = struct.pack("<BHf", 1, 500, 3.3)          # [1, 244, 1, 51, 51, 83, 64]
    frame += struct.pack("<H", crc.crc16_modbus(frame))
    board.write(crc.cobs_encode(frame) + [0])
```

* `serial.Serial(port, baudrate, timeout=, bytesize=, parity=, stopbits=, rtscts=, xonxoff=)`
  with `read(n)`, `readline()`, `read_until()`, `read_line()`/`write_line()` (text),
  `write()`, `in_waiting`, `dtr`/`rts`/`cts`/`dsr`, `flush()`, `reset_input_buffer()`;
  `serial.list_ports()` lists ports with their USB ids and a board guess.
* `struct`: `pack`, `unpack`, `unpack_from`, `pack_into`, `iter_unpack`, `calcsize`, `Struct`,
  every format character and byte order of Python's module (half floats included).
* `crc`: CRC-8/16/32/64 presets (`crc16_modbus`, `crc8_maxim`, `crc32`, ...), `crc(data, width,
  poly, ...)` for any other, `checksum8`, `xor8`, `nmea_checksum`, COBS `cobs_encode`/`cobs_decode`;
  `binascii`: `crc32`, `crc_hqx`, `hexlify`, `unhexlify`.

## Microcontrollers: CopperLang on the board

A sketch written for the `board` module runs on a PC, with the board simulated, and
`copper build --target` compiles it to C for the board itself: AVR boards (Arduino Uno and
Nano, ATmega328P) through avr-gcc, ESP32 through ESP-IDF, or `--target host` to run the
compiled program on this computer.

```python
from board import *

THRESHOLD = 600

def setup():
    pin_mode(LED_BUILTIN, OUTPUT)
    serial_begin(9600)

def loop():
    level = analog_read(A0)
    digital_write(LED_BUILTIN, HIGH if level > THRESHOLD else LOW)
    print(f"light: {level:4d} ({level * 100 // 1023}%)")
    delay(500)

run(setup, loop)        # on a PC: simulated (board.set_analog(A0, 700) changes the input)
```

```sh
copper light.cppr                                                  # simulate it here
copper build --target avr light.cppr --flash --port /dev/ttyUSB0   # 1.6 KB of flash
copper build --target esp32 light.cppr                             # an ESP-IDF project
```

A sketch that ends with `if __name__ == "__main__": run(setup, loop)` can also be imported by a
test bench, which sets the inputs and calls `loop()` itself; on the board the block always runs.

```python
import board
import light

board.realtime(false)        # delay() moves the simulated clock without waiting
light.setup()
for level in [100, 700, 300]:
    board.set_analog(board.A0, level)
    light.loop()
    assert board.pin(board.LED_BUILTIN) == (1 if level > light.THRESHOLD else 0)
```

* The subset: `int` and `float` (32-bit), `bool`, string literals, lists of numbers with a
  fixed size (`[0] * 8`, `[1.5, 2.5]`), functions whose types come from annotations, default
  values, assignments and calls, `if`/`elif`/`else`, `while`, `for` over `range()` or a list,
  `global`, `print` with f-strings and format specs, `math`, and `min`, `max`, `sum`, `abs`,
  `round`, `len`, `int`, `float`. `//`, `%` and `round` follow Python's rules, and the compiled
  program prints what the simulation prints, with one difference: a variable or a list that
  holds both ints and floats is a float on the board, so its ints print as `3.0`. Classes,
  dicts, building strings and exceptions are outside the subset; the compiler says so, with
  the line.
* `board`: `pin_mode`, `digital_write`, `digital_read`, `analog_read`, `analog_write` (PWM),
  `delay`, `delay_us`, `millis`, `micros`, `serial_begin`, `serial_available`, `serial_read`,
  `tone`, `random_int`, `map_range`, `clamp`, `stop`, and `HIGH`, `LOW`, `INPUT`, `OUTPUT`,
  `INPUT_PULLUP`, `LED_BUILTIN`, `A0` to `A5`. In the simulation, `set_input` (a pressed button
  wins over `INPUT_PULLUP`), `set_analog`, `feed_serial`, `pin`, `trace`, `realtime` and `reset`
  drive the inputs and show the outputs.
* Pin numbers are the board's own, and the compiler checks the constant ones: an Uno or a Nano
  has pins 0 to 19; on an ESP32, pins 6 to 11 belong to the flash chip, 34 to 39 are inputs
  without pull-ups, and `analog_read` takes 32 to 39 (`A0` is 36, `LED_BUILTIN` is 2). A sketch
  for an Uno usually needs other pin numbers on an ESP32.
* AVR builds need avr-gcc and avr-libc (`apt install gcc-avr avr-libc`, `brew install avr-gcc`,
  or the copy in the Arduino IDE) and avrdude for `--flash`; `print` sends through an
  interrupt-driven buffer, so it does not stall the sketch. ESP32 builds need ESP-IDF 5.
* A sketch can import the `.cppr` modules next to it (`import net`, `from net import f`): they
  are compiled with it into one namespace, so a name that two of them define is an error, and
  the module functions it never calls are left out. Global lists that are only read (indexed,
  looped over, printed) stay in flash on AVR boards.
* A model trained with `nn` runs in a sketch through `nn.to_sketch`: the same file runs in the
  simulation and on the board, where it gives the PC's answers. With the quadrant model from
  tensor and nn, this sketch takes 2.4 KB of flash and 285 bytes of RAM on an Uno, where an
  inference takes 1.2 ms:

```python
from board import *
import net                                   # net.cppr, written by nn.to_sketch(model, "net")

inputs = [0.0, 0.0]

def setup():
    pin_mode(LED_BUILTIN, OUTPUT)

def loop():
    inputs[0] = (analog_read(A0) - 512) / 512    # a joystick, from -1 to 1
    inputs[1] = (analog_read(A1) - 512) / 512
    digital_write(LED_BUILTIN, net.net_predict(inputs))
    delay(50)

run(setup, loop)
```

### The full CopperLang on an ESP32

`ports/esp32` builds the whole virtual machine, with the standard library, `tensor` and `nn`,
into an ESP32 firmware: a REPL on the serial console, files in flash, the `board` API on the
real pins and a `machine` module in the style of MicroPython. On boards with PSRAM
(ESP32-WROVER) programs get about 4 MB; without it, about 100 KB.

```sh
cd ports/esp32 && idf.py set-target esp32 && idf.py build flash monitor   # ESP-IDF 5
esptool.py --chip esp32 write_flash 0 copper-esp32.bin                    # or the CI artifact
```

```text
CopperLang 0.1.0 on an esp32 (2 cores), 4216 KB free (with PSRAM), files in /fs - Ctrl-D reboots
>>> from machine import Pin, PWM
>>> led = Pin(2, Pin.OUT)
>>> led.on()
>>> import tensor as T, nn          # train a small network on the board itself
```

* The REPL edits lines, takes multi-line blocks, stops a running program with Ctrl-C
  (`KeyboardInterrupt`) and reboots with Ctrl-D. `/fs` is a FAT file system in flash:
  `/fs/main.cppr` runs at boot, and `import` finds modules saved there.
  `idf.py -DCOPPER_MAIN=app.cppr build` builds a program into the firmware instead.
* `machine`: `Pin(n, Pin.OUT)` with `on`, `off`, `toggle`, `value`; `ADC(pin).read()`;
  `PWM(pin, freq, duty)`; `sleep_ms`, `ticks_ms`, `freq`, `reset`, `deepsleep`, `unique_id`,
  `mem_free`, `stack_free`. The `board` functions work as in the simulation.
* `copper board` works with such a board from a PC over its USB serial port:

```sh
copper board put main.cppr --port /dev/ttyUSB0     # copy to /fs (main.cppr runs at boot)
copper board run blink.cppr --port /dev/ttyUSB0    # run now, with the output here
copper board ls --port /dev/ttyUSB0                # also: get, rm, repl, reboot
```

  `run` sends the program to the board's memory and runs it there as the main program
  (`__name__ == "__main__"`), so nothing is written to the flash; Ctrl-C stops it. `reboot`
  shows what the board prints as it starts, the output of `main.cppr` among it. Pins 6 to 11
  (the flash chip) raise `ValueError`, as do output uses of the input-only pins 34 to 39.

## ffi: C libraries

`ffi` calls functions in shared libraries (`.so`, `.dll`, `.dylib`) directly, with no
compiler and no libffi: declare them with C prototypes, or call them undeclared and let
the argument values decide the types.

```python
import ffi

libm = ffi.load("m")                      # libm.so.6 / libSystem.dylib / msvcrt.dll
libm.cdef("double pow(double x, double y);")
print(libm.pow(2, 10))                    # 1024.0

libc = ffi.load("c")
libc.cdef("""
    int sprintf(char *buf, const char *fmt, ...);
    void qsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *));
""")
out = ffi.alloc(64)                       # memory C can write into
libc.sprintf(out, "%s has %d items", "cart", 3)
print(out.string())

@ffi.callback("int", ["const void*", "const void*"])
def by_value(a, b):                       # C calls back into CopperLang
    return ffi.read(a, "int") - ffi.read(b, "int")

Point = ffi.Struct("Point", [("x", "int"), ("y", "double"), ("name", "char", 16)])
p = Point(x=1, y=2.5, name="start")       # passes to C as a pointer
```

* `ffi.load(name)` takes a path or a short name (`"c"`, `"m"`, `"sqlite3"`, `"user32"`);
  `ffi.load()` is the running program. `lib.cdef(...)` declares functions (also variadic
  ones), `lib.func(name, restype, argtypes)` does the same without C syntax, and an
  undeclared `lib.name(...)` returns an `int`.
* Types: `void`, `bool`, `char`, `short`, `int`, `long`, `long long`, `int8_t`...`uint64_t`,
  `size_t`, `float`, `double`, any pointer (`void*`, `int*`, ...), and `char*`, which turns
  into a str (pass a `Buffer` where C writes the text). `ffi.typedef("handle_t", "void*")`
  adds names; common Windows ones (`HANDLE`, `DWORD`, ...) are there already.
* Pointers accept `nil`, ints (addresses), str (read-only), `Buffer`s from `ffi.alloc(n)` or
  `ffi.buffer(data)`, struct values and callbacks. `ffi.read`/`ffi.write` access memory at
  an address, `ffi.string(addr)` reads a C string, `ffi.errno()` gives `errno` after a call.
* Callbacks run on the calling thread, and a callback object must stay alive while C may
  call it; an exception raised in one comes out of the C call that ran it.
* Works on 64-bit x86 and ARM (Linux, macOS, Windows). Structs pass by pointer, not by value.

## python: Python packages

`python` runs the Python installed on the machine inside copper, so its packages (numpy,
requests, pandas, ...) work from CopperLang. Nothing is needed at build time: on first use
copper asks the `python3` on PATH (or `$COPPER_PYTHON`, a python executable or its shared
library) where its library and `sys.path` are, venvs included.

```python
from python import numpy as np, json

a = np.arange(12).reshape(3, 4)
print(a[:, 0], a[a > 6], (a @ a.T).sum())     # slicing, masks and operators as in Python
print(json.dumps({"ok": true}))

import python
python.exec("def twice(f, x):\n    return f(f(x))")
print(python.eval("twice")(lambda v: v * 3, 2))   # Python calling CopperLang: 18
```

* `None`, bools, ints, floats, strs and tuples come back as CopperLang values (ints past 64
  bits and numpy integers stay Python objects); everything else is a Python object you use
  directly: attributes, calls with keyword arguments, `[]`, slices, iteration, `len`, `in`,
  operators, comparisons, `with`, f-string formats.
* CopperLang values passed in are converted: lists, dicts and sets are copied, functions
  become Python callables. `python.to_copper(x)` converts Python lists/dicts/sets all the way
  down, `python.to_python(x)` makes a Python object of a CopperLang value, `python.bytes(x)`
  makes `bytes`.
* `python.import_module("a.b")` imports submodules, `python.eval`/`python.exec` run code,
  `python.available()` tells whether a usable Python was found.
* Python exceptions arrive as the matching CopperLang ones (`KeyError`, `ValueError`,
  `OSError`, ...) or as `python.PythonError`, with `python_type` and `python_traceback`.
* It needs a Python built with a shared library (`--enable-shared`): the python.org, Homebrew,
  Windows and most Linux distribution builds are.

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
src/            lexer, compiler, VM, GC, builtins, bundler, native code generator,
                platform layer
src/modules/    native modules (math, time, random, os, json, re, hashlib, subprocess, ffi,
                python, ...), tui, gui
src/stdlib/     standard library modules written in CopperLang (embedded at build time)
ports/esp32/    the virtual machine as an ESP32 firmware (ESP-IDF project)
third_party/    libui-ng (MIT)
tests/          *.cppr scripts with expected *.out output (run by ctest)
examples/       demo programs
```

## Status

* Done: interpreter, REPL, standard library, packages, ffi, the python bridge, tui, gui,
  web APIs, serial ports, `llm`, `tensor` and `nn`, `copper build` (bytecode bundles, and
  native code through the system C compiler or LLVM), firmware for AVR and ESP32 boards, and
  the full virtual machine on the ESP32.
* Next: faster native code through type specialization (unboxed ints and floats).

## License

MIT, see [LICENSE](LICENSE). The vendored libui-ng in `third_party/libui-ng` is also MIT
licensed (see its `LICENSE.md`).
