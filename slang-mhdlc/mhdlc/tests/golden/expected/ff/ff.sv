module ff (
   a,
   b,
   c_ff,
   clk_a,
   clk_a_rst_n
);

   input logic a;
   input logic b;
   output logic c_ff;
   input logic clk_a;
   input logic clk_a_rst_n;

   logic a_ff;
   logic b_ff;

   always_ff @(posedge clk_a or negedge clk_a_rst_n)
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
