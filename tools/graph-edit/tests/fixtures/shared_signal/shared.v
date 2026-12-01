// Fixture: one expression with several use sites.
// y, z and w all observe the same additive expression, so opt_merge folds the
// two $add cells into one cell whose output is used three times.  `${top}` is m.
module m(input [7:0] a, input [7:0] b, input sel,
         output [7:0] y, output [7:0] z, output [7:0] w);
  assign y = a + b;
  assign z = a + b;
  assign w = y;
endmodule
