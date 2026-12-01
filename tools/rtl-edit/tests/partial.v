module m(input [3:0] a, input [3:0] b, output [3:0] y);
  assign y[1:0] = a[1:0];
  assign y[3:2] = b[3:2];
endmodule
