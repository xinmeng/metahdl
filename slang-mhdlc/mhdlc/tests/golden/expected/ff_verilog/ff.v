module ff (
   a,
   b,
   c_ff,
   clk_a,
   clk_a_rst_n
);

   input wire a;
   input wire b;
   output reg c_ff;
   input wire clk_a;
   input wire clk_a_rst_n;

   reg a_ff;
   reg b_ff;

   always @(posedge clk_a or negedge clk_a_rst_n)
      if (!clk_a_rst_n) begin
         a_ff <= 1'b0;
         c_ff <= 1'b0;
      end
      else begin
         a_ff <= a;
         b_ff <= b;
         c_ff <= a_ff & b_ff;
      end

endmodule
