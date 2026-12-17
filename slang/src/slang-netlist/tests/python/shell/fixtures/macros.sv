`define MAKE_ASSIGN(dst, src) assign dst = src;
`define NESTED_ASSIGN(dst, src) `MAKE_ASSIGN(dst, src)

module mtop(output logic [7:0] b);
  logic [7:0] a;
  `MAKE_ASSIGN(b, a)
  `NESTED_ASSIGN(b, a)
endmodule
