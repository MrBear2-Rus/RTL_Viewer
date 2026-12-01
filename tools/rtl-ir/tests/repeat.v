module m(input [3:0] a, output [7:0] y);
  assign y = {2{a}};
endmodule
