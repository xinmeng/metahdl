module int_ip_top (
   b,
   d,
   q,
   w
);

   input logic [7:0] b;
   input logic [31:0] d;
   output logic [31:0] q;
   input logic [5:0] w;

// IB keyword widths: int/byte ports must not narrow to 1 bit.

   int_ip x_int_ip (
      .b(b),
      .d(d),
      .q(q),
      .w(w)
   );

endmodule
