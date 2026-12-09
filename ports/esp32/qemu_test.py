#!/usr/bin/env python3
"""Smoke test of the CopperLang firmware in Espressif's QEMU (qemu-system-xtensa from ESP-IDF's
tools, `idf_tools.py install qemu-xtensa`):

    idf.py build && cd build && python -m esptool --chip esp32 merge_bin --fill-flash-size 4MB \\
        -o flash.bin @flash_args && python ../qemu_test.py flash.bin

It types at the REPL and checks the answers: the language, imports, files in /fs, Ctrl-C,
input() and the machine module."""
import os
import select
import subprocess
import sys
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


class Qemu:
    def __init__(self, flash):
        self.p = subprocess.Popen(["qemu-system-xtensa", "-nographic", "-machine", "esp32", "-m", "4M",
                                   "-drive", "file=" + flash + ",if=mtd,format=raw",
                                   "-global", "driver=timer.esp32.timg,property=wdt_disable,value=true"],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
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


def main():
    q = Qemu(sys.argv[1] if len(sys.argv) > 1 else "build/flash.bin")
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
    print("all passed" if failures == 0 else str(failures) + " failed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
