// Fixture: preprocessor branch plus a generate for loop.
// With FEATURE defined the loop elaborates two leaf instances; the scanner
// still treats the whole generate block as opaque (see NOTES.md).
module leaf(input i, output o);
  assign o = i;
endmodule

module m(input [1:0] d, output [1:0] q);
`ifdef FEATURE
  genvar gi;
  generate
    for (gi = 0; gi < 2; gi = gi + 1) begin : gen_leaf
      leaf u_leaf(.i(d[gi]), .o(q[gi]));
    end
  endgenerate
`else
  assign q = d;
`endif
endmodule
