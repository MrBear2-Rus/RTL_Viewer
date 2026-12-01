module m(input clk, rst, sel, input [3:0] a, b, output reg [3:0] q);
  always @(posedge clk) begin
    case (sel)
      1'b0: q <= a;
      1'b1: q <= b;
      default: q <= 4'b0000;
    endcase
  end
endmodule
