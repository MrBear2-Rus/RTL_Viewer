module top(input clk, input a, output reg y);
  initial y = 1'b1;
  always @(posedge clk) y <= a;
endmodule
