// Fixture for U5.11 fragment extraction: a combinational loop that survives the
// declared hierarchy/proc/opt_clean flow (no `opt`), so the induced subgraph of a
// selection over both cells is cyclic.
// w1 = a ^ w2 and w2 = b & w1 feed each other; extracting the two cells must be
// refused because this layer has no sequential model that could break the loop.
module top(input a, input b, output y);
  wire w1;
  wire w2;
  assign w1 = a ^ w2;
  assign w2 = b & w1;
  assign y = w1;
endmodule
