cmake_minimum_required(VERSION 3.20)
project(sigflow_rtl_engine LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(YOSYS_SOURCE_DIR "" CACHE PATH "Yosys 0.49 source tree (including generated lexer/parser)")
if(NOT YOSYS_SOURCE_DIR)
  set(_probe "${CMAKE_CURRENT_LIST_DIR}")
  foreach(_depth RANGE 6)
    if(EXISTS "${_probe}/external/fpga-tools/src/yosys/frontends/verilog/verilog_parser.tab.cc")
      set(YOSYS_SOURCE_DIR "${_probe}/external/fpga-tools/src/yosys")
      break()
    endif()
    get_filename_component(_probe "${_probe}/.." ABSOLUTE)
  endforeach()
endif()
get_filename_component(YOSYS_SOURCE_DIR "${YOSYS_SOURCE_DIR}" ABSOLUTE)
if(NOT EXISTS "${YOSYS_SOURCE_DIR}/frontends/verilog/verilog_parser.tab.cc")
  message(FATAL_ERROR "Generate the Yosys Verilog parser/lexer before building this target")
endif()
# Deliberately compile upstream source, never link libyosys_exe.a or invoke yosys.exe.
file(GLOB kernel CONFIGURE_DEPENDS "${YOSYS_SOURCE_DIR}/kernel/*.cc")
list(FILTER kernel EXCLUDE REGEX "/(driver|fstdata)\\.cc$")
list(FILTER kernel EXCLUDE REGEX "/version_[^/]+\\.cc$")
list(FILTER kernel EXCLUDE REGEX "/log\\.cc$")
# An embedded engine must return diagnostics instead of terminating the editor.
# Adapt a build-tree copy only; leave upstream source and copyright intact.
file(READ "${YOSYS_SOURCE_DIR}/kernel/log.cc" log_source)
string(FIND "${log_source}" "#elif defined(_MSC_VER)" exit_branch)
if(exit_branch LESS 0)
  message(FATAL_ERROR "Unsupported upstream fatal-error implementation; review embedding adaptation")
endif()
string(REPLACE "#elif defined(_MSC_VER)" "#elif defined(SIGFLOW_RTL_ENGINE)\n\tthrow log_cmd_error_exception();\n#elif defined(_MSC_VER)" log_source "${log_source}")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/embedded_log.cpp" CONTENT "${log_source}" @ONLY)
file(GLOB frontend CONFIGURE_DEPENDS "${YOSYS_SOURCE_DIR}/frontends/ast/*.cc" "${YOSYS_SOURCE_DIR}/frontends/verilog/*.cc")
# Capture exactly what the preprocessor consumed. Keep the vendored file unchanged.
file(READ "${YOSYS_SOURCE_DIR}/frontends/verilog/preproc.cc" preproc_source)
string(FIND "${preproc_source}" "input_file(ff, fixed_fn);" include_hook)
if(include_hook LESS 0)
  message(FATAL_ERROR "Unsupported preprocessor include implementation; review snapshot hook")
endif()
string(REPLACE "input_file(ff, fixed_fn);"
  "std::ostringstream captured_include; captured_include << ff.rdbuf();\n\t\t\t\tsigflow::rtl::RecordInclude(fixed_fn, captured_include.str());\n\t\t\t\tstd::istringstream include_buffer(captured_include.str());\n\t\t\t\tinput_file(include_buffer, fixed_fn);"
  preproc_source "${preproc_source}")
string(FIND "${preproc_source}" "std::ifstream ff;" frozen_hook)
if(frozen_hook LESS 0)
  message(FATAL_ERROR "Unsupported include resolver; review snapshot hook")
endif()
string(REPLACE "std::ifstream ff;"
  "if (sigflow::rtl::FrozenIncludesEnabled()) {\n\t\t\t\tstd::string snapshot_name, snapshot_text;\n\t\t\t\tif (sigflow::rtl::ResolveFrozenInclude(fn, filename, include_dirs, snapshot_name, snapshot_text)) {\n\t\t\t\t\tsigflow::rtl::RecordInclude(snapshot_name, snapshot_text);\n\t\t\t\t\tstd::istringstream snapshot_stream(snapshot_text);\n\t\t\t\t\tinput_file(snapshot_stream, snapshot_name);\n\t\t\t\t\tyosys_input_files.insert(snapshot_name);\n\t\t\t\t} else output_code.push_back(\"`file_notfound \" + fn);\n\t\t\t\tcontinue;\n\t\t\t}\n\t\t\tstd::ifstream ff;"
  preproc_source "${preproc_source}")
set(preproc_source "#include <sstream>\n#include <string>\n#include <list>\nnamespace sigflow::rtl { void RecordInclude(const std::string&, const std::string&); bool FrozenIncludesEnabled(); bool ResolveFrozenInclude(const std::string&, const std::string&, const std::list<std::string>&, std::string&, std::string&); }\n${preproc_source}")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/embedded_preproc.cpp" CONTENT "${preproc_source}" @ONLY)
list(FILTER frontend EXCLUDE REGEX "/preproc\\.cc$")
list(APPEND frontend "${CMAKE_CURRENT_BINARY_DIR}/embedded_preproc.cpp")
file(GLOB proc CONFIGURE_DEPENDS "${YOSYS_SOURCE_DIR}/passes/proc/*.cc")
set(opt_names opt opt_merge opt_mem opt_mem_feedback opt_mem_priority opt_mem_widen opt_muxtree opt_reduce opt_dff opt_share opt_clean opt_expr)
set(sources ${kernel} ${frontend} ${proc})
foreach(name IN LISTS opt_names)
  if(name STREQUAL "opt_expr")
    # Instrument a build-tree copy only; upstream source remains unchanged.
    file(READ "${YOSYS_SOURCE_DIR}/passes/opt/opt_expr.cc" opt_expr_source)
    string(FIND "${opt_expr_source}" "out_val.extend_u0(Y.size(), false);" opt_expr_hook)
    if(opt_expr_hook LESS 0)
      message(FATAL_ERROR "Unsupported opt_expr replacement helper; review provenance hook")
    endif()
    string(REPLACE "out_val.extend_u0(Y.size(), false);"
      "out_val.extend_u0(Y.size(), false);\n\tsigflow_opt_expr_event(module, cell, Y, out_val, info, out_port.str());"
      opt_expr_source "${opt_expr_source}")
    string(REPLACE "USING_YOSYS_NAMESPACE"
      "extern \"C\" void sigflow_opt_expr_event(Yosys::RTLIL::Module*, Yosys::RTLIL::Cell*, const Yosys::RTLIL::SigSpec&, const Yosys::RTLIL::SigSpec&, const std::string&, const std::string&) noexcept;\nUSING_YOSYS_NAMESPACE"
      opt_expr_source "${opt_expr_source}")
    file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/embedded_opt_expr.cpp" CONTENT "${opt_expr_source}" @ONLY)
    list(APPEND sources "${CMAKE_CURRENT_BINARY_DIR}/embedded_opt_expr.cpp")
  else()
    list(APPEND sources "${YOSYS_SOURCE_DIR}/passes/opt/${name}.cc")
  endif()
endforeach()
foreach(name hierarchy/hierarchy cmds/check cmds/select cmds/design)
  list(APPEND sources "${YOSYS_SOURCE_DIR}/passes/${name}.cc")
endforeach()
# In-process `--script` execution must cover the commands candidate verification
# sends to yosys (tools/graph-edit/sg_verify.py): read_json, memory, flatten and
# the equiv_* family (equiv_make/equiv_simple/equiv_induct/equiv_status), next to
# the read_verilog/proc/opt_clean/write_json/write_rtlil paths already built.
# memlib.cc is memory_bram/memory_libmap's BRAM rule reader; the equiv passes need
# kernel/satgen, kernel/sigtools and libs/ezsat, which the lists above already add.
file(GLOB memory CONFIGURE_DEPENDS "${YOSYS_SOURCE_DIR}/passes/memory/*.cc")
file(GLOB equiv CONFIGURE_DEPENDS "${YOSYS_SOURCE_DIR}/passes/equiv/*.cc")
# U3.5 needs the FSM family for analysis only (fsm_detect/fsm_extract/fsm_export):
# the frozen pass list never calls them, so compiling them cannot change what a
# frozen snapshot produces; it only lets the product *read* FSM state encodings and
# transitions (fsm_export writes KISS2, which is parsed instead of guessed).
file(GLOB fsm CONFIGURE_DEPENDS "${YOSYS_SOURCE_DIR}/passes/fsm/*.cc")
list(APPEND sources ${memory} ${equiv} ${fsm})
list(APPEND sources "${YOSYS_SOURCE_DIR}/passes/techmap/flatten.cc"
                    "${YOSYS_SOURCE_DIR}/frontends/json/jsonparse.cc")
# sg_verify.py's _flatten_design() script also ends in `rename` + `write_verilog`,
# so both are needed to retire the external yosys.exe call for the flattened
# reference pair as well (their kernel deps are already compiled above). The
# Verilog backend itself calls bmuxmap/demuxmap/clean_zerowidth before writing.
# miter/sat serve _bounded_counterexample(); they reuse kernel/satgen and libs/ezsat.
list(APPEND sources "${YOSYS_SOURCE_DIR}/passes/cmds/rename.cc"
                    "${YOSYS_SOURCE_DIR}/passes/cmds/delete.cc"
                    "${YOSYS_SOURCE_DIR}/passes/techmap/bmuxmap.cc"
                    "${YOSYS_SOURCE_DIR}/passes/techmap/demuxmap.cc"
                    "${YOSYS_SOURCE_DIR}/passes/cmds/clean_zerowidth.cc"
                    "${YOSYS_SOURCE_DIR}/passes/sat/miter.cc"
                    "${YOSYS_SOURCE_DIR}/passes/sat/sat.cc"
                    "${YOSYS_SOURCE_DIR}/backends/verilog/verilog_backend.cc")
set(lib_files bigint/BigIntegerAlgorithms bigint/BigInteger bigint/BigIntegerUtils bigint/BigUnsigned bigint/BigUnsignedInABase
  ezsat/ezsat ezsat/ezminisat minisat/Options minisat/SimpSolver minisat/Solver minisat/System subcircuit/subcircuit)
foreach(name IN LISTS lib_files)
  list(APPEND sources "${YOSYS_SOURCE_DIR}/libs/${name}.cc")
endforeach()
list(FILTER sources EXCLUDE REGEX "/demo\\.cc$")
list(APPEND sources "${YOSYS_SOURCE_DIR}/backends/json/json.cc")
list(APPEND sources "${YOSYS_SOURCE_DIR}/backends/rtlil/rtlil_backend.cc" "${YOSYS_SOURCE_DIR}/passes/techmap/simplemap.cc")
list(APPEND sources "${YOSYS_SOURCE_DIR}/libs/json11/json11.cpp")
list(APPEND sources "${YOSYS_SOURCE_DIR}/libs/sha1/sha1.cpp" "${CMAKE_CURRENT_BINARY_DIR}/embedded_log.cpp")
# main.cpp is compiled twice on purpose. Built into this library it provides the
# exported in-process script runner for `rtl-engine --script` (RTL_ENGINE_BUILD is
# only defined here, and the Yosys kernel it drives exists only inside the DLL,
# which exports nothing but its RTL_API surface). Built into rtl-engine.exe it is
# the CLI that imports sigflow_rtl_script_run().
add_library(sigflow_rtl_engine SHARED engine.cpp astmap.cpp version.cpp main.cpp ${sources})
target_include_directories(sigflow_rtl_engine PUBLIC "${CMAKE_CURRENT_LIST_DIR}" PRIVATE "${YOSYS_SOURCE_DIR}" "${YOSYS_SOURCE_DIR}/frontends/verilog")
target_compile_definitions(sigflow_rtl_engine PRIVATE _YOSYS_ RTL_ENGINE_BUILD SIGFLOW_RTL_ENGINE)
if(MINGW)
  target_compile_options(sigflow_rtl_engine PRIVATE -Wa,-mbig-obj)
endif()
add_executable(rtl-engine main.cpp)
target_link_libraries(rtl-engine PRIVATE sigflow_rtl_engine)
enable_testing()
add_executable(rtl-engine-smoke smoke.cpp)
target_link_libraries(rtl-engine-smoke PRIVATE sigflow_rtl_engine)
add_test(NAME rtl-engine-repeated-requests COMMAND rtl-engine-smoke)
