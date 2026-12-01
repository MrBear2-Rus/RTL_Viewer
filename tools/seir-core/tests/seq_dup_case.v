module m(input clk, sel, input [3:0] a, output reg [3:0] q);
  always @(posedge clk) begin
    case (sel)
      1'b0: q <= a;
      1'b0: q <= 4'b0000;
      default: q <= 4'b0000;
    endcase
  end
endmodule
