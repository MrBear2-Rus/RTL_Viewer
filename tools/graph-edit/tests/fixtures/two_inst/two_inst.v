// T5 primary sample: two existing instances, one already-connected input.
// u_add.y is wired to top output y; top output q is driven by u_reg.q whose
// input d is wired to d_w (driven by a).  The acceptance case rewires u_reg.d
// to u_add.y, replacing the existing connection, without touching u_reg.d's
// current driver expression.
module add8(input [7:0] a, input [7:0] b, output [7:0] y);
  assign y = a + b;
endmodule

module reg8(input clk, input [7:0] d, output reg [7:0] q);
  always @(posedge clk) q <= d;
endmodule

module top(input clk, input [7:0] a, input [7:0] b,
           output [7:0] q, output [7:0] y);
  wire [7:0] sum;
  wire [7:0] d_w;
  add8 u_add(.a(a), .b(b), .y(sum));
  assign y = sum;
  assign d_w = a;
  reg8 u_reg(.clk(clk), .d(d_w), .q(q));
endmodule
