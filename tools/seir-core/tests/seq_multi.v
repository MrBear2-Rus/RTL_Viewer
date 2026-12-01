module m(input clk, rst, input [3:0] d, e, output reg [3:0] q, r);
  always @(posedge clk) begin
    if (rst) begin q <= 4'b0000; r <= 4'b0000; end
    else begin q <= d; r <= e; end
  end
endmodule
