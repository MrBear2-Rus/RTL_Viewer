module m(input a, b, sel, output reg y, output reg z);
  always @* begin
    if (sel) y = a;
    else     y = b;
  end
  always @* begin
    case (sel)
      1'b0: z = a & b;
      default: z = a | b;
    endcase
  end
endmodule
