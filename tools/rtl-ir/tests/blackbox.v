(* blackbox *)
module bb(input a, output y);
endmodule
module top(input a, output y);
  bb u(.a(a), .y(y));
endmodule
