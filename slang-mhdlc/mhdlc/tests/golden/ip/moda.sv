// Minimal module from the MetaHDL manual (moda section): one input/output pair
// per direction and one packed output so prefix/suffix/regex connections infer
// both scalar and vector ports.
module moda
  (input i1,
   input i2,
   output o1,
   output [1:0] o2
   );

endmodule
