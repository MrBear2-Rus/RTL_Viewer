module m #(parameter W=4) (input [W-1:0] a, output [W-1:0] y);
  assign y = a;
endmodule
module top(input [3:0] p, input [7:0] q, output [3:0] y0, output [7:0] y1);
  m #(.W(4)) u0(.a(p), .y(y0));
  m #(.W(8)) u1(.a(q), .y(y1));
endmodule
