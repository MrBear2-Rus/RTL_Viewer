// Fixture: an 8-bit producer and a 4-bit sink side by side.
// u_add.y is 8 bits wide (net s), u_reg.d is 4 bits wide (net d_w driven from
// a[3:0]).  Re-pointing u_reg.d at u_add.y is therefore a real width mismatch.
module add8(input [7:0] a, input [7:0] b, output [7:0] y);
  assign y = a + b;
endmodule

module reg4(input clk, input [3:0] d, output reg [3:0] q);
  always @(posedge clk) q <= d;
endmodule

module m(input clk, input [7:0] a, input [7:0] b,
         output [7:0] sum, output [3:0] q);
  wire [7:0] s;
  wire [3:0] d_w;
  add8 u_add(.a(a), .b(b), .y(s));
  assign sum = s;
  assign d_w = a[3:0];
  reg4 u_reg(.clk(clk), .d(d_w), .q(q));
endmodule
