// Fixture: an interface port that no logic uses.
// Adding/removing/changing this port cannot affect any top-level output.
module m(input clk, input [7:0] a, input spare, output [7:0] y);
  assign y = a;
endmodule
