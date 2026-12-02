#!/bin/sh
# seamcheck test suite.
# Runs the verifier over every model in tests/models and checks the
# exit code plus the expected violation kind and entity.
# Usage: ./tests/run_tests.sh   (run from the project root, or via make test)

BIN="build/seamcheck"
PASS=0
FAIL=0

run_case() {
    name="$1"; model="$2"; want_exit="$3"; want_pat="$4"
    out=$("$BIN" "tests/models/$model" 2>&1)
    rc=$?
    if [ "$rc" != "$want_exit" ]; then
        echo "FAIL $name: exit $rc, want $want_exit"
        echo "$out" | sed 's/^/    /'
        FAIL=$((FAIL + 1))
        return
    fi
    if [ -n "$want_pat" ]; then
        if ! echo "$out" | grep -q "$want_pat"; then
            echo "FAIL $name: output lacks '$want_pat'"
            echo "$out" | sed 's/^/    /'
            FAIL=$((FAIL + 1))
            return
        fi
    fi
    echo "PASS $name"
    PASS=$((PASS + 1))
}

run_exact() {
    # like run_case, but the output must contain exactly one violation
    # line of the expected kind (guards against a model that is broken
    # in several ways at once and only happens to mention the right one)
    name="$1"; model="$2"; want_exit="$3"; want_pat="$4"
    out=$("$BIN" "tests/models/$model" 2>&1)
    rc=$?
    if [ "$rc" != "$want_exit" ]; then
        echo "FAIL $name: exit $rc, want $want_exit"
        echo "$out" | sed 's/^/    /'
        FAIL=$((FAIL + 1))
        return
    fi
    count=$(echo "$out" | grep -c "^\[[0-9]*\] $want_pat" || true)
    if [ "$count" != "1" ]; then
        echo "FAIL $name: want exactly 1 '$want_pat' violation, got $count"
        echo "$out" | sed 's/^/    /'
        FAIL=$((FAIL + 1))
        return
    fi
    echo "PASS $name"
    PASS=$((PASS + 1))
}

# (a) a clean design verifies
run_case "clean" clean.hfw 0 "CLEAN"

# (b) a register race is caught and named
run_exact "race" race.hfw 1 "RACE.*CTRL"

# (c) a missed interrupt is caught
run_exact "missed_irq" missed_irq.hfw 1 "IRQ_MISSED.*IRQ_DMA"

# (d) an unsynchronized clock-domain crossing is caught
run_exact "cdc" cdc.hfw 1 "CDC.*PERSTAT"

# (e) a broken boot-chain handoff is caught
run_exact "boot" boot.hfw 1 "BOOT_CHECK.*BOOT1"

# (f) a timing-window violation is caught
run_exact "window" window.hfw 1 "WINDOW.*CTRL"

# extras: the interrupt checker beyond the required set
run_exact "double_irq" double_irq.hfw 1 "IRQ_DOUBLE.*IRQ_TICK"
run_exact "ooo_irq" ooo_irq.hfw 1 "IRQ_ORDER.*IRQ_TICK"

# a malformed model must fail to parse (exit 2)
run_case "bad_model" bad.hfw 2 "unknown directive"

echo "seamcheck tests: $PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
