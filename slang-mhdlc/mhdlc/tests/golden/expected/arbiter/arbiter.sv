module arbiter (
   clock,
   reset_n,
   slave_eof_1,
   slave_eof_2,
   slave_eof_3,
   slave_eof_4,
   slave_grnt_1,
   slave_grnt_2,
   slave_grnt_3,
   slave_grnt_4,
   slave_req_1,
   slave_req_2,
   slave_req_3,
   slave_req_4
);

   input logic clock;
   input logic reset_n;
   input logic slave_eof_1;
   input logic slave_eof_2;
   input logic slave_eof_3;
   input logic slave_eof_4;
   output logic slave_grnt_1;
   output logic slave_grnt_2;
   output logic slave_grnt_3;
   output logic slave_grnt_4;
   input logic slave_req_1;
   input logic slave_req_2;
   input logic slave_req_3;
   input logic slave_req_4;

   const logic [3:0] SLAVE_1 = 4'b0001;
   const logic [3:0] SLAVE_2 = 4'b0010;
   const logic [3:0] SLAVE_3 = 4'b0100;
   const logic [3:0] SLAVE_4 = 4'b1000;
   const int _SLAVE_1_ = 0;
   const int _SLAVE_2_ = 1;
   const int _SLAVE_3_ = 2;
   const int _SLAVE_4_ = 3;
   logic [3:0] arb_cs;
   logic [3:0] arb_ns;

   always_ff @(posedge clock or negedge reset_n)
      if (!reset_n) begin
         arb_cs <= SLAVE_1;
      end
      else begin
         arb_cs <= arb_ns;
      end

   always_comb begin
      slave_grnt_1 = 1'b0;
      slave_grnt_2 = 1'b0;
      slave_grnt_3 = 1'b0;
      slave_grnt_4 = 1'b0;
      unique case (1'b1)
         arb_cs[_SLAVE_1_] : begin
            if ( slave_req_1 ) begin
               slave_grnt_1 = 1'b1;
               if ( slave_eof_1 ) begin
                  slave_grnt_1 = 1'b0;
                  arb_ns = SLAVE_2;
               end
               else begin
                  arb_ns = SLAVE_1;
               end
            end
            else
              arb_ns = SLAVE_2;
         end
         arb_cs[_SLAVE_2_] : begin
            if ( slave_req_2 ) begin
               slave_grnt_2 = 1'b1;
               if ( slave_eof_2 ) begin
                  slave_grnt_2 = 1'b0;
                  arb_ns = SLAVE_3;
               end
               else begin
                  arb_ns = SLAVE_2;
               end
            end
            else
              arb_ns = SLAVE_3;
         end
         arb_cs[_SLAVE_3_] : begin
            if ( slave_req_3 ) begin
               slave_grnt_3 = 1'b1;
               if ( slave_eof_3 ) begin
                  slave_grnt_3 = 1'b0;
                  arb_ns = SLAVE_4;
               end
               else begin
                  arb_ns = SLAVE_3;
               end
            end
            else
              arb_ns = SLAVE_4;
         end
         arb_cs[_SLAVE_4_] : begin
            if ( slave_req_4 ) begin
               slave_grnt_4 = 1'b1;
               if ( slave_eof_4 ) begin
                  slave_grnt_4 = 1'b0;
                  arb_ns = SLAVE_1;
               end
               else
                 arb_ns = SLAVE_4;
            end
            else
              arb_ns = SLAVE_1;
         end
         default: arb_ns = 4'hX;
      endcase
   end

endmodule
