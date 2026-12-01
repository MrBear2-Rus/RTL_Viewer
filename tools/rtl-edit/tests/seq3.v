module top(input clk, input a, output reg y);
  reg x1, x2, x3;
  always @(posedge clk) begin
    x1 <= a; x2 <= x1; x3 <= x2; y <= x3;
  end
endmodule
