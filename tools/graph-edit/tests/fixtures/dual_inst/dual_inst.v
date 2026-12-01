// T1 acceptance: two instances of the *same* module definition.
// Editing one instance's connection must not touch the other instance, while a
// change to the shared definition affects both.
module child(input [3:0] i, output [3:0] o);
  assign o = i + 4'd1;
endmodule

module top(input [3:0] a, input [3:0] b, output [3:0] x, output [3:0] y);
  child u_a(.i(a), .o(x));
  child u_b(.i(b), .o(y));
endmodule
