# Runs on an Android device (see android_tests.sh): every tests/*.cppr with the interpreter,
# its output compared with the .out file, as tests/run_test.cmake does.
d=$1
cd "$d/tests" || exit 1
export COPPER_EXE="$d/copper"
export TMPDIR="$d/tmp"
mkdir -p "$TMPDIR"
pass=0
fail=0
skip=0
for t in *.cppr; do
    n=${t%.cppr}
    case $n in gui_*) skip=$((skip + 1)); echo "skip $n: no gui module on Android"; continue ;; esac
    "$COPPER_EXE" "$t" > "$d/stdout.txt" 2> "$d/stderr.txt"     # stdout, then stderr
    status=$?
    cat "$d/stdout.txt" "$d/stderr.txt" | sed -e "s|$d/tests/||g" > "$d/actual.txt"
    if grep -q "SKIPPED: " "$d/actual.txt"; then
        skip=$((skip + 1))
        echo "skip $n: $(grep -m1 'SKIPPED: ' "$d/actual.txt")"
    elif cmp -s "$d/actual.txt" "$n.out"; then
        pass=$((pass + 1))
    else
        fail=$((fail + 1))
        echo "=== FAIL $n (exit status $status)"
        diff "$n.out" "$d/actual.txt" | head -60
        echo "--- the end of its stderr:"
        tail -12 "$d/stderr.txt"
    fi
done
echo "android: $pass passed, $fail failed, $skip skipped"
[ "$fail" -eq 0 ]
