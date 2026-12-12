// SystemVerilog pass-through: package/import, initialized declaration,
// always_comb and a pure-SV bare generate loop.

package demo_pkg;
  localparam AW = 4;
endpackage

module sv_mix (
   a,
   b,
   clk,
   q
);

import demo_pkg::*;

   input logic [AW - 1:0] a;
   input logic [AW - 1:0] b;
   input logic clk;
   output logic [AW - 1:0] q;

const logic [3:0] K = 4'd3;

always_comb begin
  q = a + b + K;
end

genvar gi;
for (gi = 0; gi < AW; gi++) begin : g_bits
  logic bit_seen;
  assign bit_seen = a[gi];
end

endmodule
