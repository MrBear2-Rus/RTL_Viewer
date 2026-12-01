// Fixture for U5.11 fragment extraction: two combinational cells joined by an
// internal wire.
// `t` is driven by $and and consumed by $or, so selecting both cells must keep
// `t` internal instead of turning it into a boundary port.  `$xor` is kept out of
// the selection to show that a cell outside the selection stays outside.
module top(input [3:0] a, input [3:0] b, input [3:0] c,
           output [3:0] y, output [3:0] z);
  wire [3:0] t;
  wire [3:0] u;
  assign t = a & b;
  assign u = t | c;
  assign y = u;
  assign z = a ^ c;
endmodule
