// T1.2: one definition, two parameter specialisations, two instances.
// Top instantiates the parameterised adder twice with different widths, which
// makes Yosys emit two `$paramod$...` definitions.  The layer must keep
// definition, instance and specialisation distinguishable.
module padd #(parameter W = 4) (input [W-1:0] a, input [W-1:0] b,
                                output [W-1:0] y);
  assign y = a + b;
endmodule

module top(input [3:0] a4, input [3:0] b4, input [7:0] a8, input [7:0] b8,
           output [3:0] y4, output [7:0] y8);
  padd #(.W(4)) u_small(.a(a4), .b(b4), .y(y4));
  padd #(.W(8)) u_wide(.a(a8), .b(b8), .y(y8));
endmodule
