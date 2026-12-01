module a(input x, output y); assign y = x & 1'b1; endmodule
module b(input x, output y); assign y = ~x; endmodule
module top(input p, input q, output ya, output yb);
  a ua(.x(p), .y(ya));
  b ub(.x(q), .y(yb));
endmodule
