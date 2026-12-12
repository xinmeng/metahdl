module int_ip (
  input int d,
  input byte b,
  input [5:0] w,
  output logic [31:0] q
);
  assign q = d + b + w;
endmodule
