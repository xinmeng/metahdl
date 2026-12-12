module fsm_evar (
   busy,
   clk,
   d,
   q,
   q2,
   rst_n,
   start
);

   output logic busy;
   input logic clk;
   input logic [3:0] d;
   output logic [3:0] q;
   output logic [3:0] q2;
   input logic rst_n;
   input logic start;

   const logic [1:0] IDLE = 2'b01;
   const logic [1:0] M0 = 2'b01;
   const logic [1:0] M1 = 2'b10;
   const logic [1:0] RUN = 2'b10;
   const int _IDLE_ = 0;
   const int _M0_ = 0;
   const int _M1_ = 1;
   const int _RUN_ = 1;
   logic [1:0] ctrl_cs;
   logic [1:0] ctrl_ns;
   logic [1:0] monitor_cs;
   logic [1:0] monitor_ns;

   always_ff @(posedge clk or negedge rst_n)
      if (!rst_n) begin
      end
      else begin
         q <= d;
      end

   always_ff @(posedge clk or negedge rst_n)
      if (!rst_n) begin
      end
      else begin
         q2 <= d;
      end

   always_ff @(posedge clk or negedge rst_n)
      if (!rst_n) begin
         ctrl_cs <= IDLE;
      end
      else begin
         ctrl_cs <= ctrl_ns;
      end

   always_comb begin
      unique case (1'b1)
         ctrl_cs[_IDLE_] : begin
           busy = 1'b0;
           if (start) ctrl_ns = RUN;
           else ctrl_ns = IDLE;
         end
         ctrl_cs[_RUN_] : begin
           busy = 1'b1;
           ctrl_ns = IDLE;
         end
         default: ctrl_ns = 2'hX;
      endcase
   end

   always_comb begin
      unique case (1'b1)
         monitor_cs[_M0_] : begin
           monitor_ns = M1;
         end
         monitor_cs[_M1_] : begin
           monitor_ns = M0;
         end
         default: monitor_ns = 2'hX;
      endcase
   end

endmodule
