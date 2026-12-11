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

# --- M1 final-fix fail-closed diagnostics -----------------------------------
mkdir -p "$TMP/ip" "$TMP/outfix"
cat > "$TMP/ip/moda.sv" <<'MODAEOF'
module moda (input logic i1, output logic o1);
endmodule
MODAEOF

cat > "$TMP/mb/mda_bad.mhdl" <<'MDAEOF'
input logic [3:0][7:0] bus;
output o;
assign o = bus[0][0];
MDAEOF
cat > "$TMP/mb/struct_bad.mhdl" <<'STRUCTEOF'
input pair_t din;
output o;
assign o = din.f[0];
STRUCTEOF
cat > "$TMP/mb/named_bad.mhdl" <<'NAMEDEOF'
pair_t p;
input i;
output o;
assign p = i;
assign o = p.f[0];
NAMEDEOF
for bad in mda_bad struct_bad named_bad; do
  set +e
  "$BIN" -mb "$TMP/mb" -o "$TMP/outfix" "$bad.mhdl" 2>"$TMP/$bad.err"
  rc=$?
  set -e
  test "$rc" -eq 1
  grep -q 'unsupported-decl-width' "$TMP/$bad.err"
  test ! -f "$TMP/outfix/$bad.sv"
done

# Packages are hoisted; unresolved simple ranges only warn.
cat > "$TMP/mb/pkg_ok.mhdl" <<'PKGEOF'
package pkg;
  localparam W = 8;
endpackage
import pkg::*;
input [W-1:0] a;
output o;
assign o = a[0];
PKGEOF
"$BIN" -mb "$TMP/mb" -o "$TMP/outfix" -L pkg_ok.mhdl 2>"$TMP/pkg.err"
grep -q 'unresolved-decl-width' "$TMP/pkg.err"
if grep -q 'error:' "$TMP/pkg.err"; then
  cat "$TMP/pkg.err" >&2
  exit 1
fi
test -f "$TMP/outfix/pkg_ok.sv"
pkg_line=$(grep -n '^package pkg;' "$TMP/outfix/pkg_ok.sv" | cut -d: -f1)
mod_line=$(grep -n '^module pkg_ok' "$TMP/outfix/pkg_ok.sv" | cut -d: -f1)
test "$pkg_line" -lt "$mod_line"

set +e
"$BIN" -mb "$TMP/mb" -o "$TMP/outfix" -verilog pkg_ok.mhdl 2>"$TMP/pkgv.err"
rc=$?
set -e
test "$rc" -eq 1
grep -q 'verilog-unsupported' "$TMP/pkgv.err"
test ! -f "$TMP/outfix/pkg_ok.v"

# A package-scoped child port width is not resolvable in the parent context:
# the parent net must not inherit the undeclared symbol text, and the dropped
# constraint is reported.
cat > "$TMP/mb/pkg_child.mhdl" <<'PKGCEOF'
package cp;
  localparam CW = 8;
endpackage
import cp::*;
input [CW-1:0] a;
output [CW-1:0] y;
PKGCEOF
cat > "$TMP/mb/pkg_parent.mhdl" <<'PKGPEOP'
pkg_child u ( .a(bus), .y(out) );
assign bus = 8'd0;
assign out = 8'd0;
PKGPEOP
"$BIN" -mb "$TMP/mb" -o "$TMP/outfix" -L pkg_parent.mhdl 2>"$TMP/pkgparent.err"
grep -q 'unknown-port-width' "$TMP/pkgparent.err"
test -f "$TMP/outfix/pkg_parent.sv"
if grep -q 'CW' "$TMP/outfix/pkg_parent.sv"; then
  echo "package localparam leaked into parent output" >&2
  exit 1
fi
# The dropped constraint leaves the assignment as the only width evidence.
grep -q 'logic \[7:0\] bus;' "$TMP/outfix/pkg_parent.sv"

# MetaHDL constructs inside generate regions fail closed; pure SV generates
# still pass through.
cat > "$TMP/mb/gen_ff.mhdl" <<'GENFFEOF'
input clk;
input rst_n;
output q;
generate
  if (1) begin : g
    ff clk, rst_n;
      q, 1'b1, 1'b0;
    endff
  end
endgenerate
GENFFEOF
cat > "$TMP/mb/gen_inst.mhdl" <<'GENINSTEOF'
input i;
output o;
generate
  if (1) begin : g
    moda u;
  end
endgenerate
GENINSTEOF
cat > "$TMP/mb/gen_ok.mhdl" <<'GENOKEOF'
input i;
output o;
generate
  if (1) begin : g
    assign o = i;
  end
endgenerate
GENOKEOF
for bad in gen_ff gen_inst; do
  set +e
  "$BIN" -mb "$TMP/mb" -ib "$TMP/ip" -o "$TMP/outfix" "$bad.mhdl" 2>"$TMP/$bad.err"
  rc=$?
  set -e
  test "$rc" -eq 1
  grep -q 'generate-unsupported' "$TMP/$bad.err"
  test ! -f "$TMP/outfix/$bad.sv"
done
"$BIN" -mb "$TMP/mb" -ib "$TMP/ip" -o "$TMP/outfix" -L gen_ok.mhdl 2>/dev/null
test -f "$TMP/outfix/gen_ok.sv"
grep -q 'assign o = i;' "$TMP/outfix/gen_ok.sv"

# Bare conditional/loop generate constructs (no generate/endgenerate) are
# walked too; pure SV bare generates still compile.
cat > "$TMP/mb/gen_bare_ff.mhdl" <<'GENBAREFFEOF'
input clk;
input rst_n;
output q;
if (1) begin : g
  ff clk, rst_n;
    q, 1'b1, 1'b0;
  endff
end
GENBAREFFEOF
cat > "$TMP/mb/gen_bare_inst.mhdl" <<'GENBAREINSTEOF'
input i;
output o;
for (genvar k = 0; k < 2; k++) begin : g
  moda u;
end
GENBAREINSTEOF
cat > "$TMP/mb/gen_bare_ok.mhdl" <<'GENBAREOKEOF'
input i;
output o;
if (1) begin : g
  assign o = i;
  always_comb begin
    if (i) o = 1'b1;
    else o = 1'b0;
  end
end
GENBAREOKEOF
for bad in gen_bare_ff gen_bare_inst; do
  set +e
  "$BIN" -mb "$TMP/mb" -ib "$TMP/ip" -o "$TMP/outfix" "$bad.mhdl" 2>"$TMP/$bad.err"
  rc=$?
  set -e
  test "$rc" -eq 1
  grep -q 'generate-unsupported' "$TMP/$bad.err"
  test ! -f "$TMP/outfix/$bad.sv"
done
"$BIN" -mb "$TMP/mb" -ib "$TMP/ip" -o "$TMP/outfix" -L gen_bare_ok.mhdl 2>/dev/null
test -f "$TMP/outfix/gen_bare_ok.sv"
grep -q 'assign o = i;' "$TMP/outfix/gen_bare_ok.sv"

# Initialized declarations stay internal and are emitted verbatim; Verilog
# rejects them.
cat > "$TMP/mb/init_ok.mhdl" <<'INITEOF'
const logic [3:0] K = 4'd3;
input [7:0] a;
output [3:0] o;
assign o = a ? K : 4'd0;
INITEOF
"$BIN" -mb "$TMP/mb" -o "$TMP/outfix" -L init_ok.mhdl 2>"$TMP/init.err"
grep -q "const logic \[3:0\] K = 4'd3;" "$TMP/outfix/init_ok.sv"
if grep -q 'input logic \[3:0\] K;' "$TMP/outfix/init_ok.sv"; then
  echo "initialized declaration became an input port" >&2
  exit 1
fi
set +e
"$BIN" -mb "$TMP/mb" -o "$TMP/outfix" -verilog init_ok.mhdl 2>"$TMP/initv.err"
rc=$?
set -e
test "$rc" -eq 1
grep -q 'verilog-unsupported' "$TMP/initv.err"
grep -q 'initializer' "$TMP/initv.err"
