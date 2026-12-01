#pragma once
#include <string>
#include <utility>
#include <vector>
#include <functional>
#include <chrono>
#include <cstdint>
namespace Yosys::RTLIL { class Design; }
#if defined(_WIN32)
# if defined(RTL_ENGINE_BUILD)
#  define RTL_API __declspec(dllexport)
# else
#  define RTL_API __declspec(dllimport)
# endif
#else
# define RTL_API
#endif
namespace sigflow::rtl {
struct SourceBuffer {
    std::string filename;
    std::string contents;
    // Stable project-relative spelling retained alongside the path passed to
    // the frontend (which is commonly absolute for include resolution).
    std::string logical_path;
    std::string role = "source";
};
struct PassObject {
    std::string kind;
    std::string module;
    std::string name;
};
struct PassExecution {
    std::vector<std::string> arguments;
    std::string status;
    std::uint64_t duration_ms = 0;
    // Inferred from before/after object inventories, never transformation events.
    bool observations_complete = false;
    std::vector<PassObject> appeared;
    std::vector<PassObject> disappeared;
};
struct TransformationBit {
    std::string wire;
    int offset = 0;
    std::string constant;
};
struct TransformationEvent {
    std::string pass;
    std::string rule;
    std::string module;
    std::string cell;
    std::string cell_type;
    std::string output_port;
    std::uint64_t enclosing_pass_index = 0;
    std::string source_hint;
    bool bit_mapping_complete = false;
    std::vector<TransformationBit> outputs;
    std::vector<TransformationBit> replacements;
};
struct Result { bool ok = false; std::string netlist_json; std::string diagnostics;
                std::vector<SourceBuffer> included_sources;
                std::string astmap_json;
                // Stage execution evidence, not object-level provenance.
                std::vector<PassExecution> pass_executions;
                std::vector<TransformationEvent> transformation_events;
                bool transformation_events_truncated = false; };
struct ProjectConfig {
    std::vector<SourceBuffer> sources;
    std::vector<std::string> include_dirs;
    std::vector<std::string> defines;
    std::vector<std::pair<std::string, std::string>> params;
    std::vector<std::string> passes;
    std::vector<std::string> read_flags;
    bool systemverilog = false;
    // When enabled, includes are resolved only from these in-memory snapshots.
    bool use_frozen_includes = false;
    std::vector<SourceBuffer> frozen_includes;
    std::string top;
    bool capture_astmap = false;
    bool capture_pass_observations = false;
    bool capture_transformation_events = false;
    // Cancellation/deadline are checked between parser and pass invocations.
    // The upstream parser itself is not asynchronously interrupted.
    std::function<bool()> cancelled;
    std::chrono::steady_clock::time_point deadline{};
    bool optimize = true;
    // `check -assert` turns any structural warning (for example a multi-driver
    // net) into a hard failure. Diagnostics-only consumers such as the graph
    // editor still need the netlist so the problem can be shown as a blocking
    // draft issue instead of an unopenable project.
    bool assert_check = true;
};
RTL_API Result GenerateProject(const ProjectConfig& project);
RTL_API const char* EngineVersion() noexcept;
// Calls are serialized: upstream Yosys owns process-global parser/pass state.
// filename supplies source attribution and the base path for relative includes.
RTL_API Result Generate(const std::string& source, const std::string& filename,
                        const std::string& top, bool optimize = true);

// AST 通道（S2 编辑提升的地基）：把 frontend 解析出的 AST 导出成带字节区间的 JSON。
// schema: sigflow.astmap/1；top 为空表示导出所有模块。不跑 hierarchy/proc。
struct AstMapResult { bool ok = false; std::string astmap_json; std::string diagnostics; };
RTL_API AstMapResult DumpAstMap(const std::string& source, const std::string& filename,
                                const std::string& top);
// Serializes syntax trees retained by a ProjectConfig frontend run. The design
// must still own its AstModule objects; this function does not mutate it.
RTL_API std::string DumpProjectAstMap(Yosys::RTLIL::Design& design,
                                     const std::vector<SourceBuffer>& source_buffers,
                                     const std::string& top);
}
