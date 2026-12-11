module basic_ip #(parameter int W = 8) (
  input  logic        clk,
  input  logic [W-1:0] din,
  output logic [W-1:0] dout
);
endmodule

module legacy_ip(a, b, y);
  parameter N = 4;
  input  [N-1:0] a;
  input  b;
  output [N-1:0] y;
  assign y = a & {N{b}};
endmodule
