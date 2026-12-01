# RTL Viewer

RTL Viewer 是一个面向 Verilog / SystemVerilog 的交互式 RTL 原理图查看与可编辑视图工具，支持从模块化总览视图逐级深入到 Logisim 风格的逻辑门级可编辑画布。

## 主要特性
- **分级原理图浏览**：顶层模块总览（RTL）与门级可编辑画布（RTL (editable)）联动，双击模块或逻辑块可进入，支持 Up one level（Alt+Up）返回。
- **Logisim 风格透明门电路**：支持 AND / OR / XOR / XNOR / NOT / MUX / ALU / DFF 等透明矢量门符，点击门体可在状态栏查看功能说明。
- **总线收拢**：自动将多比特端口（如 `A[16]`、`Y[16]`）与多比特连线收拢为总线端口。
- **多视图与工程支持**：支持 FSM 状态机、Technology Map、SEIR 只读视图、元件库及 Multi-RTL 仿真面板，完整支持 UTF-8 中文路径与中文文件名。

## 目录结构
- `src/`：RTL Viewer GUI 主程序与画布实现（`main.cpp`、`sg_editor.cpp`、`sg_editor_frame.cpp` 等）
- `tools/`：核心引擎与辅助模块
  - `graph-edit-cpp/`：C++ 图编辑核心与可编辑会话引擎
  - `rtl-engine/`：基于 Yosys 源码子集的嵌入式 RTL 综合引擎
  - `rtl-sync/`：源码位置映射（SourceMap）与快照同步
  - `rtl-ir/`、`rtl-edit/`、`seir/`、`seir-core/`：IR 与结构化编辑支持

## 构建依赖
- C++17 编译器（MinGW-w64 GCC 12+ / Clang / MSVC）
- CMake 3.20+
- wxWidgets 3.2+、nlohmann/json、SigFlow RTL Engine（embedded Yosys 0.49 subset）
