module preproc (
   a,
   b,
   y,
   y_1_out
);

   localparam LP_2 = 2 + 1;
   localparam LP_1 = 1 + 1;

   input logic [3:0] a;
   input logic [3:0] b;
   output logic [3:0] y;
   output logic [3:0] y_1_out;

assign y = a & b;
assign y_1_out = a[3:0];

endmodule
