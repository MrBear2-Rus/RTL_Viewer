// Fixture: three hierarchy levels.
// top -> u_mid (module mid) -> u_leaf0/u_leaf1 (module leaf).  Each leaf drives
// its own 1-bit output so no vector net is driven bit-wise, which keeps the
// graph free of spurious NET_MULTIDRIVER reports.
module leaf(input i, output o);
  assign o = i;
endmodule

module mid(input [1:0] d, input sel, output q0, output q1);
  leaf u_leaf0(.i(d[0] ^ sel), .o(q0));
  leaf u_leaf1(.i(d[1]), .o(q1));
endmodule

module top(input [1:0] a, input sel, output y0, output y1);
  mid u_mid(.d(a), .sel(sel), .q0(y0), .q1(y1));
endmodule
