// T1.6: read-only IP.  `ip_core` is a blackbox with no body, so the layer can
// display the instance but must refuse to edit inside it.
(* blackbox *)
module ip_core(input [7:0] a, output [7:0] q);
endmodule

module top(input [7:0] a, output [7:0] q);
  ip_core u_ip(.a(a), .q(q));
endmodule
