module fsm_cmdrx (
   clk,
   cm_pim_ack,
   pim_cm_eof,
   pim_cm_req,
   rst_n
);

   input wire clk;
   output reg cm_pim_ack;
   input wire pim_cm_eof;
   input wire pim_cm_req;
   input wire rst_n;

   localparam [1:0] DATA = 2'b10;
   localparam [1:0] IDLE = 2'b01;
   localparam integer _DATA_ = 1;
   localparam integer _IDLE_ = 0;
   reg [1:0] cmdrx_cs;
   reg [1:0] cmdrx_ns;

   always @(posedge clk or negedge rst_n)
      if (!rst_n) begin
         cmdrx_cs <= IDLE;
      end
      else begin
         cmdrx_cs <= cmdrx_ns;
      end

   always @* begin
      cm_pim_ack = 1'b0;
`ifdef USE_UNIQUE
      unique case ( 1'b1 )
`else
      case ( 1'b1 ) // sysnthesis parallel_case
`endif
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
