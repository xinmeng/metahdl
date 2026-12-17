module leaf #(parameter int WIDTH = 4) (
    input  logic [WIDTH-1:0] a,
    input  logic [WIDTH-1:0] b,
    output logic [WIDTH-1:0] y
);
  assign y = a & b;
endmodule

module mid #(parameter int W = 8) (
    input  logic [W-1:0] i0,
    input  logic [W-1:0] i1,
    output logic [W-1:0] o0
);
  logic [W-1:0] t;
  assign t = i0 | i1;
  leaf #(.WIDTH(W)) u_leaf (.a(t), .b(i1), .y(o0));
endmodule

module top(input logic clk, output logic [7:0] q);
  logic [7:0] x;
  logic [7:0] z;
  logic [7:0] y;
  mid #(.W(8)) u_mid (.i0(x), .i1(z), .o0(y));
  always_ff @(posedge clk) q <= y;
endmodule
