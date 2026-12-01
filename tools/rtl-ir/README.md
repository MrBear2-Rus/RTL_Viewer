# rtl-ir：bit 级导入探针（不是 SEIR）

本目录只是 Yosys JSON 的 bit/连接导入探针，用于固定以下事实：

- 同一 bit 在 `{2{a}}` 中会出现在多个 packed position；
- alias 是一驱动多 sink；
- 双输出、黑盒、常量、undriven、multi-driver、参数化特化的 JSON 形态；
- 旧 `bitOwner` 单 owner 会丢失哪些信息。

它**不是** `docs/architecture/rtl-editing-ir/` 所定义的 SEIR：

- 没有 typed `Expr` / `Statement` / `Process`；
- 没有不可变版本、ObjectId、SemanticKey、ContentFingerprint；
- 没有 Transaction / EditIntent / PatchPlan / ProofManifest；
- 没有多对多 provenance 与完整性等级；
- 不构成语义权威，也不得被 Viewer 当作可写 IR。

SEIR 的权威设计、Phase 0 退出门和阶段 1 的 `seir-core` 范围以
`docs/architecture/rtl-editing-ir/` 为准。本目录的 `verify_ir.py` 仅作为
bit 导入回归和 fixture 证据保留。
