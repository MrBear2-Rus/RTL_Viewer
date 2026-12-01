import sys
path = "u2_session.cpp"
s = open(path, encoding="utf-8").read()
assert "MEASUREMENT ONLY" not in s
helper = '''
// MEASUREMENT ONLY (SIGFLOW_STAGE_TRACE=1), removed after the numbers are taken.
void TraceStage(const char* name) {
    static const bool enabled = std::getenv("SIGFLOW_STAGE_TRACE") != nullptr;
    if (!enabled) return;
    static auto mark = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    std::fprintf(stderr, "[stage]   %-24s %9.2f ms\\n", name,
                 std::chrono::duration<double, std::milli>(now - mark).count());
    mark = now;
}
'''
anchor = "namespace sigflow::graph_edit::u2 {\nnamespace {\n"
assert s.count(anchor) == 1
s = s.replace(anchor, anchor + helper, 1)
s = s.replace('#include <algorithm>\n', '#include <algorithm>\n#include <chrono>\n#include <cstdio>\n#include <cstdlib>\n', 1)

a1 = '''    if (!BuildSessionBundle(input, &bundle, &bundle_error)) {
        return Fail(error, "cannot build the layered IR: " + bundle_error);
    }
'''
assert s.count(a1) == 1
s = s.replace(a1, a1 + '    TraceStage("build_bundle");\n', 1)

a2 = '''    if (!store.Commit(bundle, parent_revision_id, op, &revision_id, error, input.migration)) {
        return false;
    }
'''
assert s.count(a2) == 1
s = s.replace(a2, a2 + '    TraceStage("store_commit");\n', 1)

a3 = '''    if (!store.Load(revision_id, nullptr, &revision, error)) return false;
'''
assert s.count(a3) == 1
s = s.replace(a3, a3 + '    TraceStage("store_load");\n', 1)

open(path, "w", encoding="utf-8").write(s)
print("session patched")
