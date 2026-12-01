module m(input clk, rst, d, output reg q);
  always @(posedge clk) begin
    if (rst) begin q <= 1'b0; end
    else begin q <= 1'b1; q <= d; end
  end
endmodule
