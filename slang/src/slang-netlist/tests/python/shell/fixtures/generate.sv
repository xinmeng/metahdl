module gleaf #(parameter int WIDTH = 4) (
    input  logic [WIDTH-1:0] a,
    input  logic [WIDTH-1:0] b,
    output logic [WIDTH-1:0] y
);
  assign y = a & b;
endmodule

module gtop(input logic clk, output logic [7:0] q);
  logic [7:0] x;
  logic [7:0] z;
  for (genvar i = 0; i < 2; i++) begin : g
    gleaf #(.WIDTH(8)) u (.a(x), .b(z), .y());
  end
  always_ff @(posedge clk) q <= z;
endmodule
