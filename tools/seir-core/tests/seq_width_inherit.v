module m(input clk, rst, input [3:0] d, output reg q);
  always @(posedge clk) begin
    if (rst) begin q <= 1'b0; end
    else begin q <= d; end
  end
endmodule
