#include "engine.h"
#include "kernel/yosys.h"
#include "kernel/register.h"
#include "frontends/verilog/verilog_frontend.h"
#include "frontends/ast/ast.h"
#include "log_scope.h"
#include <mutex>
#include <thread>
#include <sstream>
#include <algorithm>
#include <functional>
#include <memory>
#include <filesystem>
#include <list>
#include <cctype>
#include <map>
#include <cctype>
#include <set>
#include <tuple>
#include <iterator>

namespace Yosys::VERILOG_FRONTEND {
extern std::vector<AST::AstNode*> ast_stack;
extern AST::AstNode* current_ast_mod;
}
namespace Yosys { extern const char* yosys_version_str; }

namespace {
thread_local sigflow::rtl::Result* transformation_sink = nullptr;
thread_local std::uint64_t transformation_pass_index = 0;
thread_local std::uint64_t transformation_total_bits = 0;

sigflow::rtl::TransformationBit DescribeBit(const Yosys::RTLIL::SigBit& bit) {
    sigflow::rtl::TransformationBit result;
    if (bit.wire) {
        result.wire = bit.wire->name.str();
        result.offset = bit.offset;
    } else {
        switch (bit.data) {
            case Yosys::RTLIL::State::S0: result.constant = "0"; break;
            case Yosys::RTLIL::State::S1: result.constant = "1"; break;
            case Yosys::RTLIL::State::Sx: result.constant = "x"; break;
            case Yosys::RTLIL::State::Sz: result.constant = "z"; break;
            default: result.constant = "unknown"; break;
        }
    }
    return result;
}
}

extern "C" void sigflow_opt_expr_event(Yosys::RTLIL::Module* module,
                                       Yosys::RTLIL::Cell* cell,
                                       const Yosys::RTLIL::SigSpec& outputs,
                                       const Yosys::RTLIL::SigSpec& replacements,
                                       const std::string& rule,
                                       const std::string& output_port) noexcept {
    if (!transformation_sink) return;
    try {
        constexpr std::size_t limit = 10000;
        if (transformation_sink->transformation_events.size() >= limit) {
            transformation_sink->transformation_events_truncated = true;
            return;
        }
        sigflow::rtl::TransformationEvent event;
        event.pass = "opt_expr";
        event.rule = rule;
        event.module = module->name.str();
        event.cell = cell->name.str();
        event.cell_type = cell->type.str();
        event.output_port = output_port;
        event.enclosing_pass_index = transformation_pass_index;
        event.source_hint = cell->get_src_attribute();
        if (event.source_hint.size() > 4096) {
            event.source_hint.clear();
            transformation_sink->transformation_events_truncated = true;
        }
        constexpr int bit_limit = 65536;
        const auto total = static_cast<std::uint64_t>(outputs.size()) +
                           static_cast<std::uint64_t>(replacements.size());
        if (outputs.size() == replacements.size() && outputs.size() <= bit_limit &&
            transformation_total_bits + total <= 1000000) {
            for (const auto bit : outputs) event.outputs.push_back(DescribeBit(bit));
            for (const auto bit : replacements) event.replacements.push_back(DescribeBit(bit));
            event.bit_mapping_complete = true;
            transformation_total_bits += total;
        } else {
            transformation_sink->transformation_events_truncated = true;
        }
        transformation_sink->transformation_events.push_back(std::move(event));
    } catch (...) {
        transformation_sink->transformation_events_truncated = true;
    }
}

namespace sigflow::rtl {
const char* EngineVersion() noexcept {
    return Yosys::yosys_version_str;
}
namespace {
std::string ParserText(const std::string& bytes) {
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xef &&
        static_cast<unsigned char>(bytes[1]) == 0xbb &&
        static_cast<unsigned char>(bytes[2]) == 0xbf)
        return bytes.substr(3);
    return bytes;
}
thread_local std::vector<SourceBuffer>* includeSink = nullptr;
thread_local const ProjectConfig* includeProject = nullptr;
std::string IncludeKey(const std::string& path) {
    std::error_code error;
    auto absolute = std::filesystem::absolute(std::filesystem::path(path), error);
    auto key = (error ? std::filesystem::path(path) : absolute).lexically_normal().generic_string();
#ifdef _WIN32
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return std::tolower(c); });
#endif
    return key;
}
}
bool FrozenIncludesEnabled() { return includeProject && includeProject->use_frozen_includes; }
bool ResolveFrozenInclude(const std::string& name, const std::string& parent,
                          const std::list<std::string>& dirs, std::string& resolved,
                          std::string& contents) {
    if (!FrozenIncludesEnabled()) return false;
    std::vector<std::filesystem::path> candidates{std::filesystem::path(name)};
    if (std::filesystem::path(name).is_relative()) {
        candidates.push_back(std::filesystem::path(parent).parent_path() / name);
        for (const auto& dir : dirs) candidates.push_back(std::filesystem::path(dir) / name);
    }
    for (const auto& candidate : candidates) {
        const auto key = IncludeKey(candidate.string());
        for (const auto& item : includeProject->frozen_includes) {
            if (IncludeKey(item.filename) == key) {
                resolved = item.filename;
                contents = ParserText(item.contents);
                return true;
            }
        }
    }
    return false;
}
void RecordInclude(const std::string& filename, const std::string& contents) {
    if (includeSink) includeSink->push_back({filename, contents});
}
std::mutex& YosysMutex() {
    static std::mutex mutex;
    return mutex;
}

std::vector<std::string> SplitPass(const std::string& text, const std::string& top) {
    std::vector<std::string> tokens;
    std::string current;
    char quote = 0;
    bool escaped = false;
    auto emit = [&] {
        if (current.empty()) return;
        std::string value = current;
        const std::string placeholder = "{top}";
        size_t at = 0;
        while ((at = value.find(placeholder, at)) != std::string::npos) {
            value.replace(at, placeholder.size(), top);
            at += top.size();
        }
        tokens.push_back(std::move(value));
        current.clear();
    };
    for (char ch : text) {
        if (escaped) { current.push_back(ch); escaped = false; continue; }
        if (ch == '\\' && quote) { escaped = true; continue; }
        if (quote) {
            if (ch == quote) quote = 0;
            else current.push_back(ch);
            continue;
        }
        if (ch == '\'' || ch == '"') { quote = ch; continue; }
        if (std::isspace(static_cast<unsigned char>(ch))) emit();
        else current.push_back(ch);
    }
    emit();
    return tokens;
}

bool FindRecursiveHierarchy(Yosys::RTLIL::Design& design, const std::string& top,
                            std::string* cycle, bool* may_be_conditional) {
    using Yosys::AST::AstModule;
    using Yosys::AST::AstNode;
    struct Edge { std::string target; bool conditional = false; };
    std::map<std::string, std::vector<Edge>> edges;
    std::set<std::string> modules;
    for (auto* module : design.modules()) {
        auto* ast_module = dynamic_cast<AstModule*>(module);
        if (ast_module == nullptr || ast_module->ast == nullptr) continue;
        const auto name = Yosys::RTLIL::unescape_id(module->name);
        modules.insert(name);
        auto& outgoing = edges[name];
        std::function<void(const AstNode*, bool)> walk = [&](const AstNode* node, bool conditional) {
            if (node == nullptr) return;
            const bool in_generate = conditional || node->type == Yosys::AST::AST_GENIF ||
                node->type == Yosys::AST::AST_GENFOR || node->type == Yosys::AST::AST_GENCASE;
            if (node->type == Yosys::AST::AST_CELL && !node->children.empty() &&
                node->children.front() != nullptr &&
                node->children.front()->type == Yosys::AST::AST_CELLTYPE) {
                const auto target = Yosys::RTLIL::unescape_id(node->children.front()->str);
                outgoing.push_back({target, in_generate});
            }
            for (const auto* child : node->children) walk(child, in_generate);
        };
        walk(ast_module->ast, false);
    }
    if (modules.empty()) return false;
    const auto root = top.empty() ? *modules.begin() : Yosys::RTLIL::unescape_id(top);
    if (!modules.count(root)) return false;

    std::map<std::string, int> color;
    std::vector<std::string> node_stack;
    std::vector<bool> edge_stack;
    bool found = false;
    std::function<void(const std::string&)> visit = [&](const std::string& current) {
        if (found) return;
        color[current] = 1;
        node_stack.push_back(current);
        for (const auto& edge : edges[current]) {
            if (!modules.count(edge.target)) continue;
            if (color[edge.target] == 1) {
                auto begin = std::find(node_stack.begin(), node_stack.end(), edge.target);
                std::ostringstream path;
                bool conditional = edge.conditional;
                for (auto it = begin; it != node_stack.end(); ++it) {
                    if (it != begin) path << " -> ";
                    path << *it;
                    const auto index = static_cast<size_t>(std::distance(node_stack.begin(), it));
                    if (index < edge_stack.size()) conditional = conditional || edge_stack[index];
                }
                path << " -> " << edge.target;
                if (cycle) *cycle = path.str();
                if (may_be_conditional) *may_be_conditional = conditional;
                found = true;
                return;
            }
            if (color[edge.target] == 0) {
                edge_stack.push_back(edge.conditional);
                visit(edge.target);
                edge_stack.pop_back();
                if (found) return;
            }
        }
        node_stack.pop_back();
        color[current] = 2;
    };
    visit(root);
    return found;
}

Result GenerateProject(const ProjectConfig& project) {
    Result result;
    // Yosys owns global state, so requests serialize. A queued request must
    // still respect cancellation and its deadline while another build runs.
    std::unique_lock<std::mutex> lock(YosysMutex(), std::defer_lock);
    if (!project.cancelled && project.deadline == std::chrono::steady_clock::time_point{}) {
        lock.lock();
    } else {
        for (;;) {
            bool cancelled = false;
            try {
                cancelled = project.cancelled && project.cancelled();
            } catch (const std::exception& e) {
                result.diagnostics = std::string("Engine exception in cancellation callback: ") + e.what();
                return result;
            } catch (...) {
                result.diagnostics = "Unknown engine exception in cancellation callback";
                return result;
            }
            if (cancelled) {
                result.diagnostics = "CANCELLED: project frontend request was cancelled while waiting for the engine\n";
                return result;
            }
            if (project.deadline != std::chrono::steady_clock::time_point{} &&
                std::chrono::steady_clock::now() >= project.deadline) {
                result.diagnostics = "TIMEOUT: project frontend deadline expired while waiting for the engine\n";
                return result;
            }
            if (lock.try_lock()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    struct TransformationScope {
        explicit TransformationScope(Result* result, bool enabled) {
            transformation_sink = enabled ? result : nullptr;
            transformation_total_bits = 0;
        }
        ~TransformationScope() { transformation_sink = nullptr; }
    } transformation_scope(&result, project.capture_transformation_events);
    if (project.sources.empty()) {
        result.diagnostics = "Project contains no source files";
        return result;
    }
    if (project.use_frozen_includes) {
        std::map<std::string, std::string> keys;
        for (const auto& include : project.frozen_includes) {
            const auto inserted = keys.emplace(IncludeKey(include.filename), include.contents);
            if (include.filename.empty() || (!inserted.second && inserted.first->second != include.contents)) {
                result.diagnostics = "Empty or inconsistent frozen include path";
                return result;
            }
        }
    }
    std::ostringstream diagnostics;
    Yosys::yosys_setup();
    // Each request owns a new Design; reset Yosys' process-global name counter so
    // repeated builds of the same snapshots have comparable internal names.
    Yosys::autoidx = 1;
    LogScope logScope(diagnostics);
    struct IncludeScope {
        IncludeScope(std::vector<SourceBuffer>& target, const ProjectConfig& project) {
            includeSink = &target; includeProject = &project;
        }
        ~IncludeScope() { includeSink = nullptr; includeProject = nullptr; }
    } includeScope(result.included_sources, project);
    struct FrontendAbort {};
    auto check_abort = [&] {
        if (project.cancelled && project.cancelled()) {
            diagnostics << "CANCELLED: project frontend request was cancelled between stages\n";
            throw FrontendAbort{};
        }
        if (project.deadline != std::chrono::steady_clock::time_point{} &&
            std::chrono::steady_clock::now() >= project.deadline) {
            diagnostics << "TIMEOUT: project frontend deadline expired between stages\n";
            throw FrontendAbort{};
        }
    };
    using ObjectKey = std::tuple<std::string, std::string, std::string>;
    auto inventory = [&](Yosys::RTLIL::Design* design, std::set<ObjectKey>* objects) {
        constexpr std::size_t limit = 20000;
        for (auto* module : design->modules()) {
            check_abort();
            const std::string name = module->name.str();
            objects->emplace("module", name, name);
            for (const auto* wire : module->wires()) {
                objects->emplace("wire", name, wire->name.str());
                if (objects->size() > limit) return false;
            }
            for (const auto* cell : module->cells()) {
                objects->emplace("cell", name, cell->name.str());
                if (objects->size() > limit) return false;
            }
            if (objects->size() > limit) return false;
        }
        return true;
    };
    auto run_pass = [&](Yosys::RTLIL::Design* design, std::vector<std::string> arguments) {
        check_abort();
        const auto started = std::chrono::steady_clock::now();
        PassExecution record;
        record.arguments = std::move(arguments);
        transformation_pass_index = static_cast<std::uint64_t>(result.pass_executions.size());
        std::set<ObjectKey> before;
        const bool before_complete = project.capture_pass_observations && inventory(design, &before);
        try {
            Yosys::Pass::call(design, record.arguments);
            record.status = "completed";
        } catch (...) {
            record.status = "failed";
            record.duration_ms = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started).count());
            result.pass_executions.push_back(std::move(record));
            throw;
        }
        record.duration_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count());
        if (before_complete) {
            std::set<ObjectKey> after;
            if (inventory(design, &after)) {
                std::vector<ObjectKey> appeared, disappeared;
                std::set_difference(after.begin(), after.end(), before.begin(), before.end(),
                                    std::back_inserter(appeared));
                std::set_difference(before.begin(), before.end(), after.begin(), after.end(),
                                    std::back_inserter(disappeared));
                for (const auto& [kind, module, name] : appeared)
                    record.appeared.push_back({kind, module, name});
                for (const auto& [kind, module, name] : disappeared)
                    record.disappeared.push_back({kind, module, name});
                record.observations_complete = true;
            }
        }
        result.pass_executions.push_back(std::move(record));
        check_abort();
    };
    {
        Yosys::RTLIL::Design design;
        std::unique_ptr<std::istringstream> input;
        bool frontend_complete = false;
        auto recover = [&] {
            if (!frontend_complete) {
                using namespace Yosys::VERILOG_FRONTEND;
                frontend_verilog_yylex_destroy();
                if (lexin != input.get()) delete lexin;
                lexin = nullptr;
                user_type_stack.clear();
                pkg_user_types.clear();
                ast_stack.clear();
                delete current_ast;
                current_ast = nullptr;
                current_ast_mod = nullptr;
            }
            Yosys::log_reset_stack();
        };
        try {
            check_abort();
            std::vector<std::string> args{"verilog"};
            if (project.systemverilog) args.push_back("-sv");
            for (const auto& dir : project.include_dirs) { args.push_back("-I"); args.push_back(dir); }
            for (const auto& define : project.defines) { args.push_back("-D"); args.push_back(define); }
            for (const auto& flag : project.read_flags) args.push_back(flag);
            for (const auto& source : project.sources) {
                check_abort();
                input = std::make_unique<std::istringstream>(ParserText(source.contents));
                frontend_complete = false;
                Yosys::Frontend::frontend_call(&design, input.get(), source.filename, args);
                frontend_complete = true;
                check_abort();
            }
            // The vendored Yosys source subset ships no `passes/cmds/chparam.cc`, so
            // the `chparam` command is unregistered, while the same `hierarchy`
            // implements the identical override as `-chparam <name> <value>`.
            // The frozen prologue only ever sets parameters on the top module, so
            // folding them into the frozen hierarchy invocation preserves both the
            // meaning and the pass ordering instead of adding an extra elaboration.
            std::vector<std::string> pending_params;
            for (const auto& parameter : project.params) {
                pending_params.push_back(parameter.first);
                pending_params.push_back(parameter.second);
            }
            bool params_applied = pending_params.empty();
            auto apply_params = [&](std::vector<std::string>& command) {
                if (params_applied) return;
                if (command.empty() || command.front() != "hierarchy") return;
                for (std::size_t index = 0; index + 1 < command.size(); ++index) {
                    if (command[index] != "-top" || command[index + 1] != project.top) continue;
                    for (std::size_t slot = 0; slot + 1 < pending_params.size(); slot += 2) {
                        command.push_back("-chparam");
                        command.push_back(pending_params[slot]);
                        command.push_back(pending_params[slot + 1]);
                    }
                    params_applied = true;
                    return;
                }
            };
            if (project.capture_astmap) {
                check_abort();
                auto ast_sources = project.sources;
                ast_sources.insert(ast_sources.end(), project.frozen_includes.begin(),
                                   project.frozen_includes.end());
                for (const auto& captured : result.included_sources) {
                    const auto found = std::find_if(ast_sources.begin(), ast_sources.end(),
                        [&](const SourceBuffer& item) {
                            return IncludeKey(item.filename) == IncludeKey(captured.filename);
                        });
                    if (found == ast_sources.end()) ast_sources.push_back(captured);
                }
                // Keep syntax for every source definition, including modules
                // below the selected top. Hierarchy elaboration is represented
                // separately by the frozen synthesis result.
                result.astmap_json = DumpProjectAstMap(design, ast_sources, {});
                if (result.astmap_json.empty()) {
                    diagnostics << "AST_IMPORT_ERROR: frontend produced no project AST map\n";
                    throw FrontendAbort{};
                }
            }
            std::string recursive_path;
            bool conditional_cycle = false;
            if (FindRecursiveHierarchy(design, project.top, &recursive_path, &conditional_cycle)) {
                diagnostics << (conditional_cycle ? "POSSIBLE_HIERARCHY_CYCLE: " :
                    "RECURSIVE_HIERARCHY: ") << recursive_path
                    << " (detected from parsed module-instance AST before hierarchy elaboration)\n";
                throw FrontendAbort{};
            }
            if (project.passes.empty()) {
                auto hierarchy = std::vector<std::string>{"hierarchy", "-check"};
                if (project.top.empty()) hierarchy.push_back("-auto-top");
                else { hierarchy.push_back("-top"); hierarchy.push_back(project.top); }
                apply_params(hierarchy);
                check_abort();
                run_pass(&design, hierarchy);
                check_abort();
                run_pass(&design, {"proc"});
                if (project.optimize) {
                    check_abort();
                    run_pass(&design, {"opt"});
                }
            } else {
                for (const auto& pass : project.passes) {
                    check_abort();
                    auto arguments = SplitPass(pass, project.top);
                    if (arguments.empty()) throw std::runtime_error("empty synthesis pass");
                    apply_params(arguments);
                    run_pass(&design, std::move(arguments));
                }
            }
            if (!params_applied) {
                // No frozen hierarchy pass named the top (unusual): apply the
                // parameters through the same override before the check below so
                // they are never silently dropped.
                auto hierarchy = std::vector<std::string>{"hierarchy", "-top", project.top};
                apply_params(hierarchy);
                check_abort();
                run_pass(&design, std::move(hierarchy));
            }
            check_abort();
            if (project.assert_check) run_pass(&design, {"check", "-assert"});
            else run_pass(&design, {"check"});
            check_abort();
            std::ostringstream output;
            Yosys::Backend::backend_call(&design, &output, "<memory>", "json");
            check_abort();
            result.netlist_json = output.str();
            result.ok = true;
        } catch (const Yosys::log_cmd_error_exception&) {
            recover();
        } catch (const FrontendAbort&) {
            recover();
        } catch (const std::exception& e) {
            diagnostics << "Engine exception: " << e.what() << '\n';
            recover();
        } catch (...) {
            diagnostics << "Unknown engine exception\n";
            recover();
        }
    }
    result.diagnostics = diagnostics.str();
    return result;
}
Result Generate(const std::string& source, const std::string& filename,
                const std::string& top, bool optimize) {
    ProjectConfig project;
    project.sources.push_back({filename, source});
    project.top = top;
    project.optimize = optimize;
    return GenerateProject(project);
}
}
