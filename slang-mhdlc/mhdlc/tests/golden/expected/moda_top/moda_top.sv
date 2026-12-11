module moda_top (
   i1,
   i2,
   in1,
   in2,
   o1,
   o2,
   out1,
   out2,
   x1_i1,
   x1_i2,
   x1_o1,
   x1_o2,
   x2_i1_22,
   x2_i2_22,
   x2_o1_22,
   x2_o2_22
);

   input logic i1;
   input logic i2;
   input logic in1;
   input logic in2;
   output logic o1;
   output logic [1:0] o2;
   output logic out1;
   output logic [1:0] out2;
   input logic x1_i1;
   input logic x1_i2;
   output logic x1_o1;
   output logic [1:0] x1_o2;
   input logic x2_i1_22;
   input logic x2_i2_22;
   output logic x2_o1_22;
   output logic [1:0] x2_o2_22;

// simplest instantiation
   moda x_moda (
      .i1(i1),
      .i2(i2),
      .o1(o1),
      .o2(o2)
   );

// prefix connection rule
   moda x1_moda (
      .i1(x1_i1),
      .i2(x1_i2),
      .o1(x1_o1),
      .o2(x1_o2)
   );

// suffix connection rule after prefix rule
   moda x2_moda (
      .i1(x2_i1_22),
      .i2(x2_i2_22),
      .o1(x2_o1_22),
      .o2(x2_o2_22)
   );

// regexp connection rule
   moda x3_moda (
      .i1(in1),
      .i2(in2),
      .o1(out1),
      .o2(out2)
   );

endmodule
