// Fixture: the parameter changes only an unused internal signal, so the
// instance output is unobservable and a parameter edit cannot affect top outputs.
module addup #(parameter W = 4) (input [7:0] a, output [7:0] y);
  wire [W-1:0] t = a[W-1:0];
  assign y = a;
endmodule

module top(input [7:0] a, output [7:0] y);
  wire [7:0] t;
  (* keep *) addup #(.W(4)) u_spare(.a(a), .y(t));
  assign y = a;
endmodule
