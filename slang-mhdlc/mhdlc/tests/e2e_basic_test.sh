#!/usr/bin/env bash
set -euo pipefail
BIN="$1"; TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT

mkdir -p "$TMP/mb/sub" "$TMP/ip" "$TMP/mb2" "$TMP/out" "$TMP/outv" \
         "$TMP/outc" "$TMP/outf" "$TMP/outm" "$TMP/outr" "$TMP/outl" \
         "$TMP/outw"

cat > "$TMP/mb/sub/top.mhdl" <<'EOF'
input clk;
input rst_n;
input [7:0] d;
output [7:0] q;
output done;
logic [7:0] sub_q;
ff clk, rst_n;
  q, d, 8'd0;
endff
assign done = sub_q[0];
child u_child ( .clk(clk), .d(d), .q(sub_q) );
EOF

cat > "$TMP/mb/sub/child.mhdl" <<'EOF'
input clk;
input [7:0] d;
output [7:0] q;
assign q = d;
EOF

cat > "$TMP/ip/leaf.sv" <<'EOF'
module leaf(input logic clk, input logic d, output logic q);
  assign q = d;
endmodule
EOF

cat > "$TMP/mb/sub/uses_leaf.mhdl" <<'EOF'
input clk;
input d;
output q;
leaf u_leaf ( .clk(clk), .d(d), .q(q) );
EOF

cat > "$TMP/mb/sub/renamed.mhdl" <<'EOF'
metahdl modname = renamed_mod;
metahdl outfile = renamed_file;
input i;
output o;
assign o = i;
EOF

cat > "$TMP/mb/msg.mhdl" <<'EOF'
metahdl message "hello world";
input i;
output o;
assign o = i;
EOF

cat > "$TMP/mb/stop.mhdl" <<'EOF'
metahdl message "before exit";
metahdl exit;
input i;
output o;
assign o = i;
EOF

cat > "$TMP/mb/parse_bad.mhdl" <<'EOF'
metahdl parse "mkhdl -o out";
EOF

cat > "$TMP/mb2/cyc_a.mhdl" <<'EOF'
input i;
output o;
cyc_b u_b ( .i(i), .o(o) );
EOF

cat > "$TMP/mb2/cyc_b.mhdl" <<'EOF'
input i;
output o;
cyc_a u_a ( .i(i), .o(o) );
EOF

cat > "$TMP/mb2/missing.mhdl" <<'EOF'
input i;
output o;
no_such_module u ( .i(i), .o(o) );
EOF

# A duplicate macro definition is a preprocessor warning that must surface even
# on a successful parse.
cat > "$TMP/mb/dupwarn.mhdl" <<'EOF'
`define FOO 1
`define FOO 2
input i;
output o;
assign o = i;
EOF

# The same warning is escalated by exitonwarning; it is still printed first.
cat > "$TMP/mb/dupfatal.mhdl" <<'EOF'
metahdl + exitonwarning;
`define FOO 1
`define FOO 2
input i;
output o;
assign o = i;
EOF

# 1. End-to-end SystemVerilog generation mirrors the -mb tree.
"$BIN" -mb "$TMP/mb" -o "$TMP/out" sub/top.mhdl 2>"$TMP/top.err"
test -f "$TMP/out/sub/top.sv"
test -f "$TMP/out/sub/child.sv"
grep -q '^module top' "$TMP/out/sub/top.sv"
grep -q '^module child' "$TMP/out/sub/child.sv"
grep -q 'u_child' "$TMP/out/sub/top.sv"
grep -q '\.q(sub_q)' "$TMP/out/sub/top.sv"
# `line directives are on by default (spec 4.5) and name the .mhdl source.
grep -q '^`line 1 ".*top\.mhdl" 0$' "$TMP/out/sub/top.sv"
grep -q '^`line 11 ".*top\.mhdl" 0$' "$TMP/out/sub/top.sv"

# 2. -verilog produces Verilog-2001 in the mirrored tree.
"$BIN" -mb "$TMP/mb" -o "$TMP/outv" -verilog sub/top.mhdl 2>"$TMP/verilog.err"
test -f "$TMP/outv/sub/top.v"
test -f "$TMP/outv/sub/child.v"
grep -q 'input wire clk;' "$TMP/outv/sub/top.v"
grep -q 'always @' "$TMP/outv/sub/top.v"
grep -q '^`line 1 ".*top\.mhdl" 0$' "$TMP/outv/sub/top.v"
if grep -q 'always_ff\|^ *logic ' "$TMP/outv/sub/top.v"; then
  echo "Verilog output still contains SystemVerilog constructs" >&2
  exit 1
fi

# 3. -CL emits code-location comments on their own line before the member.
"$BIN" -mb "$TMP/mb" -o "$TMP/outl" -CL sub/top.mhdl 2>/dev/null
grep -q '^// .*top\.mhdl:[0-9][0-9]*$' "$TMP/outl/sub/top.sv"
if grep -q ';// ' "$TMP/outl/sub/top.sv"; then
  echo "code-location comment attached to a statement line" >&2
  exit 1
fi

# 4. -L suppresses every `line directive.
"$BIN" -mb "$TMP/mb" -o "$TMP/outl" -L sub/top.mhdl 2>/dev/null
if grep -q '`line' "$TMP/outl/sub/top.sv"; then
  echo "unexpected \`line directive in generated code" >&2
  exit 1
fi

# 5. -C copies referenced SystemVerilog/IP sources into the output tree.
"$BIN" -mb "$TMP/mb" -ib "$TMP/ip" -o "$TMP/outc" -C sub/uses_leaf.mhdl 2>/dev/null
test -f "$TMP/outc/leaf.sv"
cmp "$TMP/ip/leaf.sv" "$TMP/outc/leaf.sv"
test -f "$TMP/outc/sub/uses_leaf.sv"

# 6. -f file lists are honored (comments and blank lines are skipped).
cat > "$TMP/files.lst" <<'EOF'
# files to compile

sub/top.mhdl
EOF
"$BIN" -mb "$TMP/mb" -o "$TMP/outf" -f "$TMP/files.lst" 2>/dev/null
test -f "$TMP/outf/sub/top.sv"
test -f "$TMP/outf/sub/child.sv"

# 7. modname/outfile override naming and output path.
"$BIN" -mb "$TMP/mb" -o "$TMP/outr" sub/renamed.mhdl 2>/dev/null
test -f "$TMP/outr/sub/renamed_file.sv"
grep -q '^module renamed_mod' "$TMP/outr/sub/renamed_file.sv"

# 8. metahdl message prints to stderr; metahdl exit stops immediately with 1.
set +e
"$BIN" -mb "$TMP/mb" -o "$TMP/outm" msg.mhdl stop.mhdl 2>"$TMP/msg.err"
rc=$?
set -e
test "$rc" -eq 1
grep -q '\[M-MSG: "hello world"\]' "$TMP/msg.err"
grep -q '\[M-MSG: "before exit"\]' "$TMP/msg.err"
grep -q '\[M-Exit\]' "$TMP/msg.err"
test -f "$TMP/outm/msg.sv"
test ! -f "$TMP/outm/stop.sv"

# 9. metahdl parse still reports not supported and fails.
set +e
"$BIN" -mb "$TMP/mb" -o "$TMP/outm" parse_bad.mhdl 2>"$TMP/parse.err"
rc=$?
set -e
test "$rc" -eq 1
grep -q 'not supported' "$TMP/parse.err"

# 10. Cyclic and missing dependencies produce diagnostics instead of hanging.
set +e
perl -e 'alarm 20; exec @ARGV' -- "$BIN" -mb "$TMP/mb2" -o "$TMP/out" cyc_a.mhdl 2>"$TMP/cycle.err"
rc=$?
set -e
test "$rc" -eq 1
grep -q 'instantiation cycle' "$TMP/cycle.err"
test ! -f "$TMP/out/cyc_a.sv"

set +e
perl -e 'alarm 20; exec @ARGV' -- "$BIN" -mb "$TMP/mb2" -o "$TMP/out" missing.mhdl 2>"$TMP/missing.err"
rc=$?
set -e
test "$rc" -eq 1
grep -q "cannot find" "$TMP/missing.err"
test ! -f "$TMP/out/missing.sv"

# 11. Parser/preprocessor warnings are printed on successful parses, and
#     exitonwarning escalates them visibly (exit 1, output still written).
"$BIN" -mb "$TMP/mb" -o "$TMP/outw" dupwarn.mhdl 2>"$TMP/dupwarn.err"
grep -q "warning: macro 'FOO' redefined" "$TMP/dupwarn.err"
test -f "$TMP/outw/dupwarn.sv"

set +e
"$BIN" -mb "$TMP/mb" -o "$TMP/outw" dupfatal.mhdl 2>"$TMP/dupfatal.err"
rc=$?
set -e
test "$rc" -eq 1
grep -q "warning: macro 'FOO' redefined" "$TMP/dupfatal.err"
test -f "$TMP/outw/dupfatal.sv"

# 12. Usage errors stay exit code 2.
set +e
"$BIN" sub/top.mhdl >/dev/null 2>&1
rc=$?
set -e
test "$rc" -eq 2

# 13. .mhdl includes search every -mb subdirectory (legacy M_DIRS order).
mkdir -p "$TMP/mb/sub1" "$TMP/mb/sub2" "$TMP/ip/inc" "$TMP/ip/hdr" "$TMP/envdir"
cat > "$TMP/mb/sub2/defs.mhdl" <<'MHDLDEFS'
`define WD 8
MHDLDEFS
cat > "$TMP/mb/sub1/main_inc.mhdl" <<'MHDLIN'
`include "defs.mhdl"
input [`WD-1:0] i;
output o;
assign o = i[0];
MHDLIN
"$BIN" -mb "$TMP/mb" -o "$TMP/out" -L sub1/main_inc.mhdl 2>"$TMP/inc.err"
test -f "$TMP/out/sub1/main_inc.sv"
grep -q 'input logic \[7:0\] i;' "$TMP/out/sub1/main_inc.sv"

# 14. IB parsing searches every -ib subdirectory (no -I needed).
cat > "$TMP/ip/inc/widths.svh" <<'MHDLSVH'
`define DW 8
MHDLSVH
cat > "$TMP/ip/hdr/hdr_mod.sv" <<'MHDLMOD'
`include "widths.svh"
module hdr_mod (
  input  logic [`DW-1:0] d,
  output logic           q
);
endmodule
MHDLMOD
cat > "$TMP/mb/use_hdr.mhdl" <<'MHDLBODY'
hdr_mod u ( .d(d), .q(q) );
assign q = d[0];
MHDLBODY
"$BIN" -mb "$TMP/mb" -ib "$TMP/ip" -o "$TMP/out" -L use_hdr.mhdl 2>"$TMP/hdr.err"
test -f "$TMP/out/use_hdr.sv"
grep -q 'input logic \[7:0\] d;' "$TMP/out/use_hdr.sv"

# 15. METAHDL_SEARCH_PATH directories are honored (-env advertises it).
cat > "$TMP/envdir/envdefs.mhdl" <<'MHDLDEFS2'
`define EW 4
MHDLDEFS2
cat > "$TMP/mb/envmain.mhdl" <<'MHDLIN2'
`include "envdefs.mhdl"
input [`EW-1:0] e;
output o;
assign o = e[0];
MHDLIN2
METAHDL_SEARCH_PATH="$TMP/envdir" \
  "$BIN" -mb "$TMP/mb" -o "$TMP/out" -L envmain.mhdl 2>"$TMP/env.err"
test -f "$TMP/out/envmain.sv"
grep -q 'input logic \[3:0\] e;' "$TMP/out/envmain.sv"
