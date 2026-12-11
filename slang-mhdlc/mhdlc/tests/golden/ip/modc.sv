// Parameterized module from the MetaHDL manual (parameter tracing section).
// The wrapper exposes the traced port widths in terms of SETA/SETB; this file
// supplies the real module so the generated wrapper elaborates.
module modc (i1, i2, o1);
  parameter A = 4;
  parameter B = 5;
  parameter C = A + B;

  input [A - 1:0] i1;
  input [B - 1:0] i2;
  output [C - 1:0] o1;
endmodule
