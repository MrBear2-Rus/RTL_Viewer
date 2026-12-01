# 源码级 RTL 网表引擎

这是独立 CMake 工程，选择性编译仓库现有 Yosys 0.49 源码，不调用
`yosys.exe`，不链接其预编译 `libyosys_exe.a`，不修改上游源码。

## 边界

保留 Verilog/AST 前端、参数和层次展开、过程转换、通用 RTL 优化、JSON
输出，以及这些部分依赖的内核和支持库。`simplemap.cc` 是 `opt_dff` 的
链接依赖，RTLIL backend 是内核诊断的依赖；并非所有 techmap 相关代码都能
机械地删除。没有纳入 ABC、器件综合脚本、器件库和布局布线。

处理链：`Verilog buffer -> hierarchy -check -top -> proc -> [opt] -> check -assert -> JSON buffer`。

输出是电路结构数据，不负责图形布局或绘制。rtlviewer 的 RTL 视图通过独立的
`rtl-engine --project` 进程调用本内存引擎；FSM 和 techmap 仍使用外部 Yosys。
当前每次请求重新解析和转换，尚不支持增量编译。上游全局状态通过互斥锁保护，
多个请求串行执行；同一进程只初始化一次 Yosys。

语法范围以原生 Yosys Verilog 前端为准，当前接口没有开启 `-sv`，不代表完整
SystemVerilog 支持。完整工程的 include 搜索路径、宏定义、源文件集合等配置
由 `GenerateProject(ProjectConfig)` 提供多源缓冲区、include 目录、宏和顶层；include
文件由前端从磁盘读取，引擎记录实际消耗的文本，viewer 建图时核对并跟踪这些文件。
`ProjectConfig::use_frozen_includes` 可要求 include 只从 `frozen_includes` 缓冲区解析；
缺失即失败。使用 `--dependencies` 的工程构建会在输出前以捕获的源码和 include
缓冲区重放，并以重放网表作为输出。C++ DLL 接口使用标准库类型，
宿主需要兼容的编译器与运行库。

CLI 工程入口：`rtl-engine --project out.json --source a.v --source b.v --include dir --define NAME=value --top top`；
省略 `--top` 使用自动顶层。源文件在引擎调用前读入内存。

`rtl-engine --project-json request.json result.json` 接受 JSON 中的 `sources`（每项包含
`filename`、`contents`）、`include_dirs`、`defines`、`top`、`optimize`、
`use_frozen_includes` 和同结构的 `frozen_includes`，用于传递未保存缓冲区。

## 提取独立源码快照

可将上游源码复制到独立目录再构建，构建和运行都不需要 `yosys.exe`：

```powershell
python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-engine/extract_sources.py `
  --source external/fpga-tools/src/yosys --out G:/temp/sigflow-rtl-source
cmake -S Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-engine -B G:/temp/sigflow-rtl-build `
  -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release `
  -DYOSYS_SOURCE_DIR=G:/temp/sigflow-rtl-source
cmake --build G:/temp/sigflow-rtl-build -j 4
ctest --test-dir G:/temp/sigflow-rtl-build --output-on-failure
```

提取脚本复制保守的上游源码目录及许可文件，排除对象文件、可执行文件和库文件，并生成 SHA-256 清单。它不是最小依赖裁剪；构建仍需要 C++ 工具链和已生成的 Verilog 词法/语法分析文件。生成的引擎包含 Yosys 衍生代码，需保留上游和第三方许可。SEIR 的部分验证、FSM 与技术映射目前仍依赖外部 Yosys，本快照不消除这些依赖。

## 构建

```powershell
cmake -S Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-engine -B build-local/rtl-engine -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build-local/rtl-engine -j 6
ctest --test-dir build-local/rtl-engine --output-on-failure
python Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-engine/verify.py
```

工具链不在 PATH 时，配置 `CMAKE_CXX_COMPILER` 和 `CMAKE_MAKE_PROGRAM`。
确保当前进程的 TEMP/TMP 指向存在且可写的目录。可用 `YOSYS_SOURCE_DIR`
指定其他位置的同版本源码；需要已生成 `verilog_parser.tab.cc/.hh` 和 lexer。
所有选择的源文件重新编译，不复用原树中的 `.o`。

CLI：`rtl-engine.exe input.v top output.json`，成功返回 0，设计错误返回 1，
参数或文件错误返回 2。

## 编辑器内存调用

```cpp
#include "engine.h"
auto result = sigflow::rtl::Generate(editorBufferUtf8, sourcePathUtf8, topModule);
if (result.ok) {
    // 将 result.netlist_json 交给查看器的网表模型适配层。
} else {
    // 显示 result.diagnostics，保留上一版有效图。
}
```

## AST 通道（S2 编辑提升的地基）

`write_json` 的 `src` 只到"cell=表达式 / 寄存器=整块 / 网线=标识符"，拿不到左值、if 条件、位选边界。为此增加一个只读 AST 导出，**不跑 hierarchy/proc**：

```powershell
rtl-engine --astmap input.v top astmap.json
```

C++ 接口：`sigflow::rtl::DumpAstMap(source, filename, top)`（见 `engine.h`）。

`sigflow.astmap/1` 的节点字段：

| 字段 | 含义 |
|---|---|
| `id` / `parent` | 树结构；模块节点 `parent = -1` |
| `kind` | `AST_MODULE` / `AST_ASSIGN` / `AST_ASSIGN_EQ` / `AST_ASSIGN_LE` / `AST_CASE` / `AST_ADD` / `AST_GT` … |
| `name` | 标识符/模块名（已去掉 Yosys 的 `\` 转义） |
| `start` / `end` | **字节**半开区间，与 `Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-sync` 同一坐标系（行只按 `'\n'` 切） |
| `line` / `column` / `end_line` / `end_column` | 原始行列（列号是字节） |
| `text` | 该区间的源码切片（≤240 字节，非法 UTF-8 替换为 `?`） |
| `range` | 该节点的位范围 `[msb, lsb]`（有则给） |
| `lvalue` / `lvalue_range` | 赋值语句的左值名与位选范围 |
| `rvalue_kind` | 赋值右侧的 AST 类型 |

要点：

- **赋值语句**是编辑提升的锚点：`AST_ASSIGN` 覆盖 `y = a + b`，其子节点 `AST_ADD` 覆盖 `a + b`；两者区间都可用。实测 AST 的 `a + b` 区间与网表 `$add` 的 `src` **逐字节一致**。
- `if` 在 AST 里是 `AST_CASE`；非阻塞赋值是 `AST_ASSIGN_LE`。
- simplify 前的位选范围常常还没置 `range_valid`，这里从 `AST_RANGE` 的两个字面量子节点回退求值（x/z 视为不可用）。
- 上限：20000 节点、深度 64，超出置 `truncated`。

回归：`python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-engine/verify_astmap.py`（assign / if-else / bit-select 三个 fixture + 与 `src` 交叉验证）。

已知限制：单文件输入；`` `include `` 未在此接口里设置 `-I`；不导出表达式类型/位宽（后续按需补）。

## 嵌入适配与验证

上游 `log_error` 默认 `_Exit(1)`，不适合直接嵌入编辑器。构建时生成
`embedded_log.cpp` 副本，在 fatal error 分支增加本引擎的异常路径。
原始许可和上游源文件保持不变。若升级 Yosys，需要重新审查该适配及所有源文件依赖。
异常适配不等于错误容忍解析；错误请求仍然失败。长期运行中的资源回收、所有异常
类型与所有语法错误路径仍需要扩展验证，不能据短期冒烟测试宣称生产级可靠性。

`smoke.cpp` 检查同进程错误/正常请求交替执行；`verify.py` 将三个实际样本的
完整 modules JSON 与仓库自带 Yosys 相同流程的输出逐项比较（仅排除根级 creator 元数据）。

本工程复用而非原创实现 Yosys 的综合算法。发布源码或二进制时，保留上游
`external/fpga-tools/src/yosys/COPYING` 及所选第三方库各自的版权与许可声明。
