#!/usr/bin/env bash
set -euo pipefail
BIN="$1"; TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/mb"
cat > "$TMP/mb/ok.sv" <<'EOF'
module ok(input logic clk);
endmodule
EOF
cat > "$TMP/mb/top.mhdl" <<'EOF'
module top;
EOF

# All-SV input succeeds.
set +e
"$BIN" -mb "$TMP/mb" ok.sv >/dev/null 2>"$TMP/err1"
rc=$?
set -e
test "$rc" -eq 0

# .mhdl reporting is a hard error in M0.
set +e
"$BIN" -mb "$TMP/mb" top.mhdl >/dev/null 2>"$TMP/err2"
rc=$?
set -e
test "$rc" -eq 1
grep -q 'not implemented' "$TMP/err2"

# Missing -mb is a usage error.
set +e
"$BIN" ok.sv >/dev/null 2>&1
rc=$?
set -e
test "$rc" -eq 2

# -l appends the extracted module summary.
"$BIN" -mb "$TMP/mb" -l "$TMP/log" ok.sv >/dev/null 2>&1
grep -q 'ok' "$TMP/log"
grep -q 'ok.sv' "$TMP/log"
