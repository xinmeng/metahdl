// Mixed ANSI port styles: `b` names a direction but no data type, so it must
// NOT inherit the previous port's type / width (it is 1-bit logic).
module inherit_ip(input logic [7:0] a, input b, output logic c);
endmodule

// All of kind, direction, and data type omitted: `b` inherits from `a`.
module inherit_all_ip(input logic [7:0] a, b, output logic c);
endmodule

// `var` without a data type also blocks type inheritance.
module var_ip(input logic [7:0] a, var b);
endmodule
