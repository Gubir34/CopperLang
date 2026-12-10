#!/usr/bin/env python3
"""Smoke test of the CopperLang firmware in Espressif's QEMU (qemu-system-xtensa from ESP-IDF's
tools, `idf_tools.py install qemu-xtensa`):

    idf.py build && cd build && python -m esptool --chip esp32 merge_bin --fill-flash-size 4MB \\
        -o flash.bin @flash_args && python ../qemu_test.py flash.bin [path/to/copper]

It types at the REPL and checks the answers: the language, imports, files in /fs, Ctrl-C,
input() and the machine module. Then, with a copper executable (the argument, COPPER_EXE or
the PATH), it boots the board again on a pseudo-terminal and works with it through
`copper board`: put, ls, get, run, reboot and rm."""
import os
import re
import select
import shutil
import subprocess
import sys
import tempfile
import time

CHECKS = [
    ("print(6 * 7, 'hello from the board')", "42 hello from the board"),
    ("import sys, os, math", ""),
    ("print(sys.platform, os.name, round(math.sqrt(2), 4))", "esp32 esp32 1.4142"),
    ("print(sum([i * i for i in range(10)]), {'a': 1} | {'b': 2})", "285 {'a': 1, 'b': 2}"),
    ("import collections, functools, json, re", ""),
    ("print(collections.Counter('hello').most_common(1), json.dumps([1, true]))", "[('l', 2)] [1, true]"),
    ("write_file('/fs/smoke.cppr', 'def twice(x):\\n    return 2 * x\\n')", ""),
    ("import smoke", ""),
    ("print(smoke.twice(21), 'smoke.cppr' in os.listdir('/fs'))", "42 true"),
    ("from machine import Pin, PWM", ""),
    ("print(Pin(2, Pin.OUT), PWM(4, freq=1000, duty=512))", "Pin(2) PWM(4, freq=1000, duty=512)"),
]


def qemu_command(flash):
    return ["qemu-system-xtensa", "-nographic", "-machine", "esp32", "-m", "4M",
            "-drive", "file=" + flash + ",if=mtd,format=raw",
            "-global", "driver=timer.esp32.timg,property=wdt_disable,value=true"]


class Qemu:
    def __init__(self, flash):
        self.p = subprocess.Popen(qemu_command(flash), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT)
        self.out = b""

    def read_until(self, token, seconds):
        end = time.time() + seconds
        while time.time() < end:
            r, _, _ = select.select([self.p.stdout], [], [], 0.1)
            if r:
                chunk = os.read(self.p.stdout.fileno(), 65536)
                if not chunk:
                    break
                self.out += chunk
                if self.out.endswith(token):
                    return True
        return False

    def type(self, text):
        for ch in text.encode():
            self.p.stdin.write(bytes([ch]))
            self.p.stdin.flush()
            time.sleep(0.002)

    def line(self, text, prompt=b">>> ", seconds=30):
        start = len(self.out)
        self.type(text + "\r")
        ok = self.read_until(prompt, seconds)
        reply = self.out[start:].decode("utf-8", "replace").replace("\r", "")
        lines = reply.split("\n")[1:]   # the echo of what was typed
        return ok, "\n".join(lines[:-1]).strip()

    def close(self):
        self.p.kill()


PROGRAM = """import board

def main():
    t0 = board.millis()
    board.delay(200)
    print("ran as", __name__, "and waited long enough:", board.millis() - t0 >= 200)
    try:
        board.pin_mode(9, board.OUTPUT)
    except ValueError as e:
        print("ValueError:", e)

if __name__ == "__main__":
    main()
"""
HELPER = "def triple(x):\n    return 3 * x\n"
MAIN = "import helper\nprint('main.cppr says', helper.triple(14))\n"


def board_checks(flash, copper):
    """copper board against the firmware, over a pseudo-terminal; returns the number of failures"""
    p = subprocess.Popen(qemu_command(flash) + ["-serial", "pty", "-monitor", "none"],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    work = tempfile.mkdtemp(prefix="copper_board_")
    failures = 0
    try:
        head = b""
        while b"/dev/" not in head or not head.endswith(b"\n"):
            head += p.stdout.read(1)
        pty = re.search(rb"(/dev/\S+)", head).group(1).decode()
        for name, text in [("program.cppr", PROGRAM), ("helper.cppr", HELPER), ("main.cppr", MAIN),
                           ("broken.cppr", "x = (1 +\n"), ("crash.cppr", "def f():\n    return 1 / 0\nf()\n")]:
            with open(os.path.join(work, name), "w") as f:
                f.write(text)

        def board(*args):
            r = subprocess.run([copper, "board", *args, "--port", pty], capture_output=True, text=True,
                               timeout=300, cwd=work)
            return (r.stdout + r.stderr).replace("\r", "").strip()

        deadline = time.time() + 90
        while board("ls").startswith("copper board:") and time.time() < deadline:
            time.sleep(1)
        expect = [
            (("put", "helper.cppr"), lambda out: out == "/fs/helper.cppr"),
            (("put", "main.cppr"), lambda out: out == "/fs/main.cppr"),
            (("ls",), lambda out: "helper.cppr" in out.split() and "main.cppr" in out.split()),
            (("get", "helper.cppr"), lambda out: out == HELPER.strip()),
            (("run", "program.cppr"), lambda out: out == "ran as __main__ and waited long enough: true\n"
                                                         "ValueError: pin_mode(): GPIO 9 is wired to the flash "
                                                         "chip on ESP32 modules: pick another pin"),
            (("run", "broken.cppr"), lambda out: "SyntaxError" in out and "broken.cppr" in out),
            (("run", "crash.cppr"), lambda out: 'File "crash.cppr", line 2, in f' in out and "ZeroDivisionError" in out),
            (("reboot",), lambda out: "main.cppr says 42" in out),
            (("rm", "main.cppr"), lambda out: out == ""),
            (("ls",), lambda out: "main.cppr" not in out.split()),
        ]
        for args, good in expect:
            out = board(*args)
            ok = good(out)
            failures += not ok
            print(("ok   " if ok else "FAIL ") + "copper board " + " ".join(args) +
                  ("" if ok else "\n     got: " + repr(out)))
    finally:
        p.kill()
        shutil.rmtree(work, ignore_errors=True)
    return failures


def main():
    flash = sys.argv[1] if len(sys.argv) > 1 else "build/flash.bin"
    copper = sys.argv[2] if len(sys.argv) > 2 else os.environ.get("COPPER_EXE") or shutil.which("copper")
    q = Qemu(flash)
    failures = 0
    try:
        if not q.read_until(b">>> ", 90):
            print("FAIL: no prompt after boot")
            return 1
        for command, expected in CHECKS:
            ok, reply = q.line(command)
            good = ok and reply == expected
            failures += not good
            print(("ok   " if good else "FAIL ") + command + ("" if good else "\n     got: " + repr(reply)))
        # Ctrl-C stops a running loop
        q.line("n = 0")
        q.line("while true:", b"... ")
        q.line("    n += 1", b"... ")
        q.type("\r")
        time.sleep(2)
        q.type("\x03")
        ok = q.read_until(b">>> ", 15)
        good = ok and b"KeyboardInterrupt" in q.out
        failures += not good
        print(("ok   " if good else "FAIL ") + "Ctrl-C stops a loop")
        ok, reply = q.line("print(n > 100)")
        good = ok and reply == "true"
        failures += not good
        print(("ok   " if good else "FAIL ") + "the REPL goes on after Ctrl-C")
        # input() echoes and returns the line
        q.type("name = input('name? ')\r")
        q.read_until(b"name? ", 10)
        q.line("copper")
        ok, reply = q.line("print('hello', name)")
        good = ok and reply == "hello copper"
        failures += not good
        print(("ok   " if good else "FAIL ") + "input()")
    finally:
        q.close()
    if copper:
        failures += board_checks(flash, copper)
    else:
        print("skipped copper board: no copper executable (give its path, or set COPPER_EXE)")
    print("all passed" if failures == 0 else str(failures) + " failed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
