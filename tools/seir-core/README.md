# seir-core：Phase 1 原型（单模块定宽组合子集）

状态：**Phase 1 声明子集 gate 通过（2026-11-13）；不接 GUI、不写用户源码、不是生产语义权威。**

范围：

- 单文件、单模块；
- 定宽、2-state、unsigned；
- 连续 `assign`；
- 表达式：`~ + - & | ^`、括号、带宽度字面量（`4'd3`、`8'hff`）；
- 显式 `truncate` / `zero_extend` 转换节点；
- 端口方向、位宽、表达式结果类型、字节 origin；
- 显式拒绝：宏/include、多模块、参数、signed、四态、位选/拼接、always/if/case、多驱动、无驱动输出。

未实现（不要从本原型推断）：

- Phase 0 的完整前端证据；
- SEIR 事务、EditIntent、PatchPlan、ProofManifest；
- RelationGraph、Mapping、ViewContract；
- 不可变 shard 存储、持久化 WAL、GUI 接入；
- 跨版本身份；当前 ObjectId 是 `uuid5(snapshot,path)`，只保证同一快照内稳定，是原型级替代。

## 命令

```powershell
python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/tools/seir-core/phase1_gate.py
python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/tools/seir-core/seir_core.py `
  --source tools/seir-core/tests/assign.v --top m --out seir.json

python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/tools/seir-core/verify_seir_core.py
```

回归覆盖：

- 端口方向/宽度；
- 加法表达式与 origin；
- 截断、零扩展、带宽度字面量；
- 显式拒绝；
- 确定性版本；
- 1000 个随机组合表达式与独立 evaluator 对拍。


## Immutable shard store

`seir_store.py` stores a version manifest plus content-addressed module/snapshot
shards. It verifies shard SHA-256 and recomputes the version ID on load; tampered
shards/manifests are rejected. This is a JSON prototype, not a production WAL.

```powershell
python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/tools/seir-core/verify_seir_store.py
```


## Read-only structural projection

`seir_view.py` projects a typed module into `sigflow.seir-view/0.1`:

- nodes: input/output/operator/constant/convert;
- edges: operand pins (`lhs`/`rhs`/`in`) and output;
- `derivedFrom` semantic IDs and byte origins on every node;
- `ViewContract` marks unsupported queries and has `checker_ref=null` (no proof).

It is a Phase-2 prototype, not the Canvas adapter.

```powershell
python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/tools/seir-core/seir_view.py `
  --source tools/seir-core/tests/assign.v --top m --out view.json
python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/tools/seir-core/verify_seir_view.py
```


## Phase 3 edit prototype

`seir_edit.py` provides `EditIntent -> EditOp -> PatchPlan` for binary operator
replacement and use-site read rewire. It emits a byte-local patch and never
writes source files. The candidate is reparsed and checked with an independent
reference (exhaustive up to 4096 input combinations, otherwise fixed-seed
sampling); frame outputs must be unchanged. `check_status` is derived from the actual mode (`checked_exhaustive` or
`checked_sampled`), and sampled plans are not applicable in the GUI. The
reference also checks the candidate against the intended new IR, not merely
that the target output changed.

```powershell
python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/tools/seir-core/verify_seir_edit.py
```


## Phase 3 GUI bridge

`seir_edit_cli.py` emits the checked plan consumed by the Viewer's
`SEIR: Replace Operator...` menu. The Viewer previews it in `CandidateDialog`,
then applies through `AtomicReplace` with backup/history; source reload and
undo/redo remain the existing paths. This is still a declared-subset GUI
candidate, not a physical-mouse or production-WAL claim.


## Phase 4 relation prototype

`seir_relation.py` stores versioned many-to-many relations. `resolve_cell`
returns every source candidate; multiple candidates raise `Ambiguous`, and a
changed artifact hash invalidates the mapping. This is an explicit test-level
prototype, not automatic Yosys pass instrumentation.


## Phase 4 automatic mapping

`seir_mapping.py` runs the engine twice (`optimize=false/true`) and derives
merge/lower relations from output-port bit aliases. It is an automatic
port-alias mapping, not full Yosys pass instrumentation; internal nets,
hierarchy/parameters and cross-pass rewrites remain out of scope.


## Phase 5 sequential prototype

`seir_sequential.py` parses one edge-triggered `always` block with a synchronous
zero reset, `if/else`, and one NBA. `seir_behavior.py` extends this to multiple output regs, a single
`case/default`, and blocking/NBA sequencing; blocking updates are visible in
the same cycle, NBA updates at the end of the cycle. `verify()` is a bounded reference over a
reset cycle plus data cycles; async reset, latch, case, and nonzero init are
explicitly rejected. It is not wired into the Viewer and is not an unbounded proof. `verify_yosys_sequential.py`
checks DFF/mux/pmux structure against Yosys as an independent structural
countercheck, not equivalence.


## Phase 6 edit admission

`RelationGraph.require_editable(expr)` and `seir_edit.begin(..., mapping=graph)`
refuse edits when the optimized mapping is ambiguous, incomplete, missing,
eliminated, hierarchical/flattened, or a technology cell. Automatic mapping
carries `cell_types`; the CLI derives it before producing a plan.
