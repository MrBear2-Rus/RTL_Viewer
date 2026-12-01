#pragma once

#include <string>
#include <map>
#include <vector>
#include <chrono>
#include <functional>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

struct FrozenFile {
    std::string path;
    std::string contents;
    std::string sha256;
};

struct ProjectSnapshot {
    std::string schema = "sigflow.sgraph-snapshot/1";
    std::string id;
    std::string config_path;
    std::string root;
    std::string top;
    std::string language = "verilog-2005";
    std::string device = "generic";
    std::vector<std::string> libraries;
    std::vector<std::string> primitives;
    std::map<std::string, std::string> tool_versions;
    std::vector<std::string> files_order;
    std::vector<FrozenFile> files;
    std::vector<FrozenFile> includes;
    std::vector<std::string> defines;
    std::vector<std::string> include_dirs;
    std::vector<std::pair<std::string, std::string>> params;
    std::string synth_id;
    std::vector<std::string> passes;
    std::vector<std::string> read_flags;
    std::vector<nlohmann::json> include_map;
    std::vector<std::string> include_unsupported;
    std::vector<std::string> include_source_overlaps;

    nlohmann::json Summary() const;
};

bool FreezeProject(const std::string& config_path, ProjectSnapshot* snapshot,
                   std::string* error);
bool SynthesizeSnapshot(const ProjectSnapshot& snapshot, std::string* netlist_json,
                        std::string* diagnostics, std::string* astmap_json = nullptr,
                        const std::function<bool()>& cancelled = {},
                        std::chrono::steady_clock::time_point deadline = {},
                        nlohmann::json* pass_executions = nullptr,
                        nlohmann::json* transformation_events = nullptr);

}  // namespace sigflow::graph_edit
