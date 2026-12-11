module modc_wrap (
   x0_i1,
   x0_i2,
   x0_o1,
   x1_i1,
   x1_i2,
   x1_o1,
   x2_i1,
   x2_i2,
   x2_o1
);

   parameter SETA = 8;
   parameter SETB = 9;

   input logic [1:0] x0_i1;
   input logic [4:0] x0_i2;
   output logic [6:0] x0_o1;
   input logic [SETA - 1:0] x1_i1;
   input logic [SETB - 1:0] x1_i2;
   output logic [SETA + SETB - 1:0] x1_o1;
   input logic [SETA - 1:0] x2_i1;
   input logic [4:0] x2_i2;
   output logic [10:0] x2_o1;

   modc #(.A(2)) x0_modc (
      .i1(x0_i1),
      .i2(x0_i2),
      .o1(x0_o1)
   );

   modc #(.A(SETA), .B(SETB)) x1_modc (
      .i1(x1_i1),
      .i2(x1_i2),
      .o1(x1_o1)
   );

   modc #(.A(SETA)) x2_modc (
      .i1(x2_i1),
      .i2(x2_i2),
      .o1(x2_o1[10:0])
   );

endmodule
