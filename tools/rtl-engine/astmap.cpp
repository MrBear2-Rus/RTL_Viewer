// AST 通道：把 Verilog frontend 的 AST 导出为带字节区间的 JSON（sigflow.astmap/1）。
//
// 为什么需要它：write_json 的 src 只到"cell=表达式 / 寄存器=整块 / 网线=标识符"，
// 拿不到左值、if 条件、位选边界；而"图上拖一根线 → 改源码"必须落到具体语句。
// AstModule::ast 在 ast.cc:1287 无条件保存 simplify 前的 AST，正好是我们要的粒度。
//
// 坐标系与 Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-sync 一致：**字节**偏移，半开区间 [start,end)。
// JSON 手写：Yosys 的 yosys_common.h 在 MinGW 下把 snprintf 宏成 _snprintf，
// 与 nlohmann 冲突；手写既避开宏，也不必给整棵 Yosys 加 include 目录。
#include "engine.h"
#include "log_scope.h"

#include "frontends/ast/ast.h"
#include "frontends/verilog/verilog_frontend.h"
#include "kernel/register.h"
#include "kernel/yosys.h"
#include "libs/sha1/sha1.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <map>

#include <algorithm>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace Yosys::VERILOG_FRONTEND {
extern std::vector<AST::AstNode*> ast_stack;
extern AST::AstNode* current_ast_mod;
}

namespace sigflow::rtl {
std::mutex& YosysMutex();
namespace {

using Yosys::AST::AstModule;

namespace {
bool SameFile(const std::string& a, const std::string& b) {
    auto norm = [](std::string s) {
        std::replace(s.begin(), s.end(), '\\', '/');
#ifdef _WIN32
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
#endif
        return s;
    };
    return norm(a) == norm(b);
}
} // namespace

using Yosys::AST::AstNode;
using Yosys::AST::AstNodeType;
using Yosys::AST::type2str;

constexpr int kMaxNodes = 20000;
constexpr int kMaxDepth = 64;

/// JSON 字符串必须合法 UTF-8：非法字节替换成 '?'，避免下游解析失败。
std::string SanitizeUtf8(const std::string& in, size_t limit = 240) {
    std::string out;
    out.reserve(std::min(in.size(), limit));
    size_t i = 0;
    while (i < in.size() && out.size() < limit) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        size_t len = 1;
        if (c < 0x80) len = 1;
        else if ((c >> 5) == 0x6) len = 2;
        else if ((c >> 4) == 0xE) len = 3;
        else if ((c >> 3) == 0x1E) len = 4;
        bool ok = len > 0 && i + len <= in.size();
        for (size_t k = 1; ok && k < len; ++k)
            ok = (static_cast<unsigned char>(in[i + k]) >> 6) == 0x2;
        if (!ok) {
            out.push_back('?');
            ++i;
            continue;
        }
        out.append(in, i, len);
        i += len;
    }
    return out;
}

std::string EscapeJson(const std::string& in) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out.push_back(hex[(c >> 4) & 0xF]);
                    out.push_back(hex[c & 0xF]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

bool ConstInt(const AstNode* node, int64_t* value) {
    if (node == nullptr || node->type != Yosys::AST::AST_CONSTANT || node->bits.empty())
        return false;
    uint64_t v = 0;
    for (size_t i = 0; i < node->bits.size() && i < 62; ++i) {
        if (node->bits[i] == Yosys::RTLIL::State::S1)
            v |= (1ull << i);
        else if (node->bits[i] != Yosys::RTLIL::State::S0)
            return false; // x/z：不是确定的位选
    }
    *value = static_cast<int64_t>(v);
    return true;
}

bool RangeOf(const AstNode* node, int* left, int* right) {
    if (node == nullptr) return false;
    if (node->range_valid) {
        *left = node->range_left;
        *right = node->range_right;
        return true;
    }
    for (const AstNode* child : node->children) {
        if (child == nullptr || child->type != Yosys::AST::AST_RANGE) continue;
        if (child->range_valid) {
            *left = child->range_left;
            *right = child->range_right;
            return true;
        }
        // simplify 前的 AST 里位选范围常是两个字面常量，range_valid 还没置位。
        if (child->children.size() >= 2) {
            int64_t l = 0, r = 0;
            if (ConstInt(child->children[0], &l) && ConstInt(child->children[1], &r)) {
                *left = static_cast<int>(l);
                *right = static_cast<int>(r);
                return true;
            }
        }
    }
    return false;
}

bool HasRangeSyntax(const AstNode* node) {
    if (node == nullptr) return false;
    return std::any_of(node->children.begin(), node->children.end(), [](const AstNode* child) {
        return child != nullptr && child->type == Yosys::AST::AST_RANGE;
    });
}

bool IsAssign(AstNodeType type) {
    return type == Yosys::AST::AST_ASSIGN || type == Yosys::AST::AST_ASSIGN_EQ ||
           type == Yosys::AST::AST_ASSIGN_LE;
}

/// AST 里的名字是 Yosys 转义形式（`\m`、`\y`）；对外给出可读名。
std::string UnescapeName(const std::string& name) {
    if (!name.empty() && name[0] == '\\') return name.substr(1);
    return name;
}

/// AST 里 `a[2:1]` 的标识符节点只覆盖 `a`，位选在子节点且没有位置。
/// 这里从标识符末尾向后吃选择器（可多层），让区间覆盖完整 rvalue。
size_t ExtendOverSelectors(const std::string& source, size_t end) {
    size_t i = end;
    while (true) {
        size_t j = i;
        while (j < source.size() && (source[j] == ' ' || source[j] == '\t')) ++j;
        if (j >= source.size() || source[j] != '[') break;
        int depth = 0;
        size_t k = j;
        bool closed = false;
        for (; k < source.size(); ++k) {
            const char c = source[k];
            if (c == '[') ++depth;
            else if (c == ']') {
                if (--depth == 0) { ++k; closed = true; break; }
            } else if (c == '\n') {
                break;
            }
        }
        if (!closed) break;
        i = k;
    }
    return i;
}

bool InferSelfWidth(const AstNode* node, const std::map<std::string, int>& wire_widths,
                    const std::map<std::string, bool>& wire_signed, int* width, bool* is_signed) {
    if (node == nullptr) return false;
    using namespace Yosys::AST;
    if (node->type == AST_IDENTIFIER) {
        auto w = wire_widths.find(UnescapeName(node->str));
        if (w == wire_widths.end()) return false;
        *width = w->second;
        auto s = wire_signed.find(UnescapeName(node->str));
        *is_signed = s != wire_signed.end() ? s->second : node->is_signed;
        return true;
    }
    if (node->type == AST_CONSTANT && !node->bits.empty()) {
        *width = static_cast<int>(node->bits.size());
        *is_signed = node->is_signed;
        return true;
    }
    if (node->type == AST_TO_BITS || node->type == AST_TO_SIGNED ||
        node->type == AST_TO_UNSIGNED) {
        if (node->children.empty()) return false;
        return InferSelfWidth(node->children.front(), wire_widths, wire_signed, width, is_signed);
    }
    const bool unary = node->type == AST_BIT_NOT ||
                       node->type == AST_REDUCE_AND || node->type == AST_REDUCE_OR ||
                       node->type == AST_REDUCE_XOR || node->type == AST_REDUCE_XNOR;
    const bool binary = node->type == AST_ADD || node->type == AST_SUB ||
                        node->type == AST_MUL || node->type == AST_DIV ||
                        node->type == AST_MOD || node->type == AST_BIT_AND ||
                        node->type == AST_BIT_OR || node->type == AST_BIT_XOR ||
                        node->type == AST_BIT_XNOR;
    if (!unary && !binary) return false;
    size_t need = binary ? 2 : 1;
    if (node->children.size() < need) return false;
    int result = 0;
    bool sign = true;
    for (size_t i = 0; i < need; ++i) {
        int child_width = 0;
        bool child_sign = false;
        if (!InferSelfWidth(node->children[i], wire_widths, wire_signed,
                            &child_width, &child_sign))
            return false;
        result = std::max(result, child_width);
        sign = sign && child_sign;
    }
    if (unary && (node->type == AST_REDUCE_AND || node->type == AST_REDUCE_OR ||
                  node->type == AST_REDUCE_XOR || node->type == AST_REDUCE_XNOR))
        result = 1;
    *width = result;
    *is_signed = sign;
    return true;
}

bool HasRangeChild(const AstNode* node) {
    for (const AstNode* child : node->children)
        if (child != nullptr && child->type == Yosys::AST::AST_RANGE) return true;
    return false;
}

} // namespace

AstMapResult DumpAstMap(const std::string& source, const std::string& filename,
                        const std::string& top) {
    std::lock_guard<std::mutex> lock(YosysMutex());

    AstMapResult result;
    std::ostringstream diagnostics;
    Yosys::yosys_setup();
    LogScope logScope(diagnostics);
    {
        Yosys::RTLIL::Design design;
        std::istringstream input(source);
        bool frontend_complete = false;
        auto recover = [&] {
            if (!frontend_complete) {
                using namespace Yosys::VERILOG_FRONTEND;
                frontend_verilog_yylex_destroy();
                if (lexin != &input) delete lexin;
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
            Yosys::Frontend::frontend_call(&design, &input, filename,
                                           std::vector<std::string>{"verilog"});
            frontend_complete = true;

            // 行首字节偏移：与 Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-sync 一样只按 '\n' 切行。
            std::vector<uint32_t> lines{0};
            for (size_t i = 0; i < source.size(); ++i)
                if (source[i] == '\n') lines.push_back(static_cast<uint32_t>(i + 1));
            auto offset_of = [&](unsigned line, unsigned col) -> int64_t {
                if (line < 1 || line > lines.size() || col < 1) return -1;
                return static_cast<int64_t>(lines[line - 1]) + static_cast<int64_t>(col - 1);
            };

            std::string nodes;
            int next_id = 0;
            bool truncated = false;
            bool first_node = true;
            int modules_seen = 0;
            int ast_modules = 0;
            std::map<std::string, int> wire_widths;
            std::map<std::string, bool> wire_signed;
            std::function<void(const AstNode*)> collect_wires = [&](const AstNode* n) {
                if (n == nullptr) return;
                if (n->type == Yosys::AST::AST_WIRE && !n->str.empty()) {
                    const std::string name = UnescapeName(n->str);
                    int l = 0, r = 0;
                    if (RangeOf(n, &l, &r)) wire_widths[name] = std::abs(l - r) + 1;
                    else if (!HasRangeSyntax(n)) wire_widths[name] = 1;
                    wire_signed[name] = n->is_signed;
                }
                for (const AstNode* child : n->children) collect_wires(child);
            };

            std::function<void(const AstNode*, int, int, const std::string&, int,
                               const std::vector<std::string>&, const std::string&)>
                walk = [&](const AstNode* node, int parent, int depth,
                           const std::string& module_name, int statement,
                           const std::vector<std::string>& flow,
                           const std::string& scope_path) {
                if (node == nullptr || truncated) return;
                if (next_id >= kMaxNodes || depth > kMaxDepth) {
                    truncated = true;
                    return;
                }
                const int id = next_id++;
                const std::string node_file =
                    node->filename.empty() ? filename : node->filename;
                const bool file_match = SameFile(node_file, filename);
                int64_t start = file_match
                    ? offset_of(node->location.first_line, node->location.first_column)
                    : -1;
                int64_t end = file_match
                    ? offset_of(node->location.last_line, node->location.last_column)
                    : -1;
                bool synthesized_span = false;
                if (start < 0 && file_match) {
                    int64_t lo = INT64_MAX, hi = -1;
                    for (const AstNode* child : node->children) {
                        if (child == nullptr || child->location.first_line <= 0) continue;
                        const int64_t cs = offset_of(child->location.first_line,
                                                     child->location.first_column);
                        const int64_t ce = offset_of(child->location.last_line,
                                                     child->location.last_column);
                        if (cs >= 0) lo = std::min(lo, cs);
                        if (ce >= 0) hi = std::max(hi, ce);
                    }
                    if (hi >= lo) {
                        synthesized_span = true;
                        start = lo;
                        end = hi;
                        if (node->type == Yosys::AST::AST_CONCAT) {
                            auto space = [](char c) {
                                return c == ' ' || c == '\t' || c == '\r' || c == '\n';
                            };
                            while (start > 0 && space(source[static_cast<size_t>(start - 1)]))
                                --start;
                            if (start > 0 && source[static_cast<size_t>(start - 1)] == '{')
                                --start;
                            while (end < static_cast<int64_t>(source.size()) &&
                                   space(source[static_cast<size_t>(end)]))
                                ++end;
                            if (end < static_cast<int64_t>(source.size()) &&
                                source[static_cast<size_t>(end)] == '}')
                                ++end;
                        }
                    }
                }
                if (end > 0 && file_match && node->type == Yosys::AST::AST_IDENTIFIER &&
                    HasRangeChild(node)) {
                    end = static_cast<int64_t>(
                        ExtendOverSelectors(source, static_cast<size_t>(end)));
                }
                const int this_statement = IsAssign(node->type) ? id : statement;

                std::string item = "{";
                item += "\"id\": " + std::to_string(id);
                item += ", \"site_id\": \"" + EscapeJson(module_name) + "#" +
                        std::to_string(id) + "\"";
                item += ", \"parent\": " + std::to_string(parent);
                item += ", \"kind\": \"" + EscapeJson(type2str(node->type)) + "\"";
                item += ", \"module\": \"" +
                        EscapeJson(SanitizeUtf8(module_name, 200)) + "\"";
                item += ", \"scope\": \"" +
                        EscapeJson(SanitizeUtf8(scope_path, 300)) + "\"";
                item += ", \"file\": \"" +
                        EscapeJson(SanitizeUtf8(node_file, 1024)) + "\"";
                item += ", \"file_matches_source\": ";
                item += file_match ? "true" : "false";
                item += ", \"span_status\": \"";
                item += !file_match ? "external_file" : (start >= 0 ? "byte" : "no_span");
                item += "\"";
                if (synthesized_span) item += ", \"synthetic_span\": true";
                if (this_statement >= 0)
                    item += ", \"statement\": " + std::to_string(this_statement);
                if (!flow.empty()) {
                    item += ", \"flow\": [";
                    for (size_t i = 0; i < flow.size(); ++i) {
                        if (i > 0) item += ", ";
                        item += "\"" + EscapeJson(flow[i]) + "\"";
                    }
                    item += "]";
                }
                if (node->type == Yosys::AST::AST_ALWAYS) {
                    for (const AstNode* child : node->children) {
                        if (child == nullptr) continue;
                        const bool posedge = child->type == Yosys::AST::AST_POSEDGE;
                        const bool negedge = child->type == Yosys::AST::AST_NEGEDGE;
                        if (!posedge && !negedge) continue;
                        item += ", \"edge\": \"" +
                                std::string(posedge ? "posedge" : "negedge") + "\"";
                        if (!child->children.empty() && child->children[0] != nullptr) {
                            item += ", \"clock\": \"" +
                                    EscapeJson(SanitizeUtf8(
                                        UnescapeName(child->children[0]->str), 120)) + "\"";
                        }
                        break;
                    }
                }
                if (!node->str.empty())
                    item += ", \"name\": \"" +
                            EscapeJson(SanitizeUtf8(UnescapeName(node->str), 120)) + "\"";
                if (start >= 0) item += ", \"start\": " + std::to_string(start);
                if (end >= 0) item += ", \"end\": " + std::to_string(end);
                item += ", \"line\": " + std::to_string(node->location.first_line);
                item += ", \"column\": " + std::to_string(node->location.first_column);
                item += ", \"end_line\": " + std::to_string(node->location.last_line);
                item += ", \"end_column\": " + std::to_string(node->location.last_column);
                if (start >= 0 && end > start) {
                    const size_t len = static_cast<size_t>(end - start);
                    item += ", \"text\": \"" +
                            EscapeJson(SanitizeUtf8(
                                source.substr(static_cast<size_t>(start), len))) +
                            "\"";
                }
                int left = 0, right = 0;
                int width = 0;
                bool have_width = false;
                if (RangeOf(node, &left, &right)) {
                    width = std::abs(left - right) + 1;
                    have_width = true;
                    item += ", \"range\": [" + std::to_string(left) + ", " +
                            std::to_string(right) + "]";
                } else if (node->type == Yosys::AST::AST_CONSTANT && !node->bits.empty()) {
                    width = static_cast<int>(node->bits.size());
                    have_width = true;
                } else if (node->type == Yosys::AST::AST_IDENTIFIER) {
                    auto it = wire_widths.find(UnescapeName(node->str));
                    if (it != wire_widths.end()) {
                        width = it->second;
                        have_width = true;
                    }
                }
                if (have_width)
                    item += ", \"width\": " + std::to_string(width);
                else {
                    int hint_width = 0;
                    bool hint_signed = false;
                    if (InferSelfWidth(node, wire_widths, wire_signed,
                                       &hint_width, &hint_signed)) {
                        item += ", \"width_hint\": " + std::to_string(hint_width);
                        item += ", \"signed_hint\": ";
                        item += hint_signed ? "true" : "false";
                        item += ", \"hint_kind\": \"self-determined\"";
                    }
                }
                bool node_signed = node->is_signed;
                if (node->type == Yosys::AST::AST_IDENTIFIER) {
                    auto it = wire_signed.find(UnescapeName(node->str));
                    if (it != wire_signed.end()) node_signed = it->second;
                }
                item += ", \"signed\": ";
                item += node_signed ? "true" : "false";
                if (node->type == Yosys::AST::AST_WIRE) {
                    const char* direction = node->is_input ? "input" :
                        (node->is_output ? "output" :
                         (node->port_id >= 0 ? "inout" : "internal"));
                    item += ", \"direction\": \"";
                    item += direction;
                    item += "\"";
                    item += ", \"port_id\": " + std::to_string(node->port_id);
                    item += ", \"range_swapped\": ";
                    item += node->range_swapped ? "true" : "false";
                }
                if (IsAssign(node->type) && !node->children.empty()) {
                    const AstNode* lvalue = node->children.front();
                    if (lvalue != nullptr && lvalue->type == Yosys::AST::AST_IDENTIFIER) {
                        item += ", \"lvalue\": \"" +
                                EscapeJson(SanitizeUtf8(UnescapeName(lvalue->str), 120)) + "\"";
                        int l = 0, r = 0;
                        if (RangeOf(lvalue, &l, &r))
                            item += ", \"lvalue_range\": [" + std::to_string(l) + ", " +
                                    std::to_string(r) + "]";
                    }
                    if (node->children.size() >= 2 && node->children[1] != nullptr) {
                        item += ", \"rvalue_kind\": \"" +
                                EscapeJson(type2str(node->children[1]->type)) + "\"";
                        int lhs_width = 0, rhs_width = 0;
                        bool rhs_signed = false;
                        auto lhs_it = lvalue != nullptr && lvalue->type == Yosys::AST::AST_IDENTIFIER
                                          ? wire_widths.find(UnescapeName(lvalue->str))
                                          : wire_widths.end();
                        if (lhs_it != wire_widths.end())
                            lhs_width = lhs_it->second;
                        if (InferSelfWidth(node->children[1], wire_widths, wire_signed,
                                           &rhs_width, &rhs_signed) &&
                            lhs_width > 0 && rhs_width > 0) {
                            item += ", \"context_width\": " + std::to_string(lhs_width);
                            item += ", \"context_hint\": \"";
                            item += rhs_width > lhs_width ? "truncate" :
                                    (rhs_width < lhs_width ? "zero_extend" : "none");
                            item += "\"";
                        }
                    }
                }
                item += "}";
                if (!first_node) nodes += ",\n";
                first_node = false;
                nodes += "  " + item;

                std::vector<std::string> child_flow = flow;
                if (node->type == Yosys::AST::AST_ALWAYS ||
                    node->type == Yosys::AST::AST_CASE)
                    child_flow.push_back(type2str(node->type));
                std::string child_scope = scope_path;
                if (node->type == Yosys::AST::AST_GENFOR ||
                    node->type == Yosys::AST::AST_GENIF)
                    child_scope += "/" + type2str(node->type) + "#" + std::to_string(id);
                for (const AstNode* child : node->children)
                    walk(child, id, depth + 1, module_name, this_statement, child_flow,
                         child_scope);
            };

            for (Yosys::RTLIL::Module* module : design.modules()) {
                ++modules_seen;
                auto* ast_module = dynamic_cast<AstModule*>(module);
                if (ast_module != nullptr && ast_module->ast != nullptr) ++ast_modules;
                if (ast_module == nullptr || ast_module->ast == nullptr) continue;
                if (!top.empty() &&
                    Yosys::RTLIL::unescape_id(module->name) != top) continue;
                const std::string module_name =
                    Yosys::RTLIL::unescape_id(module->name);
                wire_widths.clear();
                wire_signed.clear();
                collect_wires(ast_module->ast);
                walk(ast_module->ast, -1, 0, module_name, -1, {},
                     module_name);
            }

            std::string out;
            out += "{\n \"schema\": \"sigflow.astmap/1\",\n";
            out += " \"file\": \"" + EscapeJson(SanitizeUtf8(filename, 1024)) + "\",\n";
            out += " \"source_sha1\": \"" + sha1(source) + "\",\n";
            out += " \"top\": \"" + EscapeJson(SanitizeUtf8(top, 256)) + "\",\n";
            out += " \"truncated\": ";
            out += truncated ? "true" : "false";
            out += ",\n \"node_count\": " + std::to_string(next_id) + ",\n";
            out += " \"modules_seen\": " + std::to_string(modules_seen) + ",\n";
            out += " \"ast_modules\": " + std::to_string(ast_modules) + ",\n";
            out += " \"nodes\": [\n" + nodes + "\n ]\n}\n";
            result.astmap_json = std::move(out);
            result.ok = true;
        } catch (const Yosys::log_cmd_error_exception&) {
            recover();
        } catch (const std::exception& e) {
            diagnostics << "AST map exception: " << e.what() << '\n';
            recover();
        } catch (...) {
            diagnostics << "Unknown AST map exception\n";
            recover();
        }
    }
    result.diagnostics = diagnostics.str();
    return result;
}

std::string DumpProjectAstMap(Yosys::RTLIL::Design& design,
                              const std::vector<SourceBuffer>& source_buffers,
                              const std::string& top) {
    struct SourceInfo {
        const SourceBuffer* buffer = nullptr;
        std::vector<size_t> line_starts{0};
    };
    auto key_of = [](std::string path) {
        std::replace(path.begin(), path.end(), '\\', '/');
        std::error_code ec;
        auto absolute = std::filesystem::absolute(std::filesystem::path(path), ec);
        if (!ec) path = absolute.lexically_normal().generic_string();
#ifdef _WIN32
        std::transform(path.begin(), path.end(), path.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
#endif
        return path;
    };
    std::map<std::string, SourceInfo> files;
    for (const auto& buffer : source_buffers) {
        if (buffer.filename.empty()) continue;
        SourceInfo info;
        info.buffer = &buffer;
        for (size_t i = 0; i < buffer.contents.size(); ++i)
            if (buffer.contents[i] == '\n') info.line_starts.push_back(i + 1);
        files.emplace(key_of(buffer.filename), std::move(info));
    }
    auto offset_of = [](const SourceInfo& info, unsigned line, unsigned column) -> int64_t {
        if (info.buffer == nullptr || line == 0 || line > info.line_starts.size() || column == 0)
            return -1;
        const auto& text = info.buffer->contents;
        const bool utf8_bom = text.size() >= 3 &&
            static_cast<unsigned char>(text[0]) == 0xef &&
            static_cast<unsigned char>(text[1]) == 0xbb &&
            static_cast<unsigned char>(text[2]) == 0xbf;
        const int64_t offset = static_cast<int64_t>(info.line_starts[line - 1]) +
                               static_cast<int64_t>(column - 1) +
                               ((line == 1 && utf8_bom) ? 3 : 0);
        return offset >= 0 && static_cast<uint64_t>(offset) <= text.size() ? offset : -1;
    };
    constexpr int kMaxNodes = 100000;
    constexpr int kMaxDepth = 128;
    int next_id = 0;
    int modules_seen = 0;
    bool truncated = false;
    bool first = true;
    std::ostringstream nodes;
    using Yosys::AST::AstModule;
    using Yosys::AST::AstNode;
    using Yosys::AST::AstNodeType;
    for (Yosys::RTLIL::Module* module : design.modules()) {
        ++modules_seen;
        auto* ast_module = dynamic_cast<AstModule*>(module);
        if (ast_module == nullptr || ast_module->ast == nullptr) continue;
        const std::string module_name = Yosys::RTLIL::unescape_id(module->name);
        if (!top.empty() && module_name != top) continue;
        std::map<std::string, int> wire_widths;
        std::map<std::string, bool> wire_signed;
        std::function<void(const AstNode*)> collect_wires = [&](const AstNode* node) {
            if (node == nullptr) return;
            if (node->type == Yosys::AST::AST_WIRE && !node->str.empty()) {
                const auto name = UnescapeName(node->str);
                int left = 0, right = 0;
                if (RangeOf(node, &left, &right)) wire_widths[name] = std::abs(left - right) + 1;
                else if (!HasRangeSyntax(node)) wire_widths[name] = 1;
                wire_signed[name] = node->is_signed;
            }
            for (const auto* child : node->children) collect_wires(child);
        };
        collect_wires(ast_module->ast);
        std::function<void(const AstNode*, int, int, int, const std::vector<std::string>&,
                           const std::string&)> walk;
        walk = [&](const AstNode* node, int parent, int depth, int statement,
                   const std::vector<std::string>& flow, const std::string& scope) {
            if (node == nullptr || truncated) return;
            if (next_id >= kMaxNodes || depth > kMaxDepth) {
                truncated = true;
                return;
            }
            const int id = next_id++;
            std::string node_file = node->filename;
            if (node_file.empty() && !source_buffers.empty())
                node_file = source_buffers.front().filename;
            const auto source_it = files.find(key_of(node_file));
            const SourceInfo* source_info = source_it == files.end() ? nullptr : &source_it->second;
            const std::string logical_file = source_info && source_info->buffer &&
                !source_info->buffer->logical_path.empty()
                    ? source_info->buffer->logical_path : node_file;
            int64_t start = source_info ? offset_of(*source_info, node->location.first_line,
                                                    node->location.first_column) : -1;
            int64_t end = source_info ? offset_of(*source_info, node->location.last_line,
                                                  node->location.last_column) : -1;
            if (end >= 0 && start >= 0 && end < start) end = start;
            const int this_statement = IsAssign(node->type) ? id : statement;
            if (!first) nodes << ",\n";
            first = false;
            nodes << "  {\"id\":" << id
                  << ",\"site_id\":\"" << EscapeJson(module_name + "#" + std::to_string(id))
                  << "\",\"parent\":" << parent
                  << ",\"kind\":\"" << EscapeJson(type2str(node->type))
                  << "\",\"module\":\"" << EscapeJson(SanitizeUtf8(module_name, 200))
                  << "\",\"scope\":\"" << EscapeJson(SanitizeUtf8(scope, 300))
                  << "\",\"file\":\"" << EscapeJson(SanitizeUtf8(logical_file, 1024))
                  << "\",\"span_status\":\"" << (start >= 0 ? "byte" : "no_span")
                  << "\",\"origin_kind\":\""
                  << (source_info && source_info->buffer && source_info->buffer->role == "include"
                          ? "include" : (source_info ? "spelling" : "unknown"))
                  << "\",\"line\":" << node->location.first_line
                  << ",\"column\":" << node->location.first_column
                  << ",\"end_line\":" << node->location.last_line
                  << ",\"end_column\":" << node->location.last_column;
            if (this_statement >= 0) nodes << ",\"statement\":" << this_statement;
            if (!node->str.empty())
                nodes << ",\"name\":\"" << EscapeJson(SanitizeUtf8(UnescapeName(node->str), 240)) << '"';
            if (start >= 0) nodes << ",\"start\":" << start;
            if (end >= 0) nodes << ",\"end\":" << end;
            if (start >= 0 && end > start && source_info && source_info->buffer) {
                const auto& text = source_info->buffer->contents;
                const auto size = static_cast<size_t>(end - start);
                nodes << ",\"text\":\"" << EscapeJson(SanitizeUtf8(
                    text.substr(static_cast<size_t>(start), size), 4096)) << '"';
            }
            int left = 0, right = 0;
            if (RangeOf(node, &left, &right)) {
                nodes << ",\"range\":[" << left << ',' << right << ']'
                      << ",\"width\":" << (std::abs(left - right) + 1);
            } else if (node->type == Yosys::AST::AST_CONSTANT && !node->bits.empty()) {
                nodes << ",\"width\":" << node->bits.size();
            } else if (node->type == Yosys::AST::AST_IDENTIFIER) {
                const auto width = wire_widths.find(UnescapeName(node->str));
                if (width != wire_widths.end()) nodes << ",\"width\":" << width->second;
            }
            bool signed_value = node->is_signed;
            if (node->type == Yosys::AST::AST_IDENTIFIER) {
                const auto sign = wire_signed.find(UnescapeName(node->str));
                if (sign != wire_signed.end()) signed_value = sign->second;
            }
            nodes << ",\"signed\":" << (signed_value ? "true" : "false");
            if (node->type == Yosys::AST::AST_WIRE) {
                const char* direction = node->is_input ? "input" :
                    (node->is_output ? "output" : (node->port_id >= 0 ? "inout" : "internal"));
                nodes << ",\"direction\":\"" << direction << "\",\"port_id\":"
                      << node->port_id << ",\"range_swapped\":"
                      << (node->range_swapped ? "true" : "false");
                if (HasRangeSyntax(node) && !RangeOf(node, &left, &right))
                    nodes << ",\"range_status\":\"parameterized_unresolved\"";
            }
            if (node->type == Yosys::AST::AST_ALWAYS) {
                for (const AstNode* child : node->children) {
                    if (child == nullptr || (child->type != Yosys::AST::AST_POSEDGE &&
                                             child->type != Yosys::AST::AST_NEGEDGE)) continue;
                    nodes << ",\"edge\":\""
                          << (child->type == Yosys::AST::AST_POSEDGE ? "posedge" : "negedge") << '"';
                    if (!child->children.empty() && child->children.front())
                        nodes << ",\"clock\":\"" << EscapeJson(SanitizeUtf8(
                            UnescapeName(child->children.front()->str), 240)) << '"';
                    break;
                }
            }
            if (!flow.empty()) {
                nodes << ",\"flow\":[";
                for (size_t i = 0; i < flow.size(); ++i) {
                    if (i) nodes << ',';
                    nodes << '"' << EscapeJson(flow[i]) << '"';
                }
                nodes << ']';
            }
            nodes << '}';
            auto child_flow = flow;
            if (node->type == Yosys::AST::AST_ALWAYS || node->type == Yosys::AST::AST_CASE)
                child_flow.push_back(type2str(node->type));
            std::string child_scope = scope;
            if (node->type == Yosys::AST::AST_GENFOR || node->type == Yosys::AST::AST_GENIF)
                child_scope += "/" + type2str(node->type) + "#" + std::to_string(id);
            for (const auto* child : node->children)
                walk(child, id, depth + 1, this_statement, child_flow, child_scope);
        };
        walk(ast_module->ast, -1, 0, -1, {}, module_name);
    }
    std::ostringstream out;
    out << "{\"schema\":\"sigflow.astmap-project/1\",\"top\":\""
        << EscapeJson(SanitizeUtf8(top, 256)) << "\",\"truncated\":"
        << (truncated ? "true" : "false") << ",\"modules_seen\":" << modules_seen
        << ",\"node_count\":" << next_id << ",\"nodes\":[\n" << nodes.str() << "\n]}";
    return out.str();
}

} // namespace sigflow::rtl
