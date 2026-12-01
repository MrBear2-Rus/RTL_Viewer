#include "graph_edit/u7_multiconfig.h"

#include <algorithm>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json result = {{"schema", kMultiConfigSchema}, {"ok", false},
                   {"refusal", {{"code", code}, {"message", message}}}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) result[item.key()] = item.value();
    }
    return result;
}

// A directive at the start of a line (ignoring indentation).
std::size_t FindDirective(const std::string& text, const std::string& directive,
                          std::size_t from) {
    std::size_t at = from;
    while (true) {
        const std::size_t hit = text.find(directive, at);
        if (hit == std::string::npos) return std::string::npos;
        // Must be at the beginning of a line, possibly after whitespace.
        std::size_t back = hit;
        while (back > 0 && (text[back - 1] == ' ' || text[back - 1] == '\t')) --back;
        if (back == 0 || text[back - 1] == '\n') return hit;
        at = hit + directive.size();
    }
}

Json Region(const char* kind, std::size_t start, std::size_t end,
            const std::string& text, const std::string& note = "") {
    return {{"kind", kind},
            {"start", static_cast<int>(start)},
            {"end", static_cast<int>(end)},
            {"text", text.substr(start, end - start)},
            {"note", note}};
}

}  // namespace

Json ExtractProtectedRegions(const std::string& text) {
    Json regions = Json::array();
    std::vector<std::string> diagnostics;

    // `ifdef ... else ... endif`: the branch that is not selected is what must survive.
    std::size_t cursor = 0;
    while (true) {
        const std::size_t ifdef = FindDirective(text, "`ifdef", cursor);
        const std::size_t ifndef = FindDirective(text, "`ifndef", cursor);
        const std::size_t start_directive =
            ifdef == std::string::npos ? ifndef
            : ifndef == std::string::npos ? ifdef
                                          : std::min(ifdef, ifndef);
        if (start_directive == std::string::npos) break;
        const std::size_t endif = FindDirective(text, "`endif", start_directive);
        if (endif == std::string::npos) {
            diagnostics.push_back("an `ifdef without `endif at offset " +
                                  std::to_string(start_directive));
            regions.push_back(Region("ifdef", start_directive, text.size(), text,
                                     "unterminated"));
            break;
        }
        const std::size_t end_of_endif = text.find('\n', endif);
        const std::size_t stop =
            end_of_endif == std::string::npos ? text.size() : end_of_endif;
        regions.push_back(Region("ifdef", start_directive, stop, text,
                                 "both branches are kept: only one is compiled"));
        cursor = stop;
    }

    // `translate_off` ... `translate_on`: never compiled, always the user's.
    cursor = 0;
    while (true) {
        const std::size_t off = FindDirective(text, "`translate_off", cursor);
        if (off == std::string::npos) break;
        const std::size_t on = FindDirective(text, "`translate_on", off);
        const std::size_t end_of_on =
            on == std::string::npos ? text.size() : text.find('\n', on);
        const std::size_t stop =
            end_of_on == std::string::npos || on == std::string::npos ? text.size()
                                                                     : end_of_on;
        regions.push_back(Region("translate_off", off, stop, text,
                                 "outside the synthesis flow"));
        cursor = stop;
    }

    // `(* attributes *)`: they carry constraints, so they are not comment-like noise.
    cursor = 0;
    while (true) {
        const std::size_t open = text.find("(*", cursor);
        if (open == std::string::npos) break;
        const std::size_t close = text.find("*)", open + 2);
        if (close == std::string::npos) {
            diagnostics.push_back("an attribute without a closing `*)` at offset " +
                                  std::to_string(open));
            regions.push_back(Region("attribute", open, text.size(), text, "unterminated"));
            break;
        }
        regions.push_back(Region("attribute", open, close + 2, text,
                                 "constraints live here"));
        cursor = close + 2;
    }

    int ifdefs = 0;
    int translate = 0;
    int attributes = 0;
    for (const auto& region : regions) {
        const std::string kind = region.value("kind", "");
        if (kind == "ifdef") ++ifdefs;
        if (kind == "translate_off") ++translate;
        if (kind == "attribute") ++attributes;
    }
    Json diagnostic_list = Json::array();
    for (const auto& message : diagnostics) diagnostic_list.push_back(message);
    return {{"schema", kMultiConfigSchema},
            {"ok", true},
            {"regions", regions},
            {"diagnostics", diagnostic_list},
            {"counts", {{"regions", regions.size()},
                        {"ifdef", ifdefs},
                        {"translate_off", translate},
                        {"attribute", attributes}}}};
}

Json CheckProtectedPreserved(const std::string& before, const std::string& after) {
    const Json extracted = ExtractProtectedRegions(before);
    Json missing = Json::array();
    Json present = Json::array();
    for (const auto& region : extracted["regions"]) {
        const std::string text = region.value("text", "");
        if (text.empty()) continue;
        if (after.find(text) == std::string::npos) {
            missing.push_back({{"kind", region.value("kind", "")},
                               {"start", region.value("start", 0)},
                               {"text", text.substr(0, std::min<std::size_t>(80, text.size()))}});
        } else {
            present.push_back(region.value("kind", ""));
        }
    }
    const bool ok = missing.empty();
    return {{"schema", kMultiConfigSchema},
            {"ok", ok},
            {"preserved", ok},
            {"missing", missing},
            {"counts", {{"regions", extracted["regions"].size()},
                        {"preserved", present.size()},
                        {"missing", missing.size()}}},
            {"note", ok ? "every protected region survives byte-identically"
                        : "a protected region would be lost: another configuration would "
                          "stop compiling"}};
}

Json PlanMultiConfigChange(const std::string& text, const Json& request) {
    if (!request.is_object()) {
        return Refusal("multiconfig.bad_request", "the request must be an object");
    }
    Json configs = request.value("configs", Json::array());
    if (!configs.is_array() || configs.empty()) {
        return Refusal("multiconfig.no_configs",
                       "the change must name the configurations it was verified against; "
                       "'the one I am building' is not a configuration set");
    }
    const Json extracted = ExtractProtectedRegions(text);
    Json protected_spans = Json::array();
    for (const auto& region : extracted["regions"]) {
        protected_spans.push_back(region);
    }

    // Where the change sits, if the caller told us.
    std::size_t change_start = text.size();
    std::size_t change_end = text.size();
    const Json span = request.value("change_span", Json::array());
    if (span.is_array() && span.size() == 2 && span[0].is_number() &&
        span[1].is_number()) {
        change_start = static_cast<std::size_t>(span[0].get<int>());
        change_end = static_cast<std::size_t>(span[1].get<int>());
    }

    // A change inside a protected region means the user is editing a configuration that
    // is not the one being built: ask, and offer the narrower candidate.
    for (const auto& region : protected_spans) {
        const std::size_t start = static_cast<std::size_t>(region.value("start", 0));
        const std::size_t end = static_cast<std::size_t>(region.value("end", 0));
        if (change_end <= start || change_start >= end) continue;
        const std::string kind = region.value("kind", "");
        Json configs_list = Json::array();
        for (const auto& config : configs) configs_list.push_back(config);
        return {{"schema", kMultiConfigSchema},
                {"ok", false},
                {"decision", "needs_choice"},
                {"protected", {{"kind", kind},
                               {"start", static_cast<int>(start)},
                               {"end", static_cast<int>(end)}}},
                {"configs", configs_list},
                {"smaller_candidate",
                 {{"kind", "outside_protected_region"},
                  {"spans", Json::array({{{"start", 0}, {"end", start}}})},
                  {"note", "the same change can be made outside the protected region; that "
                           "candidate keeps every configuration compiling"}}},
                {"refusal", {{"code", "multiconfig.change_in_protected"},
                             {"message", "the change sits inside a " + kind +
                                             " region that this configuration does not "
                                             "compile; say which configuration it is for, or "
                                             "take the smaller candidate"}}}};
    }

    // A change that would delete protected text is refused outright: there is no choice to
    // offer, because the other configurations would simply stop existing.
    if (request.contains("candidate_text") && request["candidate_text"].is_string()) {
        const Json preserved =
            CheckProtectedPreserved(text, request["candidate_text"].get<std::string>());
        if (!preserved.value("preserved", false)) {
            Json lost = preserved["missing"];
            return {{"schema", kMultiConfigSchema},
                    {"ok", false},
                    {"decision", "refused"},
                    {"lost", lost},
                    {"configs", configs},
                    {"refusal", {{"code", "multiconfig.protected_lost"},
                                 {"message", std::to_string(lost.size()) +
                                                 " protected region(s) would disappear; "
                                                 "that deletes the other configurations "
                                                 "rather than editing this one"}}}};
        }
    }

    return {{"schema", kMultiConfigSchema},
            {"ok", true},
            {"decision", "safe"},
            {"configs", configs},
            {"protected_counts", extracted["counts"]},
            {"note", "the change is outside every protected region and every configuration "
                     "keeps compiling"}};
}

}  // namespace sigflow::graph_edit
