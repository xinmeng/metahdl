#!/usr/bin/env bash
# Regression test for the input file lookup in main() (src/mhdlc.cc), which
# relies on SearchFile() (src/Mfunc.cc). Every input file given on the command
# line must either be resolved and parsed, or make mhdlc report
# "**mhdlc:Can't find file ..." and exit with status 1.
#
# Usage: test/test_file_search.sh [path/to/mhdlc]    default: src/mhdlc
#
# The compiler runs on a copy of mhdl/ and ip/ in a temporary directory, so
# nothing is written into the source tree.

set -u

TEST_DIR=$(cd "$(dirname "$0")" && pwd)
MHDLC=${1:-$TEST_DIR/../src/mhdlc}

if [ ! -x "$MHDLC" ]; then
    echo "mhdlc is not executable: $MHDLC" >&2
    exit 1
fi
MHDLC=$(cd "$(dirname "$MHDLC")" && pwd)/$(basename "$MHDLC")
echo "mhdlc: $MHDLC"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/mhdlc_test.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
cp -R "$TEST_DIR/mhdl" "$TEST_DIR/ip" "$WORK/"
cd "$WORK"

passed=0
failed=0

ok() {
    echo "PASS  $1: $2"
    passed=$((passed + 1))
}

bad() {
    echo "FAIL  $1: $2 ($3)"
    failed=$((failed + 1))
}

# run <case> <file given to mhdlc>
run() {
    local name=$1 src=$2
    mkdir -p "$name.out"
    "$MHDLC" -verilog --macro-case-modifier -l"$WORK/$name.log" \
        -mb mhdl -ib ip -o "$name.out" "$src" > "$name.stdout" 2> "$name.stderr"
    rc=$?
}

# expect_exit <case> <expected exit status>
expect_exit() {
    if [ "$rc" -eq "$2" ]; then
        ok "$1" "exit status $2"
    else
        bad "$1" "exit status $2" "got $rc, stderr: $(head -n 1 "$1.stderr")"
    fi
}

# expect_stderr <case> <exact line expected on stderr>
expect_stderr() {
    if grep -q -x -F -- "$2" "$1.stderr"; then
        ok "$1" "stderr: $2"
    else
        bad "$1" "stderr: $2" "not found"
    fi
}

# expect_output <case> <file expected in the output directory>
expect_output() {
    if [ -s "$1.out/$2" ]; then
        ok "$1" "generates $2"
    else
        bad "$1" "generates $2" "missing or empty"
    fi
}

run relative_path mhdl/a.mhdl
expect_exit relative_path 0
expect_stderr relative_path "1/1 Parsing MHDL file:mhdl/a.mhdl"
expect_output relative_path a.v

run search_path a.mhdl
expect_exit search_path 0
expect_stderr search_path "1/1 Parsing MHDL file:mhdl/a.mhdl"
expect_output search_path a.v

run sv_file ip/one_hot_mux_2d.v
expect_exit sv_file 0
expect_stderr sv_file "1/1 Parsing SV file:ip/one_hot_mux_2d.v"

run missing no_such_file.mhdl
expect_exit missing 1
expect_stderr missing "**mhdlc:Can't find file 'no_such_file.mhdl'."

run missing_in_dir mhdl/no_such_file.mhdl
expect_exit missing_in_dir 1
expect_stderr missing_in_dir "**mhdlc:Can't find file 'mhdl/no_such_file.mhdl'."

echo "$passed passed, $failed failed"
[ "$failed" -eq 0 ]
