// T1 acceptance: one net with several use sites (fan-out).
// `t` is driven once and read by two different sinks, so the graph must show one
// net with two use sites and two loads.
module top(input [3:0] a, input [3:0] b,
           output [3:0] y, output [3:0] z, output [3:0] w);
  wire [3:0] t;
  assign t = a & b;
  assign y = t;
  assign z = t;
  assign w = a + b;
endmodule
