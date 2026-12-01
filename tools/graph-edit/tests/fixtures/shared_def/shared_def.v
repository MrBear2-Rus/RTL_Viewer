// Fixture: one definition used by two instances, so splitting one instance
// must keep the shared definition for the other.
module buf8(input [7:0] a, output [7:0] y);
  assign y = a;
endmodule

module top(input [7:0] a, input [7:0] b, output [7:0] y0, output [7:0] y1);
  buf8 u0(.a(a), .y(y0));
  buf8 u1(.a(b), .y(y1));
endmodule
