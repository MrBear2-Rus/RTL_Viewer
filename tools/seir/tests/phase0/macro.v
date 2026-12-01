`define OP(x) ((x) + 1)
module m(input [3:0] a, output [4:0] y);
  assign y = `OP(a);
endmodule
