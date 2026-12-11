#!/usr/bin/env bash
set -euo pipefail
BIN="$1"; TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT

mkdir -p "$TMP/mb/sub" "$TMP/ip" "$TMP/mb2" "$TMP/out" "$TMP/outv" \
         "$TMP/outc" "$TMP/outf" "$TMP/outm" "$TMP/outr" "$TMP/outl"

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

# 1. End-to-end SystemVerilog generation mirrors the -mb tree.
"$BIN" -mb "$TMP/mb" -o "$TMP/out" sub/top.mhdl 2>"$TMP/top.err"
test -f "$TMP/out/sub/top.sv"
test -f "$TMP/out/sub/child.sv"
grep -q '^module top' "$TMP/out/sub/top.sv"
grep -q '^module child' "$TMP/out/sub/child.sv"
grep -q 'u_child' "$TMP/out/sub/top.sv"
grep -q '\.q(sub_q)' "$TMP/out/sub/top.sv"

# 2. -verilog produces Verilog-2001 in the mirrored tree.
"$BIN" -mb "$TMP/mb" -o "$TMP/outv" -verilog sub/top.mhdl 2>"$TMP/verilog.err"
test -f "$TMP/outv/sub/top.v"
test -f "$TMP/outv/sub/child.v"
grep -q 'input wire clk;' "$TMP/outv/sub/top.v"
grep -q 'always @' "$TMP/outv/sub/top.v"
if grep -q 'always_ff\|^ *logic ' "$TMP/outv/sub/top.v"; then
  echo "Verilog output still contains SystemVerilog constructs" >&2
  exit 1
fi

# 3. -CL emits code-location comments.
"$BIN" -mb "$TMP/mb" -o "$TMP/outl" -CL sub/top.mhdl 2>/dev/null
grep -q '// .*top\.mhdl:[0-9][0-9]*' "$TMP/outl/sub/top.sv"

# 4. -L is accepted. M1 lowering synthesizes code instead of streaming
#    preprocessed tokens, so it emits no `line directives at all; this pins the
#    documented behavior.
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

# 11. Usage errors stay exit code 2.
set +e
"$BIN" sub/top.mhdl >/dev/null 2>&1
rc=$?
set -e
test "$rc" -eq 2
