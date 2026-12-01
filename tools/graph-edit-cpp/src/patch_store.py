import sys
path = "u2_store.cpp"
s = open(path, encoding="utf-8").read()
assert "MEASUREMENT ONLY" not in s
helper = '''
// MEASUREMENT ONLY (SIGFLOW_STAGE_TRACE=1), removed after the numbers are taken.
void TraceStage(const char* name) {
    static const bool enabled = std::getenv("SIGFLOW_STAGE_TRACE") != nullptr;
    if (!enabled) return;
    static auto mark = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    std::fprintf(stderr, "[stage]     %-22s %9.2f ms\\n", name,
                 std::chrono::duration<double, std::milli>(now - mark).count());
    mark = now;
}
'''
header = "namespace sigflow::graph_edit::u2 {\nnamespace {\n"
assert s.count(header) == 1
s = s.replace(header, header + helper, 1)
s = s.replace('#include <algorithm>\n', '#include <algorithm>\n#include <chrono>\n#include <cstdio>\n#include <cstdlib>\n', 1)

a1 = '''    std::string bundle_error;
    if (!ValidateBundle(bundle, &bundle_error)) {
        return Fail(error, "refusing to store an invalid bundle: " + bundle_error);
    }

    IrRevision revision;'''
assert s.count(a1) == 1
s = s.replace(a1, '''    std::string bundle_error;
    if (!ValidateBundle(bundle, &bundle_error)) {
        return Fail(error, "refusing to store an invalid bundle: " + bundle_error);
    }
    TraceStage("commit_validate");

    IrRevision revision;''', 1)

a2 = '''    revision.layer_digests = LayerDigestsOf(bundle);
    revision.op = op;'''
assert s.count(a2) == 1
s = s.replace(a2, '''    revision.layer_digests = LayerDigestsOf(bundle);
    TraceStage("commit_digests");
    revision.op = op;''', 1)

a3 = '''    revision.bundle = std::move(serialized_bundle);
    revision.revision_id = ComputeRevisionId(revision);
'''
assert s.count(a3) == 1
s = s.replace(a3, a3 + '    TraceStage("commit_serialize");\n', 1)

a4 = '''    if (!ValidateRevision(revision, &revision_error)) {
        return Fail(error, "refusing to store an invalid revision: " + revision_error);
    }
'''
assert s.count(a4) == 1
s = s.replace(a4, a4 + '    TraceStage("commit_validate_revision");\n', 1)

a5 = '''    if (!sink_->Put(revision.revision_id, RevisionToJson(revision), error)) return false;
'''
assert s.count(a5) == 1
s = s.replace(a5, a5 + '    TraceStage("commit_put");\n', 1)

open(path, "w", encoding="utf-8").write(s)
print("store patched")
