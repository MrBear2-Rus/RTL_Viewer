# rtl-sync — 图码双向同步的源范围索引（第一片）

把 `yosys write_json` 的网表对象映射到源文件的**字节区间**，并提供两个方向的查询：

- 图 → 码：`node <对象>` → 该对象的所有 span（可多值、可标记 coarse/ambiguous）
- 码 → 图：`at <offset | 行.列>` → 覆盖该位置的所有对象（最内层优先）

本目录只做 **S0（定位）/ S1（选择同步）** 的数据地基：不依赖 Yosys 组件、不链接 `Lab_Bear2/RTL_Viewer_Bear2/Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-engine`、不改上游源码。规划背景见
[docs/graph-code-sync-plan.md](../../docs/graph-code-sync-plan.md)。

## 构建

```powershell
# PATH 里没有 make 时显式指定 MinGW（与 build-local/rtl-engine 用的是同一套）
cmake -S Lab_Bear2/RTL_Viewer_Bear2/Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-sync -B build-local/rtl-sync -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release `
      -DCMAKE_CXX_COMPILER="E:/download/x86_64-12.2.0-release-posix-seh-rt_v10-rev0/mingw64/bin/g++.exe" `
      -DCMAKE_MAKE_PROGRAM="E:/download/x86_64-12.2.0-release-posix-seh-rt_v10-rev0/mingw64/bin/make.exe"
cmake --build build-local/rtl-sync -j 6
build-local\rtl-sync\rtl-sync-selftest.exe
python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-sync/verify.py
```

依赖：仓库内 `3rd/nlohmann/json.hpp`；端到端脚本另外用到仓库自带 Yosys（`external/fpga-tools/runtime/yosys`）。

## 用法

```powershell
rtl-sync index <netlist.json> --source <file.v> [--source <more.v>] [--stage rtl]
                              [--out map.json] [--producer S] [--passes a,b] [--top T]
                              [--bit-budget N] [--strict] [--json] [--strip-bom]
                              [--no-bits] [--max-diag N]
rtl-sync at    <map.json> (--offset N | --line L --col C) [--file F] [--json]
rtl-sync node  <map.json> [cell:|wire:|port:|module:]<name> [--module M] [--json]
rtl-sync module <map.json> <module> [--json]
rtl-sync bit   <map.json> <bit-id|0|1|x|z> [--module M] [--json]
rtl-sync net   <map.json> <net-name> [--module M] [--json]
rtl-sync stats <map.json> [--json]
```

退出码：`0` 成功；`1` 用法错误；`2` 输入/数据错误；`3` 查询无结果；`4` `--strict` 发现质量问题。

### 真实输出（`Lab_Bear2/samples/probe`）

```text
$ rtl-sync index Lab_Bear2/RTL_Viewer_Bear2/Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-sync/tests/out/probe.json --source Lab_Bear2/samples/probe/probe.v
source   Lab_Bear2/samples/probe/probe.v (1110 bytes, 39 lines, sha256 298215e45d2b62d9)
netlist  sha256 2e96f8caf307efda
stage    rtl
objects  modules 2  cells 8  nets 15  ports 8
spans    entries 33  with_src 33  coarse 2  ambiguous 0
issues   no_src 0  sentinel 0  bad_format 0  out_of_bounds 0  path_mismatch 0
```

```text
$ rtl-sync at Lab_Bear2/RTL_Viewer_Bear2/Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-sync/tests/out/probe.map.json --line 27 --col 25
offset 807 == 27.25
  [   804..817   ] Expression     27.22            probe|cell|$eq$Lab_Bear2/samples/probe/probe.v:27$4
      "cnt_a == 4'hF"
  [   416..1108  ] ModuleHeader   14.1             probe|module|probe
      "module probe (\n    input  wire clk, …"
```

最内层优先：13 字节的表达式排在 692 字节的模块头之前。`node` 的输出同构：

```text
$ rtl-sync node …/probe.map.json 'cell:$eq$Lab_Bear2/samples/probe/probe.v:27$4'
subject cell:$eq$Lab_Bear2/samples/probe/probe.v:27$4  (1 span)
  [   804..817   ] Expression     27.22            probe|cell|$eq$…$4
      "cnt_a == 4'hF"
```

## 已固化的 Yosys 口径（都有源码/实测依据）

| 事实 | 依据 | 本工具的处理 |
|---|---|---|
| `src` 形如 `file:l.c-l.c`，`[first, last)` 半开 | `frontends/ast/ast.cc:1071` | 按字节区间解析；`end` 不包含 |
| 列号是**字节**计数 | 实测：行内 `/* 中文 */` 后 `$and` 得 `2.33-2.38`，按码点应为 25–30 | 行索引与列换算全部按字节 |
| `src` 可多值，`|` 分隔，可含 `0.0-0.0` 哨兵 | `kernel/rtlil.cc:690-716`；实测 `$procmux` | 拆分为候选集；哨兵丢弃并计入 `sentinel`，同 subject 多 span 标 `ambiguous` |
| 时序单元是**块级** span | `passes/proc/proc_dff.cc:85/98/120` | `$dff*` / `$adff*` / `$dlatch` 等标 `coarse=true` |
| 实例 cell 的 span 从**实例名**开始，不含模块类型名 | 实测 `probe.v:24.22` → `u_cnt_a (.clk…` | 不假设 span 含 `counter` |
| UTF-8 BOM 会被前端直接拒收 | 实测：带 BOM 的 `read_verilog` → `Module 'b' not found!` | `index` 遇 BOM 返回 2，除非显式 `--strip-bom` |
| 行只按 `'\n'` 切分 | `frontends/verilog/verilog_lexer.l:82-86` 只对 `'\n'` 递增行号 | `lines[]` 按 `'\n'`；`'\r'` 只作行内字节 |
| 拍平后 `$scopeinfo` 携带 `cell_src`/`module_src` | `passes/techmap/flatten.cc:254-280` | 已建 `ScopeinfoCell` / `ScopeinfoModule` 两类 span（`proc; opt; flatten` 检查点实测导入成功） |
| JSON 的 bit 编号是**按模块**各自分配的 | 实测：子模块 `cnt` 与父模块 `cnt_a` 都编号 5..8，直接拼会串号 | 位级索引键用 `module#bit`；net 键用 `module#net` |
| pass 造的 `$`-名对象没有 `src` | 实测 `$auto$opt_dff.cc:195:make_patterns_logic$28`、`$procmux$12_Y` | 归类 `generated`，`detail` 指出 pass（`opt_dff.cc:195` / `procmux`），不混进 `no_src` |

## map JSON（`sigflow.sourcemap/1`）

```json
{ "schema": "sigflow.sourcemap/3", "stage": "rtl",
  "netlist_sha256": "…", "mapping_id": "…", "bits_auto_skipped": false,
  "source": { "path": "…", "norm": "…", "sha256": "…", "bytes": 1110, "bom": 0, "lines": 39 },
  "sources": [ { "path": "…", "norm": "…", "sha256": "…", "bytes": 1110, "bom": 0, "lines": 39 } ],
  "stats": { "entries": 33, "coarse": 2, "ambiguous": 0, "no_src": 0, "generated": 0,
             "bits": 28, "multi_driver_bits": 0, "const_bits": 2, "undriven_bits": 0, "…": 0 },
  "lines": [0, 60, 97, "…"],
  "entries": [ { "start": 804, "end": 817, "file": "<norm>", "kind": "Expression",
                 "prov": "cell_src", "coarse": false, "ambiguous": false,
                 "subject": { "module": "probe", "kind": "cell", "name": "$eq$…", "hdlname": "" } } ],
  "nets": { "probe#cnt_a": ["probe#5", "probe#6", "probe#7", "probe#8"] },
  "bits": { "probe#5": { "kind": "wire", "owners": [
                { "module": "probe", "object_kind": "cell", "name": "u_cnt_a",
                  "hdlname": "", "pin": "cnt", "index": 0 } ] } },
  "diagnostics": [ { "subject": "…", "object": "cell …", "reason": "generated",
                     "detail": "opt_dff.cc:195" } ] }
```

`diagnostics.reason` 取值：`no_src` / `generated` / `sentinel` / `bad_format` / `no_line` /
`out_of_bounds` / `path_mismatch` / `bits_skipped`。`schema/1`、`/2` 仍可读（`/1` 无位级索引；`/2` 无多文件 `sources`）。

## P1：多文件与版本化映射（已完成）

| 能力 | 实现 |
|---|---|
| 多文件源集合 | `SourceSet`（按规范化路径去重）；每个 `Entry` 带 `file`；偏移以"某个文件"为坐标系 |
| CLI | `--source` 可重复；`at --file F` 指定坐标系；`sources` 数量与逐文件 hash 写进 map |
| 反向查询 | `LocateAt(offset, file)`；`--file` 永远只返回该文件里的 span，不跨文件猜 |
| MappingId | `sha256(netlist_sha ‖ SignatureOf(sources) ‖ producer ‖ passes ‖ top ‖ stage)`；同输入稳定、换 pipeline 必变 |
| bit 预算 | 预估 bit 数超 `--bit-budget`（默认 20000）时自动跳过位级索引，`bits_auto_skipped=true` 且留 `bits_skipped` 诊断 |
| viewer | 打开主文件时自动收集 netlist 里出现过的 `src` 文件；命令行可追加源文件（`rtlviewer main.v extra.v`）；`include` 通过给 yosys 加 `verilog_defaults -add -I<dir>` 解析 |

实测：两个独立模块文件（`mf_leaf.v` + `mf_top.v`）→ `12 spans`、`sources 2`、`path_mismatch 0`、`at --file` 只命中本文件；`mapping_id` 在相同输入下相同、`--passes` 变化时不同；`--bit-budget 1` 自动降级。

## P3：位级归属与保真（已完成）

| 能力 | 实现 |
|---|---|
| 位级归属 | 每个输出连接位 → `{subject, pin, bit_index}`；**多驱动保留候选数组**，不覆盖 |
| 常量/未驱动 | 常量位（`"0"/"1"/"x"/"z"`）单独建条目；没有任何驱动者的位标 `undriven` |
| 命名空间 | bit 键 = `module#<JSON bit>`，net 键 = `module#<name>`（JSON 的 bit 编号按模块分配，见上表） |
| 生成对象归因 | 无 `src` 且形如 `$auto$<pass>.cc:…$N` 或 `$<pass>$N…` 的对象 → `generated` + pass 名 |
| 实例路径 | `ModuleLocation{paths[], ambiguous, truncated}`；`$paramod\counter\W=…` 保留 `hdlname=counter`；flatten 检查点由 `$scopeinfo` 推出同样的 `probe/u_cnt_a`、`probe/u_cnt_b` |
| 大设计裁剪 | `index --no-bits` 跳过位级索引，span 表不受影响 |
| flatten 检查点 | `proc; opt; flatten` 的 `$scopeinfo` 导入为 `ScopeinfoCell` / `ScopeinfoModule`，保留实例名与子模块头 span |
| 新查询 | `module <map> <name>`、`bit …`、`net …` |

实测（`probe`）：`bits total 28 · multi-driver 0 · const 2 · undriven 0`；`cnt_a` 的 4 位各只有 1 个驱动者 `probe|cell|u_cnt_a.cnt[i]`。

多驱动 fixture（`tests/fixtures/multidrive.v`，`assign w=a; assign w=b;`）：

```text
$ rtl-sync net md.map.json w
md#w  1 bit(s)
  bit md#2           wire      drivers 2  (multi-driver)
      md|port|a.a[0]
      md|port|b.b[0]
```

```text
$ rtl-sync module probe.map.json '$paramod\counter\W=s32…'
module $paramod\counter\W=s32…  (counter)
  path probe/u_cnt_a
  path probe/u_cnt_b
  (ambiguous: instantiated more than once)
```

`uart_fsm` 的归因结果：6 个 `$auto$opt_dff.cc…` cell + 13 个 `$auto$opt_dff.cc…` / `$procmux$…` 网线全部计入 `generated`，`no_src` 归零。

## P2：viewer 接线（已完成）

`Lab_Bear2/src/main.cpp` 已接入本库（`rtlviewer` 目标同时编译 `src/source_map.cpp`）：

| 能力 | 实现 |
|---|---|
| 源码面板 | 右侧改为垂直 splitter：上=图（RTL / State Machine / Technology Map），下=只读等宽源码面板 |
| 图 → 码 | 选中节点/树项 → `SpansOf(subject)` → 高亮字节区间；多候选显示 `candidate 1/N`，块级显示 `block-level` |
| 码 → 图 | 在面板里点击/移动光标 → 光标字符位置换算成字节偏移 → `LocateAt` → 选中对应节点并居中（优先当前模块） |
| 边 → 驱动者 | 点击一条连线 → 按 `module#bit` 查位级 owner，状态栏显示 `driver: cell.pin`（多驱动列出多个），并高亮第一个驱动者的源码 |
| 身份 | `Node.subject = "module|kind|name"`，模块用**未缩写**名（`$paramod\…`）与 netlist/映射对齐 |
| stale | 1.2 s 定时比对源文件 SHA-256；变化时在面板标题显示 `STALE … F5 to rebuild`，不自动重综合 |
| 临时文件 | 每次综合独立目录 `%TEMP%/rtlviewer-<pid>-<n>/`（`synth.ys` / `netlist.json` / `fsm.kiss2`），不再共用固定文件名 |
| 顶层模块 | 未显式指定时改用 `hierarchy -auto-top`（`synth_gowin` 本身也 auto-top），修掉"模块名≠文件名就打不开"的旧限制 |

无头校验口（不进 GUI 也能回归）：

```powershell
build-local\rtlviewer.exe --verify-sync Lab_Bear2\samples\probe\probe.v $env:TEMP\sync.txt
# 报告含：module / spans / nodes N mapped M block_level B multi_candidate C no_src S generated G
#         edges E with_driver D unresolved U / PASS|FAIL
```

实测（2026-11-11）：

| 样本 | 节点 | 命中 | 块级 | 多候选 | no_src |
|---|---:|---:|---:|---:|---:|
| `probe.v` | 10 | 10 | 1 | 0 | 0 |
| `multi.v` | 9 | 9 | 0 | 1 | 0 |
| `utf8.v` | 4 | 4 | 0 | 0 | 0 |
| `uart_fsm.v` | 24 | 18 | 1 | 4 | 6 |

`uart_fsm` 的 6 个 `$auto$opt_dff.cc:…:make_patterns_logic$NN` 是 `opt_dff` **新造**的单元，Yosys 不写 `src`——面板显示 `no span`，报告里归入 `no_src`，不伪装成有来源。这也是 P3 需要处理的"来源缺失"类别之一。

## 验证

- `rtl-sync-selftest`：SHA-256 已知向量、`src` 解析（Windows 路径/多值/哨兵/坏格式）、字节列号、`lines` 无 `bytes` 时的越界回归、空文件边界。
- `verify.py`：用 Yosys 生成 `probe` / `multi` / `utf8` / `uart_fsm` / `multidrive` 五个网表，跑 `index --strict`，
  断言覆盖率、span 不越界、多值标 ambiguous、`$and` 切片精确等于 `a & b`、实例定位、起点往返（`at`）、BOM 拒收、
  `at --line/--col`、位级归属（`cnt_a` 每位单驱动、`multidrive` 双驱动都保留）、`generated` 归因、
  实例路径（`probe` 根路径、`counter` 两条路径 `ambiguous`、flatten 检查点同结论）、`--no-bits` 裁剪、
  多文件（`sources 2`、`at --file` 不跨文件）、`MappingId` 稳定性、`--bit-budget` 自动降级，
  以及 `proc; opt; flatten` 检查点的 `$scopeinfo` 导入。
- `verify_viewer.py`：P2/P3 回归——四个样本的 `--verify-sync` 必须 `PASS` 且 `mapped + no_src + generated == nodes`，
  并冒烟 `--render` 的 rtl / fsm / techmap 三视图产出非空 PNG。

当前结果：`PASSED: all rtl-sync checks`；`PASSED: viewer sync + render`（10/10、9/9、4/4、18+6 generated、多文件 3/3）。`probe` 位级统计：28 个 bit 键、0 多驱动、2 个常量键、0 未驱动。

## 已知限制

1. 多文件只按 `--source` 显式给出；库本身不解析 `` `include ``（viewer 会额外给 yosys 加 `-I` 目录，但库不会自动跟进 include 链）。
2. 只有 JSON 层信息：没有 AST 通道，所以时序单元停在块级；无左值/右值、无条件表达式级精度。
3. `ambiguous` 只标记、不消解；UI 必须展示全部候选。
4. map 不含源码文本，`at`/`node` 需要能读到源文件才显示切片（否则只给偏移）。
5. stale 由 viewer 的定时器负责；map 自身只带 `sha256`，还没有版本化的 `MappingId`。
6. 位级归属只反映 **JSON 里能看到的驱动者**：`SigMap` 已把等电位别名归一，被折叠掉的写法不会重现；多驱动能被保留，但仅限于 JSON 仍保留两个驱动连接的情形（`assign w=a; assign w=b;` 实测保留）。
7. `Subject` 仍以 JSON 原名作身份；实例路径放在 `module_info`（按模块），还没有并进每个 `Entry`。
8. `generated` 归类基于名字约定（`$` 前缀），不是 Yosys 的显式标记；若上游改命名，需要重新验证。
9. 位级索引默认开启；超大设计用 `--no-bits`，此时 `bit`/`net` 查询不可用（viewer 会提示"bit not indexed"）。

## 下一步

- **P1 补齐**：多文件工程（目前单文件）、版本化 `MappingId`（当前只报 stale）、`--no-bits` 的自动阈值。
- **P4 研究门**：S2 编辑提升（EditIntent → FixOp → 重展开 → Frame 检查），先证 S1 身份正确。
