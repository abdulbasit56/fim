#!/usr/bin/env bash
# tests/run_tests.sh - automated tests for the File Integrity Monitor.
#
# Run from the project root:   make test      (or: bash tests/run_tests.sh)
# Save output for the report:  make test 2>&1 | tee docs/test_results.txt
#
# Every test works inside testdata/work/, which is wiped and recreated for
# each test, so baseline.db / fim.log in the project root are never touched
# and no file outside the project folder is ever modified.

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FIM="$ROOT/fim"
WORK="$ROOT/testdata/work"
PASS=0
FAIL=0

if [ ! -x "$FIM" ]; then
    echo "fim binary not found at $FIM - run 'make' first"
    exit 2
fi

pass() { echo "PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL  $1"; [ -n "$2" ] && echo "      -> $2"; FAIL=$((FAIL + 1)); }

# Fresh, empty work folder. We cd into it so baseline.db and fim.log are created there.
reset() {
    cd "$ROOT" || exit 2
    rm -rf "$WORK"
    mkdir -p "$WORK"
    cd "$WORK" || exit 2
}

# Create files f0.txt .. f(N-1).txt with mode 0644, and watch.txt listing them.
make_files() {
    local n=$1 i
    : > watch.txt
    for ((i = 0; i < n; i++)); do
        echo "sample file number $i" > "f$i.txt"
        chmod 644 "f$i.txt"
        echo "f$i.txt" >> watch.txt
    done
}

# Run fim: stdout -> out.txt, stderr -> err.txt, exit code -> RC
run() {
    "$FIM" "$@" > out.txt 2> err.txt
    RC=$?
}

# Alert lines from err.txt without the timestamp, sorted (thread order may differ)
alerts_sorted() { grep 'ALERT' err.txt | sed 's/^\[[^]]*\] //' | sort; }

echo "=============================================="
echo " File Integrity Monitor - automated tests"
echo " $(date '+%Y-%m-%d %H:%M:%S')   host: $(uname -sr)"
echo "=============================================="

# ---- 1: baseline then check, nothing changed ------------------------------
reset; make_files 3
run init watch.txt
run check watch.txt
if [ "$RC" -eq 0 ] && ! grep -q 'ALERT' err.txt; then
    pass "1  no changes -> exit 0, no alerts"
else
    fail "1  no changes -> exit 0, no alerts" "exit=$RC, stderr: $(head -c 200 err.txt)"
fi

# ---- 2: append text -> MODIFIED -------------------------------------------
reset; make_files 3
run init watch.txt
echo "extra line" >> f0.txt
run check watch.txt
if [ "$RC" -eq 1 ] && grep -q 'MODIFIED: f0.txt' err.txt; then
    pass "2  append to file -> MODIFIED alert, exit 1"
else
    fail "2  append to file -> MODIFIED alert, exit 1" "exit=$RC"
fi

# ---- 3: chmod 777 -> PERMISSIONS CHANGED 0644 -> 0777 ---------------------
reset; make_files 3
run init watch.txt
chmod 777 f1.txt
run check watch.txt
if [ "$RC" -eq 1 ] && grep -q 'PERMISSIONS CHANGED: f1.txt (0644 -> 0777)' err.txt; then
    pass "3  chmod 777 -> PERMISSIONS CHANGED (0644 -> 0777)"
else
    fail "3  chmod 777 -> PERMISSIONS CHANGED (0644 -> 0777)" \
         "exit=$RC (on WSL, run inside the Linux filesystem e.g. ~/, not /mnt/c)"
fi

# ---- 4: delete -> DELETED / MISSING, no crash -----------------------------
reset; make_files 3
run init watch.txt
rm f2.txt
run check watch.txt
if [ "$RC" -eq 1 ] && grep -q 'DELETED / MISSING: f2.txt' err.txt; then
    pass "4  deleted file -> DELETED / MISSING alert, no crash"
else
    fail "4  deleted file -> DELETED / MISSING alert, no crash" "exit=$RC"
fi

# ---- 5: replace file -> INODE CHANGED -------------------------------------
# Create the new file FIRST and mv it over the old one: the new file gets a
# fresh inode while the old one still exists, so the numbers must differ.
reset; make_files 3
run init watch.txt
echo "replacement content" > new.tmp
chmod 644 new.tmp
mv new.tmp f0.txt
run check watch.txt
if [ "$RC" -eq 1 ] && grep -q 'INODE CHANGED: f0.txt' err.txt; then
    pass "5  file replaced (mv over it) -> INODE CHANGED"
else
    fail "5  file replaced (mv over it) -> INODE CHANGED" "exit=$RC"
fi

# ---- 6 (edge): nonexistent path at init time ------------------------------
reset; make_files 3
echo "does_not_exist.txt" >> watch.txt
run init watch.txt
INIT_RC=$RC
INIT_WARN=$(grep -c 'warning' err.txt)
LINES=$(( $(wc -l < baseline.db) ))
run check watch.txt
if [ "$INIT_RC" -eq 0 ] && [ "$INIT_WARN" -ge 1 ] && [ "$LINES" -eq 3 ] && [ "$RC" -eq 0 ]; then
    pass "6  (edge) nonexistent path at init -> warning, skipped, no crash"
else
    fail "6  (edge) nonexistent path at init -> warning, skipped, no crash" \
         "init exit=$INIT_RC warnings=$INIT_WARN baseline lines=$LINES check exit=$RC"
fi

# ---- 7 (edge): empty list, blank lines, # comments, CRLF line ---------------
reset; make_files 3
printf '# only comments\n\n   \n# and blank lines\n' > empty.txt
run init empty.txt
E_INIT=$RC
run check empty.txt
E_CHECK=$RC
printf '# header comment\n\nf0.txt\n   \n# f1.txt is commented out\nf2.txt\r\n' > mixed.txt
run init mixed.txt
M_INIT=$RC
M_LINES=$(( $(wc -l < baseline.db) ))
run check mixed.txt
if [ "$E_INIT" -eq 0 ] && [ "$E_CHECK" -eq 0 ] && [ "$M_INIT" -eq 0 ] &&
   [ "$M_LINES" -eq 2 ] && [ "$RC" -eq 0 ]; then
    pass "7  (edge) empty list / blank lines / # comments handled"
else
    fail "7  (edge) empty list / blank lines / # comments handled" \
         "empty: init=$E_INIT check=$E_CHECK; mixed: init=$M_INIT lines=$M_LINES check=$RC"
fi

# ---- 8 (edge): check without baseline.db ----------------------------------
reset; make_files 2
run check watch.txt
if [ "$RC" -eq 2 ] && grep -q 'baseline.db' err.txt; then
    pass "8  (edge) no baseline.db -> clear error, exit 2"
else
    fail "8  (edge) no baseline.db -> clear error, exit 2" "exit=$RC"
fi

# ---- 9 (threads): -t 1 and -t 4 report the same alerts ---------------------
reset; make_files 20
run init watch.txt
echo "changed" >> f0.txt
echo "changed" >> f5.txt
echo "changed" >> f10.txt
chmod 600 f3.txt
chmod 755 f7.txt
rm f15.txt
echo "replacement" > new.tmp; chmod 644 new.tmp; mv new.tmp f12.txt
run check watch.txt -t 1
RC1=$RC; alerts_sorted > alerts_t1.txt
run check watch.txt -t 4
RC4=$RC; alerts_sorted > alerts_t4.txt
N1=$(( $(wc -l < alerts_t1.txt) ))
if [ "$RC1" -eq 1 ] && [ "$RC4" -eq 1 ] && [ "$N1" -ge 7 ] && cmp -s alerts_t1.txt alerts_t4.txt; then
    pass "9  (threads) -t 1 and -t 4 give the same $N1 alerts and exit code"
else
    fail "9  (threads) -t 1 and -t 4 give the same alerts and exit code" \
         "exit -t1=$RC1 -t4=$RC4, alerts -t1=$N1; diff: $(diff alerts_t1.txt alerts_t4.txt | head -3)"
fi

# ---- 10 (threads/mutex): 20 changes with -t 8, log lines well-formed --------
reset; make_files 20
run init watch.txt
for ((i = 0; i < 20; i++)); do echo "tampered" >> "f$i.txt"; done
rm -f fim.log
run check watch.txt -t 8
PATTERN='^\[[0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}:[0-9]{2}\] ALERT MODIFIED: f[0-9]+\.txt \(size [0-9]+ -> [0-9]+, mtime [0-9]+ -> [0-9]+\)$'
TOTAL=$(( $(wc -l < fim.log) ))
BAD=$(grep -cvE "$PATTERN" fim.log)
UNIQUE=$(grep -oE 'f[0-9]+\.txt' fim.log | sort -u | wc -l)
UNIQUE=$((UNIQUE))
if [ "$RC" -eq 1 ] && [ "$TOTAL" -eq 20 ] && [ "$BAD" -eq 0 ] && [ "$UNIQUE" -eq 20 ] &&
   grep -q 'Result: 20 change' out.txt; then
    pass "10 (threads/mutex) 20 alerts with -t 8, all log lines complete"
else
    fail "10 (threads/mutex) 20 alerts with -t 8, all log lines complete" \
         "exit=$RC lines=$TOTAL malformed=$BAD distinct files=$UNIQUE"
fi

# ---- 11 (edge/threads): -t 16 with 2 files; -t 0 / -t abc / -t 17 rejected --
reset; make_files 2
run init watch.txt
run check watch.txt -t 16
T16_RC=$RC
T16_OK=$(grep -c 'with 2 thread(s)' out.txt)
run check watch.txt -t 0
T0_RC=$RC
run check watch.txt -t abc
TABC_RC=$RC
TABC_USAGE=$(grep -c 'Usage' err.txt)
run check watch.txt -t 17
T17_RC=$RC
if [ "$T16_RC" -eq 0 ] && [ "$T16_OK" -eq 1 ] && [ "$T0_RC" -eq 2 ] &&
   [ "$TABC_RC" -eq 2 ] && [ "$TABC_USAGE" -ge 1 ] && [ "$T17_RC" -eq 2 ]; then
    pass "11 (edge) -t 16 uses only 2 threads; -t 0/abc/17 -> usage, exit 2"
else
    fail "11 (edge) -t 16 uses only 2 threads; -t 0/abc/17 -> usage, exit 2" \
         "-t16 exit=$T16_RC used2=$T16_OK; -t0=$T0_RC -tabc=$TABC_RC -t17=$T17_RC"
fi

# ---- summary ---------------------------------------------------------------
cd "$ROOT" || exit 2
rm -rf "$WORK"
echo "----------------------------------------------"
echo " Passed: $PASS   Failed: $FAIL   Total: $((PASS + FAIL))"
echo "----------------------------------------------"
[ "$FAIL" -eq 0 ]
