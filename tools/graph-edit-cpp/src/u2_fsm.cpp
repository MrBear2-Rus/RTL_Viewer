#include "graph_edit/u2_fsm.h"

#include "graph_edit/project.h"

#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sstream>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

std::vector<std::string> Words(const std::string& line) {
    std::vector<std::string> words;
    std::istringstream stream(line);
    std::string word;
    while (stream >> word) words.push_back(word);
    return words;
}

bool AllDigits(const std::string& text) {
    if (text.empty()) return false;
    for (const char character : text) {
        if (!std::isdigit(static_cast<unsigned char>(character))) return false;
    }
    return true;
}

// "\\top.state" -> {"state", "top"}; "state" -> {"state", ""}.
std::pair<std::string, std::string> SplitQualified(const std::string& name) {
    std::string stripped = name;
    while (!stripped.empty() && stripped.front() == '\\') stripped.erase(0, 1);
    const std::size_t dot = stripped.rfind('.');
    if (dot == std::string::npos) return {stripped, ""};
    return {stripped.substr(dot + 1), stripped.substr(0, dot)};
}

std::string Strip(const std::string& text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return text.substr(begin, end - begin);
}

bool StartsWith(const std::string& text, const std::string& prefix) {
    return text.compare(0, prefix.size(), prefix) == 0;
}

}  // namespace

Json ParseKiss2(const std::string& text) {
    int inputs = 0;
    int outputs = 0;
    int transitions_expected = 0;
    int states_expected = 0;
    std::string reset;
    std::vector<std::string> states;
    Json transitions = Json::array();
    Json state_outputs = Json::array();
    std::istringstream stream(text);
    std::string raw;
    while (std::getline(stream, raw)) {
        const std::string line = Strip(raw);
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string> parts = Words(line);
        if (StartsWith(line, ".i")) {
            if (parts.size() > 1 && AllDigits(parts[1])) inputs = std::stoi(parts[1]);
            continue;
        }
        if (StartsWith(line, ".o")) {
            if (parts.size() > 1 && AllDigits(parts[1])) outputs = std::stoi(parts[1]);
            continue;
        }
        if (StartsWith(line, ".p")) {
            if (parts.size() > 1 && AllDigits(parts[1]))
                transitions_expected = std::stoi(parts[1]);
            continue;
        }
        if (StartsWith(line, ".s")) {
            if (parts.size() == 2 && AllDigits(parts[1])) {
                states_expected = std::stoi(parts[1]);
            } else if (parts.size() >= 3) {
                // A Moore machine writes the state's output on its own `.s` line.
                state_outputs.push_back({{"state", parts[1]}, {"output", parts[2]}});
                bool known = false;
                for (const auto& state : states) {
                    if (state == parts[1]) known = true;
                }
                if (!known) states.push_back(parts[1]);
            }
            continue;
        }
        if (StartsWith(line, ".r")) {
            reset = parts.size() > 1 ? parts[1] : "";
            bool known = false;
            for (const auto& state : states) {
                if (state == reset) known = true;
            }
            if (!reset.empty() && !known) states.push_back(reset);
            continue;
        }
        if (parts.size() == 4) {
            transitions.push_back({{"input", parts[0]},
                                   {"from", parts[1]},
                                   {"to", parts[2]},
                                   {"output", parts[3]}});
            for (const auto& state : {parts[1], parts[2]}) {
                bool known = false;
                for (const auto& known_state : states) {
                    if (known_state == state) known = true;
                }
                if (!known) states.push_back(state);
            }
        } else if (parts.size() == 3) {
            state_outputs.push_back({{"state", parts[0]}, {"output", parts[2]}});
            bool known = false;
            for (const auto& state : states) {
                if (state == parts[0]) known = true;
            }
            if (!known) states.push_back(parts[0]);
        }
    }
    Json state_list = Json::array();
    for (const auto& state : states) state_list.push_back(state);
    return {{"ok", true},
            {"inputs", inputs},
            {"outputs", outputs},
            {"transitions_declared", transitions_expected},
            {"states_declared", states_expected},
            {"states", state_list},
            {"reset", reset},
            {"transitions", transitions},
            {"state_outputs", state_outputs}};
}

Json ParseFsmExtractions(const std::string& log) {
    // "Extracting FSM `fsm` from module `top`", with either quoting style Yosys uses.
    Json extracted = Json::array();
    std::istringstream stream(log);
    std::string line;
    while (std::getline(stream, line)) {
        // Two spellings exist across Yosys versions: `Extracting FSM` and
        // `Exporting FSM`.  Both name the machine and its module.
        std::size_t at = line.find("Extracting FSM ");
        std::string marker = "Extracting FSM ";
        if (at == std::string::npos) {
            at = line.find("Exporting FSM ");
            marker = "Exporting FSM ";
        }
        if (at == std::string::npos) continue;
        std::size_t index = at + marker.size();
        auto read_quoted = [&line, &index]() {
            while (index < line.size() && (line[index] == '`' || line[index] == '\'' ||
                                           line[index] == ' ')) {
                ++index;
            }
            const std::size_t start = index;
            while (index < line.size() && line[index] != '\'' && line[index] != '`')
                ++index;
            return line.substr(start, index - start);
        };
        std::string name = read_quoted();
        const std::size_t from = line.find("from module ", index);
        std::string module;
        if (from != std::string::npos) {
            index = from + std::string("from module ").size();
            module = read_quoted();
        }
        extracted.push_back({{"fsm", name}, {"module", module}});
    }
    return extracted;
}

Json ParseFsmRejections(const std::string& log) {
    Json rejected = Json::array();
    std::istringstream stream(log);
    std::string line;
    while (std::getline(stream, line)) {
        const std::string marker = "Not marking ";
        const std::size_t at = line.find(marker);
        if (at == std::string::npos) continue;
        std::size_t index = at + marker.size();
        while (index < line.size() && line[index] == '\\') ++index;
        const std::size_t start = index;
        while (index < line.size() && line[index] != ' ') ++index;
        const std::string qualified = line.substr(start, index - start);
        const std::string tail_marker = "as FSM state register:";
        std::string reason;
        const std::size_t tail = line.find(tail_marker, index);
        if (tail != std::string::npos) {
            reason = Strip(line.substr(tail + tail_marker.size()));
        }
        const auto split = SplitQualified(qualified);
        rejected.push_back({{"state", split.first},
                            {"module", split.second},
                            {"reason", reason}});
    }
    return rejected;
}

Json FsmExportRecord(const std::string& name, const std::string& module,
                     const std::string& file, const std::string& kiss2_text) {
    const Json parsed = ParseKiss2(kiss2_text);
    if (!parsed.value("ok", false)) return parsed;
    // A record carries `ok` so a caller can filter without re-parsing the text.
    Json record = {{"ok", true},
                   {"name", name},
                   {"module", module},
                   {"file", file},
                   {"inputs", parsed["inputs"]},
                   {"outputs", parsed["outputs"]},
                   {"transitions_declared", parsed["transitions_declared"]},
                   {"states_declared", parsed["states_declared"]},
                   {"states", parsed["states"]},
                   {"reset", parsed["reset"]},
                   {"transitions", parsed["transitions"]},
                   {"state_outputs", parsed["state_outputs"]}};
    // Honest consistency flags: a machine whose declared counts disagree with the
    // parsed ones is reported, not silently accepted.
    record["counts"] = {{"states", parsed["states"].size()},
                        {"transitions", parsed["transitions"].size()}};
    record["consistent"] = parsed["states_declared"].get<int>() == 0 ||
                           parsed["states_declared"].get<int>() ==
                               static_cast<int>(parsed["states"].size());
    record["transitions_consistent"] =
        parsed["transitions_declared"].get<int>() == 0 ||
        parsed["transitions_declared"].get<int>() ==
            static_cast<int>(parsed["transitions"].size());
    return record;
}

Json FsmReport(const Json& fsms, const Json& rejected, const std::string& log_tail) {
    Json counts = {{"fsms", fsms.size()}};
    long long states = 0;
    long long transitions = 0;
    for (const auto& fsm : fsms) {
        if (!fsm.is_object()) continue;
        states += static_cast<long long>(fsm.value("states", Json::array()).size());
        transitions +=
            static_cast<long long>(fsm.value("transitions", Json::array()).size());
    }
    counts["states"] = states;
    counts["transitions"] = transitions;
    Json report = {{"schema", kFsmSchema},
                   {"ok", true},
                   {"fsms", fsms},
                   {"counts", counts},
                   {"rejected_candidates", rejected},
                   {"engine", {{"log_tail", log_tail}}},
                   {"refusal", nullptr}};
    if (fsms.empty()) {
        report["note"] =
            "fsm_detect found no state machine to export; the log records any "
            "rejected candidate and why (a self-resetting machine has no reset and "
            "is not guessed at)";
    }
    return report;
}


namespace {

std::string ReadText(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

}  // namespace

Json ExportFsms(const std::string& config_path, const std::string& work_directory) {
    namespace fs = std::filesystem;
    ProjectSnapshot snapshot;
    std::string error;
    if (!FreezeProject(config_path, &snapshot, &error)) {
        return {{"schema", kFsmSchema},
                {"ok", false},
                {"refusal", {{"code", "fsm.freeze_failed"},
                             {"message", "the project could not be frozen: " + error}}}};
    }
    fs::path work(work_directory.empty() ? fs::temp_directory_path() / "sigflow-u2-fsm"
                                        : fs::path(work_directory));
    std::error_code ec;
    fs::create_directories(work, ec);
    const fs::path prefix = work / "fsm.kiss2";
    fs::remove_all(work / "fsm.kiss2", ec);
    // `-origenc` keeps the original encodings, so an encoding is evidence rather than
    // a `s0`/`s1` label; the absolute prefix keeps the output next to the work dir.
    ProjectSnapshot extended = snapshot;
    extended.passes.push_back("fsm_detect");
    extended.passes.push_back("fsm_extract");
    extended.passes.push_back("fsm_export -origenc -o " + prefix.string());
    std::string netlist;
    std::string diagnostics;
    if (!SynthesizeSnapshot(extended, &netlist, &diagnostics)) {
        return {{"schema", kFsmSchema},
                {"ok", false},
                {"refusal", {{"code", "fsm.export_failed"},
                             {"message", "the FSM export failed: " + diagnostics}}}};
    }
    Json fsms = Json::array();
    std::vector<fs::path> written;
    // `-o` writes exactly the requested file; a build without `-o` support writes one
    // file per FSM named after the cell, so the work directory is scanned as a
    // fallback and any sibling `fsm.kiss2*` is accepted.
    std::error_code exists_ec;
    if (fs::exists(prefix, exists_ec)) written.push_back(prefix);
    std::error_code walk_ec;
    for (const auto& entry : fs::recursive_directory_iterator(work, walk_ec)) {
        if (walk_ec) break;
        if (!entry.is_regular_file()) continue;
        const std::string name = entry.path().filename().string();
        if (name.rfind("fsm.kiss2", 0) != 0) continue;
        bool known = false;
        for (const auto& seen : written) {
            if (seen == entry.path()) known = true;
        }
        if (!known) written.push_back(entry.path());
    }
    std::sort(written.begin(), written.end());
    for (const auto& path : written) {
        const Json record = FsmExportRecord(path.filename().string(), "",
                                            path.filename().string(),
                                            ReadText(path.string()));
        if (record.value("ok", false)) fsms.push_back(record);
    }
    if (fsms.empty()) {
        // Say what the scan actually saw: an empty result must not be a mystery.
        Json scanned = Json::array();
        for (const auto& path : written) scanned.push_back(path.string());
        return {{"schema", kFsmSchema},
                {"ok", false},
                {"refusal", {{"code", "fsm.no_engine_output"},
                             {"message", "the export ran but the scan found no KISS2 "
                                         "file in the work directory"},
                             {"work", work.string()},
                             {"prefix_exists", fs::exists(prefix, exists_ec)},
                             {"scanned", scanned}}},
                {"engine", {{"log_tail", diagnostics}}}};
    }
    Json report = FsmReport(fsms, Json::array(), diagnostics);
    report["work"] = work.string();
    return report;
}

}  // namespace sigflow::graph_edit
