# RTL Viewer

RTL Viewer 是一个面向 Verilog / SystemVerilog 的交互式 RTL 原理图查看与可编辑视图工具，支持从模块化总览视图逐级深入到 Logisim 风格的逻辑门级可编辑画布。

## 主要特性
- **分级原理图浏览**：顶层模块总览（`RTL`）与门级可编辑画布（`RTL (editable)`）联动，双击模块或具体算子可自动聚焦并高亮目标逻辑门，支持 `Up one level`（`Alt+Up`）返回顶层总览。
- **Logisim 风格透明门电路与避障布线**：支持 AND / OR / XOR / XNOR / NOT / MUX / ALU / DFF 等紧凑透明矢量门符，内置通道错位正交布线（Channel Routing）、同源扇出分叉圆点与反向反馈环绕行，点击门体可在状态栏查看功能说明。
- **总线收拢**：自动将多比特端口（如 `A[16]`、`Y[16]`）与同源多比特连线收拢为单条总线端口。
- **零外部依赖状态机与工艺视图**：内置基于 Yosys 0.49 源码子集的嵌入式综合引擎（`sigflow_rtl_engine`），无需外部安装 `yosys` 即可直接查看 RTL、FSM 状态转移图与基础门级映射，完整支持 UTF-8 中文路径与中文文件名。

## 目录结构
- `CMakeLists.txt`：独立顶层 CMake 构建入口
- `src/`：RTL Viewer GUI 主程序与原理图画布实现（`main.cpp`、`sg_editor.cpp`、`sg_editor_frame.cpp` 等）
- `tools/`：核心引擎与辅助模块
  - `graph-edit-cpp/`：C++20 图编辑核心、分层 IR 与可编辑会话引擎
  - `rtl-engine/`：基于 Yosys 源码子集的嵌入式 RTL / FSM 综合引擎
  - `rtl-sync/`：源码位置映射（SourceMap）与快照同步
- `3rd/nlohmann/`：内置单头文件 `nlohmann/json.hpp`
- `.github/workflows/build-release.yml`：Windows MinGW-w64 自动编译与 Release 打包工作流

## 快速构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DYOSYS_SOURCE_DIR=/path/to/yosys-0.49
cmake --build build --target rtl-engine rtlviewer -j
```

- 若系统未预装 `wxWidgets`（3.2+），可通过 `-DWXWIDGETS_SOURCE_DIR=/path/to/wxWidgets` 指定本地源码，或由 CMake `FetchContent` 自动拉取构建。
- 可选参数：`-DSIGFLOW_RTL_VIEWER_WXGL=ON` 启用 OpenGL 渲染后端原型。

## 开源协议
本项目基于 [MIT License](LICENSE) 开源（内置第三方组件遵循各自 ISC / wxWindows Library Licence 协议）。
