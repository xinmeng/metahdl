interface bus_if;
  logic req;
  logic ack;
endinterface

module child(bus_if bus, input logic clk, output logic q);
  always_comb q = bus.req & clk;
endmodule

module top(input logic clk, bus_if ext, output logic q);
  child u_child(.bus(ext), .clk(clk), .q(q));
endmodule
