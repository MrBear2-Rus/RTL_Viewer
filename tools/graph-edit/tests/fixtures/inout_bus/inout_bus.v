// Fixture for U5.11: a tristate (inout) bus reaches the selected cell.
// The $and reads `a`, which is an inout port, so the boundary direction of those
// bits cannot be derived by this layer and the extraction must be refused with
// `fragment.inout_unsupported` instead of being guessed.
module top(inout [3:0] a, input [3:0] b, output [3:0] y);
  assign y = a & b;
endmodule
