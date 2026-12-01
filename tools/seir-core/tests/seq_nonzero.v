module m(input clk, rst, input [3:0] d, output reg [3:0] q);
  always @(posedge clk) begin
    if (rst) q <= 4'b0001;
    else q <= d;
  end
endmodule
