module top(input clk, input [3:0] a, b, output reg [3:0] y, z);
  always @(posedge clk) begin
    y <= a + b;
    z <= a - b;
  end
endmodule
