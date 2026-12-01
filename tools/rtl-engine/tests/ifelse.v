module m(input clk, input [3:0] a, b, output reg [3:0] y);
  always @(posedge clk) begin
    if (a > b) y <= a;
    else       y <= b;
  end
endmodule
