module top(input [7:0] a, output [7:0] y);
  buf8 u_buf(.a(a), .y(y));
endmodule
