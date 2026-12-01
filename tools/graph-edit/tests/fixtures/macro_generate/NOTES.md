# macro_generate fixture notes

Project: `project.json`, top `m`, one file `macro_generate.v`, frozen synth id
`hier-proc-optclean` with passes `hierarchy -check -top {top}`, `proc`,
`opt_clean`, and `defines: ["FEATURE"]`.

## What Yosys 0.49 elaborates

* Definitions: `m` and `leaf` (Yosys src `macro_generate.v:8.1-19.10` and
  `macro_generate.v:4.1-6.10`).
* `m` has no operator cells; its two instances are the unrolled generate loop:
  * `gen_leaf[0].u_leaf` (module `leaf`), `.i(d[0])`, `.o(q[0])`
  * `gen_leaf[1].u_leaf` (module `leaf`), `.i(d[1])`, `.o(q[1])`
* `m` ports: `d` input (2 bits), `q` output (2 bits); netnames `d` and `q`.
* The `else` branch (`assign q = d`) is removed by the preprocessor because
  `FEATURE` is defined.  In a scratch copy without the define the generate block
  vanishes, `q` just aliases the `d` bits, and `leaf` is not elaborated at all.

## What the scanner cannot address

`sg_source.scan_module(..., "m")` reports `instances == ()` and a single opaque
span `((331, 457),)` for the whole `generate ... endgenerate` region
(`sg_source._scan_body` treats `generate` as opaque).  Consequently:

* `ModuleSpan.instance("u_leaf")` raises
  `SourceScanError: no instance named 'u_leaf' in module 'm'`.
* `ModuleSpan.instance("gen_leaf[0].u_leaf")` raises
  `SourceScanError: no instance named 'gen_leaf[0].u_leaf' in module 'm'`.
* Both elaborated copies carry the *same* Yosys `src` attribute
  (`macro_generate.v:13.12-13.40`), so the graph has two instance objects that
  point at one identical origin span.  There is no per-copy source span to
  select; an edit that addresses "the instance declaration in the source" cannot
  tell the two copies apart.

Still addressable: the module definitions and their spans, the ports of `m`
(`d`, `q`) with their declaration spans, the netnames `d`/`q` with their src,
and every instance pin/connection (those come from the netlist, not the
scanner).  Instance *declaration text* inside `generate` is not.

## Observed graph invariant (model artifact, not an RTL error)

The projected graph reports one blocking issue:

```
NET_MULTIDRIVER: net q has 2 drivers: gen_leaf[0].u_leaf.o, gen_leaf[1].u_leaf.o
```

`q` is one 2-bit net (bits 4 and 5); `gen_leaf[0]` drives bit 4 and
`gen_leaf[1]` drives bit 5, i.e. disjoint bits, which is correct RTL.  The
invariant counts driver *connections per net*, not per bit
(`Graph.drivers_of_net` returns every connection whose bits intersect the net),
so any vector net assembled bit-wise from two ports is flagged.  Do not read
this as a real multiple drive; it is the net-level driver check being
conservative for vector nets.
