#include "graph_edit/u6_buffers.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "graph_edit/u2_source.h"
#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kBufferSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

bool ReadAll(const std::string& path, std::string* out, std::string* error) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        if (error) *error = "cannot open " + path;
        return false;
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    *out = buffer.str();
    return true;
}

bool WriteAll(const std::string& path, const std::string& bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(output);
}

// The encoding is part of the buffer: a file saved with a BOM must keep it.
std::string DetectEncoding(const std::string& bytes) {
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
        static_cast<unsigned char>(bytes[1]) == 0xBB &&
        static_cast<unsigned char>(bytes[2]) == 0xBF) {
        return "utf-8-bom";
    }
    if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF &&
        static_cast<unsigned char>(bytes[1]) == 0xFE) {
        return "utf-16le";
    }
    return "utf-8";
}

std::string StripBom(const std::string& bytes, const std::string& encoding) {
    if (encoding == "utf-8-bom" && bytes.size() >= 3) return bytes.substr(3);
    return bytes;
}

std::string WithBom(const std::string& text, const std::string& encoding) {
    if (encoding == "utf-8-bom") return std::string("\xEF\xBB\xBF") + text;
    return text;
}

std::string Digest(const std::string& bytes) {
    return sigflow::sync::Sha256Hex(bytes);
}

std::string SetDigest(const Json& set) {
    Json texts = Json::array();
    for (const auto& entry : set.value("files", Json::array())) {
        if (!entry.is_object()) continue;
        texts.push_back({{"path", entry.value("path", "")},
                         {"text", entry.value("text", "")},
                         {"encoding", entry.value("encoding", "")}});
    }
    return Digest(texts.dump());
}

const Json* FindEntry(const Json& set, const std::string& path) {
    if (!set.contains("files") || !set["files"].is_array()) return nullptr;
    for (const auto& entry : set["files"]) {
        if (!entry.is_object()) continue;
        if (entry.value("path", "") == path) return &entry;
    }
    return nullptr;
}

}  // namespace

Json CreateBufferSet() {
    return {{"schema", kBufferSchema},
            {"files", Json::array()},
            {"frozen", false},
            {"digest", Digest("[]")}};
}

Json LoadBufferSet(const std::vector<std::string>& paths) {
    Json files = Json::array();
    for (const auto& path : paths) {
        std::string bytes;
        std::string error;
        Json entry = {{"path", path}};
        if (!ReadAll(path, &bytes, &error)) {
            entry["readable"] = false;
            entry["reason"] = error;
            entry["text"] = "";
            entry["encoding"] = "utf-8";
            entry["disk_digest"] = "";
            entry["dirty"] = false;
            files.push_back(entry);
            continue;
        }
        const std::string encoding = DetectEncoding(bytes);
        entry["encoding"] = encoding;
        entry["text"] = StripBom(bytes, encoding);
        entry["disk_digest"] = Digest(bytes);
        entry["disk_bytes"] = static_cast<int>(bytes.size());
        entry["readable"] = true;
        entry["dirty"] = false;
        files.push_back(entry);
    }
    Json set = CreateBufferSet();
    set["files"] = files;
    set["digest"] = SetDigest(set);
    return set;
}

Json BufferText(const Json& set, const std::string& path) {
    const Json* entry = FindEntry(set, path);
    if (entry == nullptr) return Refusal("buffer.unknown_path", "no buffer for " + path);
    return {{"schema", kBufferSchema}, {"ok", true},
            {"path", path},
            {"text", entry->value("text", "")},
            {"encoding", entry->value("encoding", "utf-8")},
            {"dirty", entry->value("dirty", false)}};
}

Json SetBufferText(const Json& set, const std::string& path, const std::string& text) {
    if (!set.is_object() || !set.contains("files")) {
        return Refusal("buffer.invalid_set", "the buffer set has no files array");
    }
    Json next = set;
    bool found = false;
    for (auto& entry : next["files"]) {
        if (!entry.is_object()) continue;
        if (entry.value("path", "") != path) continue;
        entry["text"] = text;
        // Dirty means "differs from what is on disk", not "was typed into".
        entry["dirty"] = Digest(WithBom(text, entry.value("encoding", "utf-8"))) !=
                         entry.value("disk_digest", "");
        found = true;
        break;
    }
    if (!found) {
        // A new buffer for a file that does not exist yet is legitimate.
        next["files"].push_back({{"path", path},
                                 {"text", text},
                                 {"encoding", "utf-8"},
                                 {"disk_digest", ""},
                                 {"readable", false},
                                 {"dirty", true}});
    }
    next["digest"] = SetDigest(next);
    return next;
}

Json SaveBuffer(const Json& set, const std::string& path, const std::string& to) {
    const Json* entry = FindEntry(set, path);
    if (entry == nullptr) return Refusal("buffer.unknown_path", "no buffer for " + path);
    const std::string encoding = entry->value("encoding", "utf-8");
    const std::string bytes = WithBom(entry->value("text", ""), encoding);
    const std::string target = to.empty() ? path : to;
    if (!WriteAll(target, bytes)) {
        return Refusal("buffer.write_failed", "cannot write " + target);
    }
    Json next = set;
    for (auto& item : next["files"]) {
        if (!item.is_object()) continue;
        if (item.value("path", "") != path) continue;
        item["disk_digest"] = Digest(bytes);
        item["disk_bytes"] = static_cast<int>(bytes.size());
        item["dirty"] = false;
        item["readable"] = true;
        if (!to.empty()) item["saved_to"] = to;
    }
    next["digest"] = SetDigest(next);
    // The saved set is still a set, and it also says the write happened: callers check
    // `ok` and keep using the returned set.
    next["ok"] = true;
    next["saved_path"] = target;
    return next;
}

Json FreezeBufferSet(const Json& set) {
    if (!set.is_object() || !set.contains("files")) {
        return Refusal("buffer.invalid_set", "the buffer set has no files array");
    }
    Json frozen = set;          // a deep copy: later edits cannot reach it
    frozen["frozen"] = true;
    frozen["digest"] = SetDigest(frozen);
    frozen["frozen_digest"] = frozen["digest"];
    Json pending = Json::array();
    for (const auto& entry : frozen["files"]) {
        if (!entry.is_object()) continue;
        if (entry.value("dirty", false)) pending.push_back(entry.value("path", ""));
    }
    frozen["dirty_files"] = pending;
    frozen["counts"] = {{"files", frozen["files"].size()},
                        {"dirty", static_cast<int>(pending.size())}};
    return frozen;
}

Json CompareBufferSetToDisk(const Json& set) {
    Json changed = Json::array();
    Json missing = Json::array();
    for (const auto& entry : set.value("files", Json::array())) {
        if (!entry.is_object()) continue;
        const std::string path = entry.value("path", "");
        // A buffer that was never on disk cannot have changed under us.
        const std::string expected = entry.value("disk_digest", "");
        if (expected.empty()) continue;
        std::string bytes;
        std::string error;
        if (!ReadAll(path, &bytes, &error)) {
            missing.push_back({{"path", path}, {"reason", error}});
            continue;
        }
        const std::string actual = Digest(bytes);
        if (actual != expected) {
            changed.push_back({{"path", path},
                               {"expected", expected},
                               {"actual", actual},
                               {"dirty", entry.value("dirty", false)}});
        }
    }
    const bool clean = changed.empty() && missing.empty();
    return {{"schema", kBufferSchema},
            {"ok", clean},
            {"changed", changed},
            {"missing", missing},
            {"counts", {{"changed", changed.size()}, {"missing", missing.size()}}},
            {"note", clean ? "every buffer still matches the disk it was loaded from"
                           : "the disk changed under the editor; the build must use the "
                             "frozen snapshot, not these files"}};
}

Json BufferDiagnostics(const Json& set) {
    Json files = Json::array();
    Json totals = {{"errors", 0}, {"warnings", 0}};
    for (const auto& entry : set.value("files", Json::array())) {
        if (!entry.is_object()) continue;
        const std::string path = entry.value("path", "");
        const std::string text = entry.value("text", "");
        Json diagnostics = Json::array();
        // The scanner is the same one the frontend uses, so a buffer's diagnostics agree
        // with what a build would see.
        try {
            const auto modules = ScanFile(text, path, {});
            for (const auto& item : modules) {
                const SourceModuleSpan& span = item.second;
                for (const auto& note : span.notes) {
                    diagnostics.push_back({{"code", "scan.skipped_construct"},
                                           {"message", note},
                                           {"severity", "warning"},
                                           {"module", item.first}});
                }
                if (span.ports.empty() && span.instances.empty() &&
                    span.assigns.empty()) {
                    diagnostics.push_back({{"code", "scan.empty_module"},
                                           {"message", "module " + item.first +
                                                           " declares nothing"},
                                           {"severity", "warning"},
                                           {"module", item.first}});
                }
            }
        } catch (const std::exception& error) {
            diagnostics.push_back({{"code", "scan.failed"},
                                   {"message", error.what()},
                                   {"severity", "error"}});
        }
        int errors = 0;
        for (const auto& item : diagnostics) {
            if (item.value("severity", "") == "error") ++errors;
        }
        totals["errors"] = totals["errors"].get<int>() + errors;
        totals["warnings"] = totals["warnings"].get<int>() + (diagnostics.size() - errors);
        files.push_back({{"path", path},
                         {"diagnostics", diagnostics},
                         {"counts", {{"errors", errors},
                                     {"warnings", static_cast<int>(diagnostics.size()) - errors}}}});
    }
    return {{"schema", kBufferSchema}, {"ok", true}, {"files", files}, {"totals", totals}};
}

}  // namespace sigflow::graph_edit
