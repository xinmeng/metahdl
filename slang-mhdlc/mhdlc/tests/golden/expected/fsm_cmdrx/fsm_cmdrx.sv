module fsm_cmdrx (
   clk,
   cm_pim_ack,
   pim_cm_eof,
   pim_cm_req,
   rst_n
);

   input logic clk;
   output logic cm_pim_ack;
   input logic pim_cm_eof;
   input logic pim_cm_req;
   input logic rst_n;

   const logic [1:0] DATA = 2'b10;
   const logic [1:0] IDLE = 2'b01;
   const int _DATA_ = 1;
   const int _IDLE_ = 0;
   logic [1:0] cmdrx_cs;
   logic [1:0] cmdrx_ns;

   always_ff @(posedge clk or negedge rst_n)
      if (!rst_n) begin
         cmdrx_cs <= IDLE;
      end
      else begin
         cmdrx_cs <= cmdrx_ns;
      end

   always_comb begin
      cm_pim_ack = 1'b0;
      unique case (1'b1)
         cmdrx_cs[_IDLE_] : begin
            if ( pim_cm_req ) begin
               cm_pim_ack = 1'b1;
               cmdrx_ns = DATA;
            end
            else begin
               cmdrx_ns = IDLE;
            end
         end
         cmdrx_cs[_DATA_] : begin
            cm_pim_ack = 1'b1;
            if ( pim_cm_eof ) begin
               cm_pim_ack = 1'b0;
               cmdrx_ns = IDLE;
            end
            else
              begin
                 cmdrx_ns = DATA;
              end
         end
         default: cmdrx_ns = 2'hX;
      endcase
   end

endmodule
