module m(input clk, sel, d, output reg q);
  always @(posedge clk) begin
    case (sel)
      1'b0: begin
        q <= 1'b1;
        if (d) q <= 1'b0;
      end
      1'b1: q <= 1'b0;
      default: q <= 1'b0;
    endcase
  end
endmodule
