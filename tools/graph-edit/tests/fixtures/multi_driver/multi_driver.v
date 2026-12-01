// Fixture: two module outputs bound to the same 1-bit wire.
// u_a.o and u_b.o both drive w, so the projected graph must report two drivers
// for that net and raise NET_MULTIDRIVER.  Yosys 0.49 accepts the two module
// outputs on one wire (no error, no warning), which keeps this fixture inside
// the plain read_verilog -> hierarchy -> proc -> opt_clean flow.
module buf1(input i, output o);
  assign o = i;
endmodule

module m(input a, input b, output w);
  buf1 u_a(.i(a), .o(w));
  buf1 u_b(.i(b), .o(w));
endmodule
