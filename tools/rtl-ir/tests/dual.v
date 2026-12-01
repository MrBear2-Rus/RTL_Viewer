module dual(input a, output y0, output y1);
  assign y0 = a;
  assign y1 = ~a;
endmodule
module top(input a, output y0, output y1);
  dual u(.a(a), .y0(y0), .y1(y1));
endmodule
