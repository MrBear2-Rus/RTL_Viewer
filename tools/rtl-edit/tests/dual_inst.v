module child(input a, output y); assign y = a; endmodule
module top(input p, input q, output y0, output y1);
  child u0(.a(p), .y(y0));
  child u1(.a(q), .y(y1));
endmodule
