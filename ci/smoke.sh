#!/usr/bin/env bash
# Post-build smoke tests: standalone bundles and (optionally) the gui module.
set -euo pipefail
COPPER=""
for c in build/copper build/copper.exe build/Release/copper.exe; do
  if [ -f "$c" ]; then COPPER="$PWD/$c"; break; fi
done
[ -n "$COPPER" ] || { echo "copper executable not found"; exit 1; }
echo "using $COPPER"
"$COPPER" version

# copper build: the result must run from another directory
mkdir -p dist
"$COPPER" build --vm tests/basics.cppr -o dist/basics
(cd dist && ./basics > basics.txt) && head -3 dist/basics.txt

# every CI machine has a C compiler, so the automatic mode must produce native code
"$COPPER" build tests/basics.cppr -o dist/basics_native | tee dist/build.log
grep -q "(native" dist/build.log || { echo "expected a native build"; exit 1; }
(cd dist && ./basics_native > basics_native.txt) && cmp dist/basics.txt dist/basics_native.txt

# copper build --llvm, where clang is installed (and, on Windows, the MSVC environment is set up)
if [ "${LLVM_SMOKE:-0}" = "1" ] && command -v clang >/dev/null 2>&1; then
  "$COPPER" build --llvm tests/basics.cppr -o dist/basics_llvm | tee dist/build_llvm.log
  grep -q "(llvm" dist/build_llvm.log || { echo "expected an llvm build"; exit 1; }
  (cd dist && ./basics_llvm > basics_llvm.txt) && cmp dist/basics.txt dist/basics_llvm.txt
fi

if [ "${GUI_SMOKE:-0}" = "1" ]; then
  ${GUI_RUNNER:-} "$COPPER" ci/gui_smoke.cppr
  "$COPPER" build ci/gui_smoke.cppr -o dist/gui_smoke
  (cd dist && ${GUI_RUNNER:-} ./gui_smoke)
fi
echo "smoke tests passed"
