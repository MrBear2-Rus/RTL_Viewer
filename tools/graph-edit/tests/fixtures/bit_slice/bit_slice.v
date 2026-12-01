// T1 acceptance: whole-wire and bit-slice replacement on the same fixture.
// u_add.y is 8 bits; u_lo.d and u_hi.d are 4-bit inputs, so moving part of the
// adder output onto a register input needs an explicit bit range.
module add8(input [7:0] a, input [7:0] b, output [7:0] y);
  assign y = a + b;
endmodule

module reg4(input clk, input [3:0] d, output reg [3:0] q);
  always @(posedge clk) q <= d;
endmodule

module top(input clk, input [7:0] a, input [7:0] b,
           output [3:0] qlo, output [3:0] qhi, output [7:0] y);
  wire [7:0] sum;
  wire [3:0] d_lo;
  wire [3:0] d_hi;
  add8 u_add(.a(a), .b(b), .y(sum));
  assign d_lo = a[3:0];
  assign d_hi = b[3:0];
  assign y = sum;
  reg4 u_lo(.clk(clk), .d(d_lo), .q(qlo));
  reg4 u_hi(.clk(clk), .d(d_hi), .q(qhi));
endmodule
