module top(input clk, input rst, input a, output reg y);
  always @(posedge clk or posedge rst)
    if (rst) y <= 1'b0;
    else     y <= a;
endmodule
