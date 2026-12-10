`define MAKE_ASSIGN(dst, src) assign dst = src;
`define NESTED_ASSIGN(dst, src) `MAKE_ASSIGN(dst, src)

module mtop;
  logic [7:0] a;
  logic [7:0] b;
  `MAKE_ASSIGN(b, a)
  `NESTED_ASSIGN(b, a)
endmodule
