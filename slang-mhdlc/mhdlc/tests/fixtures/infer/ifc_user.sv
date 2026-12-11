// Module with an interface-typed port used by the W4b1 instance-expansion test.
// The interface type is declared by the test that elaborates the lowered
// output; IB parsing only needs the port list syntax.
module ifc_user (
  input  logic       i,
  output logic       o,
  ifc_bus.master     bus
);
  assign o = i;
endmodule
