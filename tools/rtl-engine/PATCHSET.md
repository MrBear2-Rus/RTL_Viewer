# 内置 Yosys 补丁清单（可追踪）

本文件记录 `tools/rtl-engine` 对 **vendored Yosys** 的每一处修改，目的是让“改了哪些、为什么、怎么验、
升级怎么重放”可以被审计，而不是散落在 CMake 字符串里。性能方案允许为性能修改 Yosys
（`docs/architecture/rtl-editing-ir/upgrade/U9_1_U9_3_PERFORMANCE_PLAN.md` §8），但要求保持补丁与版本可追踪。

## 1. 上游版本与许可证

| 项 | 值 |
|---|---|
| 上游目录 | `external/fpga-tools/src/yosys` |
| 版本 | Yosys **0.49**（`Makefile: YOSYS_VER := 0.49`） |
| 构建串 | `Yosys 0.49 (git sha1 427b5a251, x86_64-w64-mingw32-g++ 16.2.0 -O3)`（`kernel/version_*.cc`） |
| 许可证 | ISC（`external/fpga-tools/src/yosys/COPYING`），保留原始版权头 |
| 修改方式 | **不修改上游任何文件**；在构建树生成带补丁的副本 |

## 2. 补丁机制（为什么算可追踪）

`tools/rtl-engine/CMakeLists.txt` 对下列文件执行同一套动作：

1. `file(READ <上游文件> var)` 读出原文；
2. `string(FIND var "<锚点>" idx)`，**锚点不存在就 `message(FATAL_ERROR)`**；
3. `string(REPLACE "<锚点>" "<补丁>" var)`；
4. `file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/embedded_<name>.cpp" CONTENT var @ONLY)`
   把结果写进构建树；
5. 源列表 `list(FILTER ... EXCLUDE REGEX ...)` 排除上游原文件，加入生成副本。

因此：

- 上游目录始终保持原样，`git status` 可证明；
- 上游升级若移动了锚点，**配置阶段就会失败**，不会静默编出一个没打补丁的引擎
  （这正是“把构建生成文件误认为唯一上游源码”的反面）；
- 生成副本只存在于构建树，可随时删除重建。

## 3. 补丁表

| ID | 上游文件 | 锚点 | 补丁内容 | 目的 | 运行期开关 |
|---|---|---|---|---|---|
| P1 | `kernel/log.cc` | `#elif defined(_MSC_VER)` | 在其前插入 `#elif defined(SIGFLOW_RTL_ENGINE)` 分支，抛 `log_cmd_error_exception()` | 内嵌引擎必须把致命错误变成诊断返回，不能把编辑器进程终止 | 无（编译期，`SIGFLOW_RTL_ENGINE` 仅本目标定义） |
| P2 | `frontends/verilog/preproc.cc` | `input_file(ff, fixed_fn);` | 先把 include 文件内容 tee 到 `sigflow::rtl::RecordInclude(fixed_fn, text)`，再从内存流喂给解析器 | 精确捕获预处理器实际读到的内容，用于冻结快照 | `use_frozen_includes` 决定是否在构建时记录 |
| P3 | `frontends/verilog/preproc.cc` | `std::ifstream ff;` | 先查冻结 include 集合（`ResolveFrozenInclude`），命中则从快照流读取并 `continue` | 复现同一快照，构建中途不再依赖磁盘状态 | `use_frozen_includes` |
| P4 | `passes/opt/opt_expr.cc` | `out_val.extend_u0(Y.size(), false);` 与 `USING_YOSYS_NAMESPACE` | 插桩 `sigflow_opt_expr_event(module, cell, Y, out_val, info, out_port)` | 常量折叠替换的**来源事件**，避免每 pass 全设计前后扫描 | `capture_transformation_events` |

补丁 P4 的落点是一处**具体替换**，不是“所有 opt_expr 行为”：遗漏的关系必须保持 unknown，
不得因为采集便宜就提升为精确（见 U9.3 §4 与 `u9p_incremental` 的 `AccountEventCapture`）。

## 4. 未修改的部分

- 其余 pass 全部按上游源码编译，源文件列表由 CMake 显式列出（`opt_names`、`memory/`、`equiv/`、
  `fsm/` 等），所以版本升级对编译集的影响在 diff 里可见；
- `kernel/log.cc` 之外的 kernel、frontend、backend 文件不做任何改写；
- 上游文件不写入、不改名、不追加。

## 5. A/B 与回退

同一份二进制里可以关掉全部插桩，回到“未插桩上游路径”做 A/B：

| 开关 | 关闭后 |
|---|---|
| `capture_pass_observations` | 不再做每 pass 的 `inventory` 前后差分（该差分是 O(对象数 × pass 数)） |
| `capture_transformation_events` | 不再产生 P4 事件流 |
| `use_frozen_includes` | include 直接读磁盘（P2/P3 分支不进入） |

三者同时关闭即上游行为。事件预算溢出、数据损坏或内存超预算时按
`u9p_incremental` 的规则整体回退：来源标记为 truncated/unknown，绝不静默降级成“精确”。

**尚未测量的部分**：`capture_pass_observations` 的开销倍数、P4 事件量与被截断比例，
本轮没有实测数据（见 §6）。这是明确的缺口，不是“已验证为无开销”。

## 6. 升级重放步骤

1. 替换 `external/fpga-tools/src/yosys` 为新版本；
2. `grep -F` 检查四个锚点是否仍然存在：
   - `#elif defined(_MSC_VER)`（`kernel/log.cc`）
   - `input_file(ff, fixed_fn);`、`std::ifstream ff;`（`frontends/verilog/preproc.cc`）
   - `out_val.extend_u0(Y.size(), false);`、`USING_YOSYS_NAMESPACE`（`passes/opt/opt_expr.cc`）
3. 重新配置：锚点缺失会直接 `FATAL_ERROR`，报错信息指明是哪一处；
4. 构建 `sigflow_rtl_engine` 并运行 `rtl-engine-smoke`（`add_test(NAME rtl-engine-repeated-requests)`）；
5. 记录新版本串（`kernel/version_*.cc`）到本文件 §1；
6. 若上游改了这段实现，按新实现重写补丁，并把补丁 ID 递增（P5…），不要覆盖历史行。

## 7. 已知限制

- 来源事件覆盖有限：只有 `opt_expr` 的常量替换有事件，其余 pass 只能靠 `inventory` 差分推断；
  差分是**推断证据**，不等于完整来源。
- `inventory` 的上限是 20000 个对象，超限时该 pass 的观测标记为不完整（`observations_complete=false`），
  优化不得吞掉这个标记。
- 本轮没有对插桩开销、事件量、缓存命中做实测；性能结论仅限已实测的 IPC 与场景索引部分
  （见 `docs/architecture/rtl-editing-ir/upgrade/U9_1_U9_3_IMPLEMENTATION.md`）。
