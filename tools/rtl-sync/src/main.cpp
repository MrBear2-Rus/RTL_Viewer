// rtl-sync CLI —— 图码来源索引的查询工具（第一片）
//
//   rtl-sync index <netlist.json> --source <file.v> [--stage rtl] [--out map.json]
//                                  [--strict] [--json] [--strip-bom] [--max-diag N]
//   rtl-sync at    <map.json> (--offset N | --line L --col C) [--json]
//   rtl-sync node  <map.json> [cell:|wire:|port:|module:]<name> [--module M] [--json]
//   rtl-sync stats <map.json> [--json]
#include "source_map.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

using namespace sigflow::sync;
using nlohmann::json;

namespace {

int Usage() {
    std::cout <<
        "rtl-sync — 图码双向同步的源范围索引（Vosys write_json → span 表）\n\n"
        "  rtl-sync index <netlist.json> --source <file.v> [--source <more.v>] [--stage rtl]\n"
        "                                [--out map.json] [--producer S] [--passes a,b]\n"
        "                                [--top T] [--bit-budget N] [--strict] [--json]\n"
        "                                [--strip-bom] [--no-bits] [--max-diag N]\n"
        "  rtl-sync at    <map.json> (--offset N | --line L --col C) [--file F] [--json]\n"
        "  rtl-sync node  <map.json> [cell:|wire:|port:|module:]<name> [--module M] [--json]\n"
        "  rtl-sync module <map.json> <module> [--json]\n"
        "  rtl-sync bit   <map.json> <bit-id|0|1|x|z> [--json]\n"
        "  rtl-sync net   <map.json> <net-name> [--json]\n"
        "  rtl-sync stats <map.json> [--json]\n\n"
        "退出码：0 成功；1 用法错误；2 输入/数据错误；3 查询无结果；4 --strict 发现质量问题\n";
    return 1;
}

bool ReadFile(const std::string& path, std::string* out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    *out = ss.str();
    return true;
}

/// map JSON 不含源文本；能用源文件就重新载入，用于打印切片。
Snapshot LoadSnapshotFor(const SourceMap& map) {
    Snapshot snap = map.snapshot();
    if (!snap.path.empty()) {
        std::string ignored;
        Snapshot loaded = Snapshot::Load(snap.path, &ignored);
        if (loaded.size() > 0) snap = loaded;
    }
    return snap;
}

std::string FormatBitOwners(const SourceMap& map, const Snapshot& snap, const BitInfo& info) {
    std::string out;
    for (const auto& owner : info.owners) {
        out += "  owner " + owner.subject.key() + " " + owner.pin + "[" +
               std::to_string(owner.index) + "]\n";
        const auto spans = map.SpansOf(owner.subject.key());
        if (!spans.empty() && snap.size())
            out += "      \"" + snap.Escape(spans.front()->span) + "\"\n";
    }
    return out;
}

std::string LineColOf(const Snapshot& snap, uint32_t offset) {
    if (snap.lines.empty()) return "?";
    auto it = std::upper_bound(snap.lines.begin(), snap.lines.end(), offset);
    size_t index = (size_t)(it - snap.lines.begin());
    if (index == 0) return "?";
    uint32_t line = (uint32_t)index;
    uint32_t col = offset - snap.lines[line - 1] + 1;
    return std::to_string(line) + "." + std::to_string(col);
}

void PrintStats(const SourceMap& map) {
    const Stats& s = map.stats();
    std::printf("sources  %zu file(s)\n", map.sources().files().size());
    for (const auto& file : map.sources().files()) {
        std::printf("  %-58s %zu bytes  %u lines  sha %s\n", file.path.c_str(), file.size(),
                    file.LineCount(), file.sha256.substr(0, 12).c_str());
    }
    std::printf("netlist  sha256 %s\n", map.netlist_sha256().substr(0, 16).c_str());
    std::printf("mapping  %s%s\n", map.mapping_id().substr(0, 16).c_str(),
                map.bits_auto_skipped() ? "  (bits auto-skipped: over budget)" : "");
    std::printf("stage    %s\n", map.options().stage.c_str());
    std::printf("objects  modules %d  cells %d  nets %d  ports %d\n", s.modules, s.cells, s.nets,
                s.ports);
    std::printf("spans    entries %d  with_src %d  coarse %d  ambiguous %d\n", s.entries,
                s.with_src, s.coarse, s.ambiguous);
    std::printf("bits     total %d  multi-driver %d  const %d  undriven %d\n", s.bits,
                s.multi_driver_bits, s.const_bits, s.undriven_bits);
    std::printf("issues   no_src %d  generated %d  sentinel %d  bad_format %d  "
                "out_of_bounds %d  path_mismatch %d\n",
                s.no_src, s.generated, s.sentinel, s.bad_format, s.out_of_bounds,
                s.path_mismatch);
}

void PrintDiagnostics(const SourceMap& map, int max_per_reason) {
    std::vector<std::string> reasons;
    for (const auto& d : map.diagnostics()) {
        if (std::find(reasons.begin(), reasons.end(), d.reason) == reasons.end())
            reasons.push_back(d.reason);
    }
    for (const auto& reason : reasons) {
        int shown = 0, total = 0;
        for (const auto& d : map.diagnostics())
            if (d.reason == reason) ++total;
        std::printf("  [%s] %d\n", reason.c_str(), total);
        for (const auto& d : map.diagnostics()) {
            if (d.reason != reason) continue;
            if (shown >= max_per_reason) break;
            std::printf("      %-46s %s %s\n", d.subject.c_str(), d.object.c_str(),
                        d.detail.c_str());
            ++shown;
        }
        if (total > shown) std::printf("      … %d more\n", total - shown);
    }
}

void PrintEntries(const SourceMap& map, const std::vector<const Entry*>& entries, bool as_json) {
    std::map<std::string, Snapshot> cache;
    auto snapshotFor = [&](const std::string& norm) -> const Snapshot* {
        auto it = cache.find(norm);
        if (it != cache.end()) return it->second.size() ? &it->second : nullptr;
        Snapshot snap;
        for (const auto& file : map.sources().files())
            if (file.norm == norm) { snap = file; break; }
        if (!snap.path.empty()) {
            std::string ignored;
            Snapshot loaded = Snapshot::Load(snap.path, &ignored);
            if (loaded.size() > 0) snap = loaded;
        }
        cache[norm] = snap;
        auto& stored = cache[norm];
        return stored.size() ? &stored : nullptr;
    };
    if (as_json) {
        json out = json::array();
        for (const Entry* e : entries) {
            const Snapshot* snap = snapshotFor(e->file);
            out.push_back({{"start", e->span.start},
                           {"end", e->span.end},
                           {"file", e->file},
                           {"line", snap ? LineColOf(*snap, e->span.start) : "?"},
                           {"kind", ToString(e->kind)},
                           {"prov", e->provenance},
                           {"coarse", e->coarse},
                           {"ambiguous", e->ambiguous},
                           {"module", e->subject.module},
                           {"object_kind", ToString(e->subject.kind)},
                           {"name", e->subject.name},
                           {"hdlname", e->subject.hdlname},
                           {"slice", (snap && !e->span.empty()) ? snap->Escape(e->span)
                                                                : std::string()}});
        }
        std::cout << out.dump(2) << "\n";
        return;
    }
    for (const Entry* e : entries) {
        const Snapshot* snap = snapshotFor(e->file);
        const std::string where =
            (snap && !e->span.empty()) ? LineColOf(*snap, e->span.start) : "?";
        std::printf("  [%6u..%-6u] %-14s %-6s %s  %s\n", e->span.start, e->span.end,
                    ToString(e->kind), where.c_str(),
                    e->coarse ? "(coarse)" : "        ", e->subject.key().c_str());
        if (snap && !e->span.empty())
            std::printf("      \"%s\"\n", snap->Escape(e->span).c_str());
    }
}

std::string SubjectKeyFromSpec(const std::string& spec, const std::string& module,
                               std::string* kind_out, std::string* name_out) {
    std::string kind = "cell";
    std::string name = spec;
    size_t colon = spec.find(':');
    if (colon != std::string::npos) {
        kind = spec.substr(0, colon);
        name = spec.substr(colon + 1);
    }
    *kind_out = kind;
    *name_out = name;
    return module + "|" + kind + "|" + name;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) return Usage();
    const std::string cmd = argv[1];

    if (cmd == "index") {
        std::string netlist_path;
        std::vector<std::string> source_paths;
        std::string stage = "rtl";
        std::string out_path;
        std::string producer, passes, top;
        int bit_budget = 20000;
        bool strict = false, as_json = false, strip_bom = false, no_bits = false;
        int max_diag = 3;
        for (int i = 2; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--source" && i + 1 < argc) source_paths.push_back(argv[++i]);
            else if (a == "--stage" && i + 1 < argc) stage = argv[++i];
            else if (a == "--out" && i + 1 < argc) out_path = argv[++i];
            else if (a == "--producer" && i + 1 < argc) producer = argv[++i];
            else if (a == "--passes" && i + 1 < argc) passes = argv[++i];
            else if (a == "--top" && i + 1 < argc) top = argv[++i];
            else if (a == "--bit-budget" && i + 1 < argc) bit_budget = std::atoi(argv[++i]);
            else if (a == "--max-diag" && i + 1 < argc) max_diag = std::atoi(argv[++i]);
            else if (a == "--strict") strict = true;
            else if (a == "--json") as_json = true;
            else if (a == "--strip-bom") strip_bom = true;
            else if (a == "--no-bits") no_bits = true;
            else if (a.rfind("--", 0) == 0) { std::fprintf(stderr, "unknown option: %s\n", a.c_str()); return 1; }
            else netlist_path = a;
        }
        if (netlist_path.empty() || source_paths.empty()) return Usage();

        SourceSet sources;
        for (const auto& path : source_paths) {
            std::string err;
            Snapshot snap = Snapshot::Load(path, &err);
            if (!err.empty()) { std::fprintf(stderr, "%s\n", err.c_str()); return 2; }
            sources.Add(std::move(snap));
        }

        std::string netlist;
        if (!ReadFile(netlist_path, &netlist)) {
            std::fprintf(stderr, "cannot read netlist: %s\n", netlist_path.c_str());
            return 2;
        }

        BuildOptions opt;
        opt.stage = stage;
        opt.strip_bom = strip_bom;
        opt.emit_bits = !no_bits;
        opt.bit_budget = bit_budget;
        opt.producer = producer;
        opt.passes = passes;
        opt.top = top;
        std::string err;
        SourceMap map = SourceMap::Build(netlist, sources, opt, &err);
        if (!err.empty()) { std::fprintf(stderr, "%s\n", err.c_str()); return 2; }

        if (as_json) {
            std::cout << map.ToJson() << "\n";
        } else {
            PrintStats(map);
            const Stats& s = map.stats();
            const int issues = s.bad_format + s.out_of_bounds + s.path_mismatch;
            if (issues > 0 || !map.diagnostics().empty()) {
                std::printf("diagnostics:\n");
                PrintDiagnostics(map, max_diag);
            }
        }
        if (!out_path.empty()) {
            std::ofstream out(out_path, std::ios::binary);
            if (!out) { std::fprintf(stderr, "cannot write: %s\n", out_path.c_str()); return 2; }
            out << map.ToJson();
        }
        if (strict) {
            const Stats& s = map.stats();
            if (s.bad_format + s.out_of_bounds + s.path_mismatch > 0) {
                std::fprintf(stderr, "strict: %d bad_format, %d out_of_bounds, %d path_mismatch\n",
                             s.bad_format, s.out_of_bounds, s.path_mismatch);
                return 4;
            }
        }
        return 0;
    }

    if (cmd == "at") {
        std::string map_path = argv[2];
        uint32_t offset = 0;
        bool have_offset = false;
        uint32_t line = 0, col = 0;
        bool as_json = false;
        std::string file;
        for (int i = 3; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--offset" && i + 1 < argc) { offset = (uint32_t)std::strtoul(argv[++i], nullptr, 10); have_offset = true; }
            else if (a == "--line" && i + 1 < argc) line = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
            else if (a == "--col" && i + 1 < argc) col = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
            else if (a == "--file" && i + 1 < argc) file = argv[++i];
            else if (a == "--json") as_json = true;
            else return Usage();
        }
        std::string text, err;
        if (!ReadFile(map_path, &text)) { std::fprintf(stderr, "cannot read map: %s\n", map_path.c_str()); return 2; }
        SourceMap map = SourceMap::FromJson(text, &err);
        if (!err.empty()) { std::fprintf(stderr, "%s\n", err.c_str()); return 2; }
        if (file.empty() && map.sources().Primary()) file = map.sources().Primary()->norm;
        if (!have_offset) {
            if (line == 0 || col == 0) return Usage();
            // 用指定文件的真实内容算 offset（map 里的 lines 只作兜底，且不带源文本）。
            Snapshot frame;
            for (const auto& candidate : map.sources().files())
                if (file.empty() || candidate.norm == file) { frame = candidate; break; }
            if (frame.path.empty()) frame = map.snapshot();
            std::string ignored;
            Snapshot loaded = Snapshot::Load(frame.path, &ignored);
            if (loaded.size() > 0) frame = loaded;
            offset = frame.LocateLineCol(line, col);
            if (offset == UINT32_MAX) { std::fprintf(stderr, "line/col out of range\n"); return 2; }
        }
        auto found = map.LocateAt(offset, file);
        if (!as_json) {
            std::printf("offset %u == %s\n", offset, LineColOf(map.snapshot(), offset).c_str());
            if (found.empty()) std::printf("  (no span covers this offset)\n");
        }
        PrintEntries(map, found, as_json);
        return found.empty() ? 3 : 0;
    }

    if (cmd == "node") {
        if (argc < 4) return Usage();
        std::string map_path = argv[2];
        std::string spec = argv[3];
        std::string module;
        bool as_json = false;
        for (int i = 4; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--module" && i + 1 < argc) module = argv[++i];
            else if (a == "--json") as_json = true;
            else return Usage();
        }
        std::string text, err;
        if (!ReadFile(map_path, &text)) { std::fprintf(stderr, "cannot read map: %s\n", map_path.c_str()); return 2; }
        SourceMap map = SourceMap::FromJson(text, &err);
        if (!err.empty()) { std::fprintf(stderr, "%s\n", err.c_str()); return 2; }

        std::string kind, name;
        SubjectKeyFromSpec(spec, module, &kind, &name);
        std::vector<const Entry*> found;
        for (const auto& e : map.entries()) {
            if (ToString(e.subject.kind) != kind) continue;
            if (e.subject.name != name) continue;
            if (!module.empty() && e.subject.module != module) continue;
            found.push_back(&e);
        }
        if (!as_json) {
            std::printf("subject %s:%s  (%zu span%s)\n", kind.c_str(), name.c_str(),
                        found.size(), found.size() == 1 ? "" : "s");
            if (found.empty()) std::printf("  (not present in this map)\n");
        }
        PrintEntries(map, found, as_json);
        return found.empty() ? 3 : 0;
    }

    if (cmd == "module") {
        if (argc < 4) return Usage();
        std::string text, err;
        if (!ReadFile(argv[2], &text)) {
            std::fprintf(stderr, "cannot read map: %s\n", argv[2]);
            return 2;
        }
        SourceMap map = SourceMap::FromJson(text, &err);
        if (!err.empty()) { std::fprintf(stderr, "%s\n", err.c_str()); return 2; }
        const std::string name = argv[3];
        const bool as_json = (argc > 4 && std::string(argv[4]) == "--json");
        auto it = map.modules().find(name);
        if (it == map.modules().end()) {
            if (!as_json) std::printf("module %s not present in this map\n", name.c_str());
            return 3;
        }
        const ModuleLocation& location = it->second;
        if (as_json) {
            json j;
            j["module"] = location.name;
            j["hdlname"] = location.hdlname;
            j["paths"] = location.paths;
            j["ambiguous"] = location.ambiguous;
            j["truncated"] = location.truncated;
            std::cout << j.dump(2) << "\n";
        } else {
            std::printf("module %s%s\n", location.name.c_str(),
                        location.hdlname.empty() ? "" : ("  (" + location.hdlname + ")").c_str());
            for (const auto& path : location.paths) std::printf("  path %s\n", path.c_str());
            if (location.ambiguous) std::printf("  (ambiguous: instantiated more than once)\n");
            if (location.truncated) std::printf("  (truncated: path enumeration hit a limit)\n");
        }
        return 0;
    }

    if (cmd == "bit") {
        if (argc < 4) return Usage();
        std::string text, err;
        if (!ReadFile(argv[2], &text)) {
            std::fprintf(stderr, "cannot read map: %s\n", argv[2]);
            return 2;
        }
        SourceMap map = SourceMap::FromJson(text, &err);
        if (!err.empty()) { std::fprintf(stderr, "%s\n", err.c_str()); return 2; }
        std::string raw = argv[3];
        std::string module;
        bool as_json = false;
        for (int i = 4; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--module" && i + 1 < argc) module = argv[++i];
            else if (a == "--json") as_json = true;
            else return Usage();
        }
        std::string bit = raw;
        if (raw == "0" || raw == "1" || raw == "x" || raw == "z") bit = "\"" + raw + "\"";
        std::vector<std::pair<std::string, const BitInfo*>> matches;
        for (const auto& kv : map.bits()) {
            const size_t hash = kv.first.rfind('#');
            const std::string key_bit =
                hash == std::string::npos ? kv.first : kv.first.substr(hash + 1);
            const std::string key_mod =
                hash == std::string::npos ? std::string() : kv.first.substr(0, hash);
            if (key_bit != bit) continue;
            if (!module.empty() && key_mod != module) continue;
            matches.emplace_back(kv.first, &kv.second);
        }
        if (matches.empty()) {
            if (!as_json) std::printf("bit %s not present in this map\n", raw.c_str());
            return 3;
        }
        const Snapshot snap = LoadSnapshotFor(map);
        if (as_json) {
            json out = json::array();
            for (const auto& m : matches) {
                json owners = json::array();
                for (const auto& o : m.second->owners)
                    owners.push_back({{"module", o.subject.module},
                                      {"object_kind", ToString(o.subject.kind)},
                                      {"name", o.subject.name},
                                      {"pin", o.pin},
                                      {"index", o.index}});
                json j;
                j["key"] = m.first;
                j["kind"] = m.second->kind;
                if (!m.second->constant.empty()) j["constant"] = m.second->constant;
                j["owners"] = std::move(owners);
                out.push_back(std::move(j));
            }
            std::cout << out.dump(2) << "\n";
        } else {
            for (const auto& m : matches) {
                std::printf("bit %s  kind %s\n", m.first.c_str(), m.second->kind.c_str());
                if (!m.second->constant.empty())
                    std::printf("  constant %s\n", m.second->constant.c_str());
                if (m.second->owners.empty()) std::printf("  (no driver)\n");
                std::printf("%s", FormatBitOwners(map, snap, *m.second).c_str());
            }
        }
        return 0;
    }

    if (cmd == "net") {
        if (argc < 4) return Usage();
        std::string text, err;
        if (!ReadFile(argv[2], &text)) {
            std::fprintf(stderr, "cannot read map: %s\n", argv[2]);
            return 2;
        }
        SourceMap map = SourceMap::FromJson(text, &err);
        if (!err.empty()) { std::fprintf(stderr, "%s\n", err.c_str()); return 2; }
        const std::string name = argv[3];
        std::string module;
        bool as_json = false;
        for (int i = 4; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--module" && i + 1 < argc) module = argv[++i];
            else if (a == "--json") as_json = true;
            else return Usage();
        }
        const std::string suffix = "#" + name;
        std::vector<const std::pair<const std::string, std::vector<std::string>>*> hits;
        for (const auto& kv : map.net_bits()) {
            if (!module.empty()) {
                if (kv.first != module + "#" + name) continue;
            } else if (!(kv.first.size() >= suffix.size() &&
                         kv.first.compare(kv.first.size() - suffix.size(), suffix.size(),
                                          suffix) == 0)) {
                continue;
            }
            hits.push_back(&kv);
        }
        if (hits.empty()) {
            if (!as_json) std::printf("net %s not present in this map\n", name.c_str());
            return 3;
        }
        if (as_json) {
            json out = json::array();
            for (const auto* hit : hits) {
                json bits = json::array();
                for (const auto& key : hit->second) {
                    auto found = map.bits().find(key);
                    json item;
                    item["bit"] = key;
                    if (found != map.bits().end()) {
                        item["kind"] = found->second.kind;
                        json owners = json::array();
                        for (const auto& o : found->second.owners)
                            owners.push_back({{"name", o.subject.name}, {"pin", o.pin},
                                              {"index", o.index}});
                        item["owners"] = std::move(owners);
                    }
                    bits.push_back(std::move(item));
                }
                json entry;
                entry["key"] = hit->first;
                entry["bits"] = std::move(bits);
                out.push_back(std::move(entry));
            }
            std::cout << out.dump(2) << "\n";
        } else {
            for (const auto* hit : hits) {
                std::printf("%s  %zu bit(s)\n", hit->first.c_str(), hit->second.size());
                for (const auto& key : hit->second) {
                    auto found = map.bits().find(key);
                    if (found == map.bits().end()) {
                        std::printf("  bit %-14s (not indexed)\n", key.c_str());
                        continue;
                    }
                    const BitInfo& info = found->second;
                    std::printf("  bit %-14s %-9s drivers %zu%s\n", key.c_str(),
                                info.kind.c_str(), info.owners.size(),
                                info.owners.size() > 1 ? "  (multi-driver)" : "");
                    for (const auto& o : info.owners)
                        std::printf("      %s.%s[%d]\n", o.subject.key().c_str(), o.pin.c_str(),
                                    o.index);
                }
            }
        }
        return 0;
    }

    if (cmd == "stats") {
        std::string text, err;
        if (!ReadFile(argv[2], &text)) { std::fprintf(stderr, "cannot read map: %s\n", argv[2]); return 2; }
        SourceMap map = SourceMap::FromJson(text, &err);
        if (!err.empty()) { std::fprintf(stderr, "%s\n", err.c_str()); return 2; }
        if (argc > 3 && std::string(argv[3]) == "--json") {
            json j = {{"modules", map.stats().modules}, {"cells", map.stats().cells},
                      {"nets", map.stats().nets}, {"ports", map.stats().ports},
                      {"entries", map.stats().entries}, {"with_src", map.stats().with_src},
                      {"coarse", map.stats().coarse}, {"ambiguous", map.stats().ambiguous},
                      {"no_src", map.stats().no_src}, {"generated", map.stats().generated},
                      {"sentinel", map.stats().sentinel},
                      {"bad_format", map.stats().bad_format},
                      {"out_of_bounds", map.stats().out_of_bounds},
                      {"path_mismatch", map.stats().path_mismatch},
                      {"bits", map.stats().bits},
                      {"multi_driver_bits", map.stats().multi_driver_bits},
                      {"const_bits", map.stats().const_bits},
                      {"undriven_bits", map.stats().undriven_bits}};
            std::cout << j.dump(2) << "\n";
        } else {
            PrintStats(map);
        }
        return 0;
    }

    return Usage();
}
