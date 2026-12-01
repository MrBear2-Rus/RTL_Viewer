#include "graph_edit/u2_provenance.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

struct Declared {
    const char* family;
    const char* support;
    const char* event;
    const char* note;
};

// Exactly the families the replay/instrumentation implements.  A family that is not
// listed here is reported as unknown: the product never claims it.
const Declared kInstrumented[] = {
    {"read_verilog", "instrumented", "lowered",
     "Verilog AST -> RTLIL cells and nets"},
    {"hierarchy", "instrumented", "lowered",
     "module instantiation elaboration, hierarchy preserved"},
    {"proc", "instrumented", "lowered", "always/initial processes -> $dff/$mux cells"},
    {"opt", "instrumented", "merged",
     "opt family: opt_merge may merge equal cells, opt_clean drops unused ones"},
    {"opt_merge", "instrumented", "merged", "equal cells merged into one"},
    {"opt_clean", "instrumented", "eliminate", "unused cells/wires removed"},
};

const Declared kUnsupported[] = {
    {"flatten", "unsupported", "unknown",
     "flatten destroys the instance hierarchy the single graph needs"},
    {"techmap", "unsupported", "unknown",
     "technology mapping is outside the declared edit range"},
};

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

double Ratio(long long part, long long whole) {
    if (whole <= 0) return 0.0;
    return static_cast<double>(part) / static_cast<double>(whole);
}

}  // namespace

std::string PassFamily(const std::string& command) {
    size_t index = 0;
    while (index < command.size() &&
           !(std::isalpha(static_cast<unsigned char>(command[index])) ||
             command[index] == '_')) {
        ++index;
    }
    const size_t start = index;
    while (index < command.size() &&
           (std::isalnum(static_cast<unsigned char>(command[index])) ||
            command[index] == '_')) {
        ++index;
    }
    return command.substr(start, index - start);
}

PassSupport ClassifyPass(const std::string& command) {
    const std::string family = PassFamily(command);
    for (const auto& declared : kInstrumented) {
        if (family == declared.family) {
            return {family, declared.support, declared.event, declared.note};
        }
    }
    for (const auto& declared : kUnsupported) {
        if (family == declared.family) {
            return {family, declared.support, declared.event, declared.note};
        }
    }
    std::string known;
    for (const auto& declared : kInstrumented) {
        if (!known.empty()) known += ", ";
        known += declared.family;
    }
    return {family, "unknown", "unknown",
            "pass family '" + family + "' is not in the instrumented set (" + known +
                "); its cell transformations are reported as unknown, never guessed"};
}

Json InstrumentedPassFamilies() {
    Json families = Json::array();
    for (const auto& declared : kInstrumented) families.push_back(declared.family);
    return families;
}

Json ProvenanceMetrics(const Json& objects) {
    std::map<std::string, int> kinds;
    std::map<std::string, int> grades;
    long long total = 0;
    long long spanned = 0;
    long long single = 0;
    long long multi = 0;
    long long declarations = 0;
    long long declared_exact = 0;
    for (const auto& item : objects) {
        if (!item.is_object()) continue;
        ++total;
        kinds[item.value("kind", "unknown")] += 1;
        grades[item.value("grade", "unknown")] += 1;
        const int spans = item.value("span_count", 0);
        if (spans > 0) ++spanned;
        if (spans == 1) ++single;
        if (spans > 1) ++multi;
        if (item.value("kind", "") == "def" || item.value("kind", "") == "port") {
            ++declarations;
            if (item.value("grade", "") == "declared") ++declared_exact;
        }
    }
    Json kind_json = Json::object();
    for (const auto& entry : kinds) kind_json[entry.first] = entry.second;
    Json grade_json = Json::object();
    for (const auto& entry : grades) grade_json[entry.first] = entry.second;
    return {{"objects", kind_json},
            {"object_grades", grade_json},
            {"cells", {{"total", total},
                       {"with_span", spanned},
                       {"single_site", single},
                       {"multi_site", multi},
                       {"unlocated", total - spanned},
                       {"span_coverage", Ratio(spanned, total)},
                       {"single_site_ratio", Ratio(single, total)}}},
            {"declarations", {{"total", declarations},
                              {"declared", declared_exact},
                              {"declared_ratio", Ratio(declared_exact, declarations)}}},
            {"precision_kind", "single-site ratio over the recorded objects (proxy; "
                               "one span can still be a location, see object_grades)"},
            {"coverage_kind", "span coverage over the recorded objects of this "
                              "document only; no claim about other designs"}};
}

}  // namespace sigflow::graph_edit
