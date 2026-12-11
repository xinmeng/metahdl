#!/usr/bin/env bash
set -euo pipefail
BIN="$1"; TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/mb" "$TMP/out"
cat > "$TMP/mb/ok.sv" <<'EOF'
module ok(input logic clk);
endmodule
EOF
cat > "$TMP/mb/top.mhdl" <<'EOF'
input i;
output o;
assign o = i;
EOF

# All-SV input succeeds.
set +e
"$BIN" -mb "$TMP/mb" ok.sv >/dev/null 2>"$TMP/err1"
rc=$?
set -e
test "$rc" -eq 0

# MetaHDL input is compiled end-to-end since M1.
set +e
"$BIN" -mb "$TMP/mb" -o "$TMP/out" top.mhdl >/dev/null 2>"$TMP/err2"
rc=$?
set -e
test "$rc" -eq 0
test -f "$TMP/out/top.sv"
grep -q '^module top' "$TMP/out/top.sv"

# -f file lists are read (comments and blank lines skipped).
cat > "$TMP/files.lst" <<'EOF'
# file list comment

top.mhdl
EOF
set +e
"$BIN" -mb "$TMP/mb" -o "$TMP/out" -f "$TMP/files.lst" >/dev/null 2>"$TMP/errf"
rc=$?
set -e
test "$rc" -eq 0
test -f "$TMP/out/top.sv"

# Missing -mb is a usage error.
set +e
"$BIN" ok.sv >/dev/null 2>&1
rc=$?
set -e
test "$rc" -eq 2

# An unreadable -f list is a usage error.
set +e
"$BIN" -mb "$TMP/mb" -f "$TMP/nonexistent.lst" >/dev/null 2>&1
rc=$?
set -e
test "$rc" -eq 2

# -l appends the extracted module summary.
"$BIN" -mb "$TMP/mb" -l "$TMP/log" ok.sv >/dev/null 2>&1
grep -q 'ok' "$TMP/log"
grep -q 'ok.sv' "$TMP/log"

# The MHDL module summary is appended as well.
"$BIN" -mb "$TMP/mb" -o "$TMP/out" -l "$TMP/log" top.mhdl >/dev/null 2>&1
grep -q 'top ' "$TMP/log"
grep -q 'top.mhdl' "$TMP/log"
