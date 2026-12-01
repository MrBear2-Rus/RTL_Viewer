# rtl-edit — S2 编辑提升的研究门（不是编辑器）

对**受控的运算符替换**做端到端检查：源码补丁是否既实现意图、又不破坏未选输出。它复现先导 R9 的结论——只改共享单元、只验目标输出会被接受；一旦把"保持域"独立证明，就会被拒。

## 方法

1. `rtl-sync` 把目标 cell 解析成源候选区间（span）。多候选且没给 `--site` → **拒绝**（退出码 3）。
2. 在 span 内做一次字面替换（`--from` → `--to`），得到候选源补丁；同时按 `--new-type` 生成"图级改网表"版本（先导 R9 的 naive_graph_edit）。
3. 三个 miter（`miter -equiv -flatten -make_outcmp`，Yosys `cmp_x = 1` 表示相等）：

| 检查 | 比较对象 | 证明 |
|---|---|---|
| 保持域 | gold（原设计） vs 源补丁 | `cmp_<frame> 1` 必须成立 |
| 意图目标 | naive（图级改） vs 源补丁 | `cmp_<target> 1` 必须成立 |
| 门禁复现 | gold vs naive | 必须**失败**（否则用例证明不了任何事） |

4. 任一不符 → 退出码 2/4，并保留反例日志。

## 用法

```powershell
python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-edit/edit_harness.py `
    --source Lab_Bear2/RTL_Viewer_Bear2/Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-edit/tests/shared.v `
    --netlist out/shared.json `
    --cell '$add$shared.v:3$2' --from + --to - --new-type '$sub' `
    --target z --frame y --workdir out/run1
python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-edit/verify_edit.py
```

`shared.v`（`y=a+b; z=a+b;`）实测：

```text
  [PASS] source patch keeps frame
  [PASS] source patch matches the intended graph edit (target)
  [PASS] naive graph edit breaks frame (expected)
```

`multi.v` 的 `$procmux` 有两条源候选，未给 `--site` 时输出 `AMBIGUOUS: 2 candidate spans ...` 并退出 3。

## 两个必须记住的工程事实

1. **Yosys 的 `sat` 证明失败时退出码仍是 0**，只在日志写 `FAIL!`。门禁必须解析日志（这里匹配 `no model found: SUCCESS`），否则所有拒绝都会变成"通过"。
2. `-q` 会把日志掐掉，同样让门禁失效；本工具因此不带 `-q`。

## Lift（第 2 步，已完成）

把图上的意图落到源码节点，**不生成补丁、不写文件**：

```powershell
python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-edit/lift.py --intent replace-op `
    --source x.v --netlist x.json --astmap x.ast.json --map x.map.json `
    --cell '$add$…' [--site N] [--json]
python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-edit/lift.py --intent rewire ... --signal y [--site N] [--json]
```

| 意图 | 匹配规则 | 输出 |
|---|---|---|
| `replace-op` | 单元 span ↔ AST 运算符节点：先找**完全相等**，再找互相包含（取最小） | 运算符节点区间、文本、所属语句（`lvalue`/`lvalue_range`） |
| `rewire` | 信号名 ↔ `AST_ASSIGN`/`ASSIGN_EQ`/`ASSIGN_LE` 的 `lvalue` | rvalue 节点区间、文本、所属语句 |

退出码：`0` 唯一命中；`2` 输入错误；`3` 多候选需 `--site`；`4` 落不到源码（生成对象 / `$mux` 这类非运算符 / 跨文件）。

实测（`verify_lift.py`）：

- `assign.v` → `AST_ADD`，文本 `a + b`，语句 `y`；
- `shared.v` → 合并后的唯一候选落在 `z` 那条（`a + b`），不会把两条 assign 混在一起；
- `multi.v` 的 `$mux` → 退出 4（明确拒绝，不硬套运算符）；
- `ifelse.v` `rewire y` → 两条候选，未给 `--site` 退出 3；`--site 0` 得到 rvalue `a`、语句 `AST_ASSIGN_LE`；
- `bitselect.v` `rewire y` → rvalue `a[2:1]`、`lvalue_range [1,0]`。

> 选择器（`a[2:1]`）在 AST 里是标识符的子节点且没有位置，AST 导出里已把标识符区间扩展到选择器；否则 Lift 只能拿到 `a`。

## Patch（第 3 步，已完成）

把 Lift 的落点变成候选补丁，并逐个验证语法/结构：

```powershell
python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-edit/patch.py --intent replace-op `
    --source x.v --netlist x.json --astmap x.ast.json --map x.map.json `
    --cell '$add$…' --new-op - [--site N] --workdir out
python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-edit/patch.py --intent rewire ... --signal y `
    --new-expr "a - b" [--site N] --workdir out
```

| 候选 | 策略 | 说明 |
|---|---|---|
| `P0` | expression | 只替换 depth-0 的运算符 token（最小 diff） |
| `P1` | statement | 替换整条 rvalue；可用 `--new-expr` 覆盖（"只改这一处 use"的拆分策略） |

> P1 目前不新增声明：向量左值直接换 rvalue 就能与共享表达式分开。需要新增 wire 的形态（拼接左值、多驱动）留到后续，先拒绝。

每个候选落到 `candidate_<id>.v`，跑 `read_verilog → hierarchy -check → proc → check -assert`；失败标记 `rejected` 并保留日志，全部被拒时退出 5。结果写 `patch_result.json`。

实测（`verify_patch.py`）：

- `shared.v`：P0/P1 都只把 `z` 改成 `a - b`，`y = a + b` 原样；P0 的字节 diff **落在目标语句区间内**；
- `bitselect.v`：`rewire y` → 补丁保留选择器 `~a[2:1]`；
- `ifelse.v`：`--site 0` → `y <= a ^ b;`，`check -assert` 干净；
- `multi.v` 的 `$mux`：在生成补丁前就被 Lift 拒绝（退出 4）；
- 坏表达式 `a +`：两个候选都被 `check` 拒绝（退出 5）。

## Gate（第 4 步，已完成）

`patch.py` 默认对每个语法通过的候选自动跑 `edit_harness.validate_patch`：

- **目标推断**：`replace-op` 取语句的 `lvalue`，`rewire` 取 `--signal`；必须是顶层输出，否则 `checked=false` 并注明原因（不假装验过）。
- **保持域推断**：其余顶层输出。
- **两种模式**：
  - `replace-op` 有参考模型：按 `--new-op` 推导单元类型（或 `--new-type` 覆盖）生成图级改网表，证明 `cmp_target 1`；
  - `rewire` 分两档：
    - 纯组合 `assign`：用新表达式生成参考模块（实例化原顶层、目标输出改由 `expr` 驱动）→ `matches-reference`，实测能把"参考表达式写错"判红；
    - 顺序/控制流（`<=`/`=`、if/else 分支）：模块级参考不可靠（只改一个分支不等于整模块改成该表达式），改用 `matches-structure`——对补丁重建 AST 再 lift，读回表达式做结构比对。
- **顺序逻辑用有界时序等价**：设计含 `$dff` 等状态单元时，frame 检查改用 `sat -seq 2 -set-init-zero`（从全零初态比较 2 拍），结果标 `sequential=true`。这是有界检查，不是无界证明。

> 证明结果是三态：`proved` / `counterexample` / `error`。只有 `counterexample` 才算"目标确实变了"；`error` 一律标未检查。这个区分是必须的——Yosys 的 `sat` 遇到 `$dff` 会导入失败，旧版逻辑会把失败误判成"改对了"。

门禁结论写进 `patch_result.json` 的 `validation`；被拒的候选 `accepted=false`，退出码仍按"是否有可接受候选"给。

反例（`verify_patch.py`）：把 `shared.v` 的 `y` 一起改成 `a - b`——语法合法、`check` 也过，但 `frame_ok=false`，被门禁拒绝。

`--no-validate` 只做语法/结构检查，用于调试补丁文本本身。

## UI（第 5 步，已完成）

`rtlviewer` 的拖拽手势直接复用本工具的流水线：

- 在图上按住一根连线，拖到**输出端口**松开 → 取驱动节点的源码表达式作为 `--new-expr`，输出端口名作为 `--signal`；
- 工具链依次跑 `rtl-engine --astmap` → `rtl-sync index` → `patch.py`，弹窗显示候选与门禁结论；
- 应用候选时先写 `<源文件>.bak`，再覆盖并重载；歧义（多个赋值）直接拒绝，不猜。

无头入口（与 GUI 同一函数，便于回归）：

```powershell
build-local\rtlviewer.exe --rewire-sta tools\rtl-edit\tests\seq.v top y a-b $env:TEMP\rw
python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-edit/verify_ui.py
```

实测：`seq.v` 拖 `z` 的连线到 `y` → 候选 `y <= a-b` 通过（时序 frame `z` 保持）；`ifelse.v` 因两处赋值退出 3 且不写候选。

## 边界（研究门，不是产品功能）

- 只支持"一个运算符 token 的替换"；不做结构重写、位宽变化、跨语句移动。
- 不做自动消歧、不做源补丁综合：多候选只能人工 `--site`。
- miter 前会 `flatten`，所以检查的是**行为**，不涉及层次/命名一致性。
- SAT 限时 20 s；超时按失败处理。
- 不含 X/Z、多时钟、存储器语义；结论只对给定样例与建模范围成立。
