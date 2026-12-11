module fidelity (
   ack,
   clk,
   d,
   q,
   rst_n
);

   output logic ack;
   input logic clk;
   input logic [3:0] d;
   output logic [3:0] q;
   input logic rst_n;

// combinational logic

assign ack = (d != 4'd0); // ack is high for non-zero data

// sequential logic

   always_ff @(posedge clk or negedge rst_n)
      if (!rst_n) begin
         q <= 4'd0; // reset to zero
      end
      else begin
         q <= d; // reset to zero
      end

endmodule
