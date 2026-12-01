// M1 runtime acceptance: versioned DTO/JSON codec round trip and rejection.
//
// The codec is the engine's public boundary: the GUI and the debug/script
// driver decode these documents, so a silently accepted older schema or a
// dropped field is a compatibility defect, not a formatting detail.
//
// Run: build-local/graph-edit-codec-test.exe   (exit code 0 == all checks pass)

#include <iostream>
#include <string>
#include <vector>

#include "graph_edit/engine.h"
#include "graph_edit/identity.h"

namespace {

using Json = nlohmann::json;
using namespace sigflow::graph_edit;

int failures = 0;

void Check(bool condition, const std::string& name) {
    if (condition) {
        std::cout << "PASS " << name << "\n";
        return;
    }
    ++failures;
    std::cout << "FAIL " << name << "\n";
}

template <typename Type>
void CheckRoundTrip(const Type& value, const std::string& name) {
    Json encoded = value;
    Type decoded{};
    bool threw = false;
    try {
        decoded = encoded.get<Type>();
    } catch (const std::exception& exception) {
        threw = true;
        std::cout << "  exception: " << exception.what() << "\n";
    }
    Check(!threw && Json(decoded) == encoded, name + ": round trip is lossless");
}

template <typename Type>
void CheckRejected(const Json& document, const std::string& name) {
    bool threw = false;
    try {
        (void)document.get<Type>();
    } catch (const std::exception&) {
        threw = true;
    }
    Check(threw, name);
}

}  // namespace

int main() {
    ObjectRef object_ref;
    object_ref.snapshot_id = "snapshot-a";
    object_ref.config_digest = "config-a";
    object_ref.kind = "use_site";
    object_ref.stable_id = "site-a";
    object_ref.definition_id = "module-a";
    object_ref.instance_path = {"top", "u0"};
    object_ref.specialization_absent_reason = "not parameterized";
    object_ref.bit_range = Json::array({7, 4});
    object_ref.revision = 4;
    object_ref.expected_old_value_digest = "old-a";
    CheckRoundTrip(object_ref, "ObjectRef");
    std::string ref_error;
    Check(MatchesObjectRefContext(object_ref, "snapshot-a", "config-a", 4, "old-a", &ref_error),
          "ObjectRef accepts matching context");
    Check(!MatchesObjectRefContext(object_ref, "snapshot-b", "config-a", 4, "old-a", &ref_error) &&
          !MatchesObjectRefContext(object_ref, "snapshot-a", "config-b", 4, "old-a", &ref_error) &&
          !MatchesObjectRefContext(object_ref, "snapshot-a", "config-a", 5, "old-a", &ref_error) &&
          !MatchesObjectRefContext(object_ref, "snapshot-a", "config-a", 4, "old-b", &ref_error),
          "ObjectRef rejects stale snapshot, config, revision and old value");
    Json bad_ref = object_ref;
    bad_ref["schema"] = "sigflow.object-ref/2";
    CheckRejected<ObjectRef>(bad_ref, "ObjectRef rejects unknown schema");
    bad_ref = object_ref;
    bad_ref["bit_range"] = Json::array({7});
    CheckRejected<ObjectRef>(bad_ref, "ObjectRef rejects malformed bit range");
    bad_ref = object_ref;
    bad_ref["specialization_absent_reason"] = "";
    CheckRejected<ObjectRef>(bad_ref, "ObjectRef requires specialization or reason");
    Check(ScopedObjectId("instance", {"a|b", "c"}) !=
              ScopedObjectId("instance", {"a", "b|c"}),
          "scoped identity distinguishes separators in HDL identifiers");
    Check(ScopedObjectId("instance", {"top", "u"}) ==
              ScopedObjectId("instance", {"top", "u"}) &&
              ScopedObjectId("definition", {"top", "u"}) !=
              ScopedObjectId("instance", {"top", "u"}),
          "scoped identity is deterministic and kind separated");
    // ---------------------------------------------------------------- round trips
    SessionRequest request;
    request.project_config_path = "C:/project/project.json";
    request.work_directory = "C:/project/work";
    CheckRoundTrip(request, "SessionRequest");
    {
        Json encoded = request;
        Check(encoded.contains("schema") && encoded.contains("api_version") &&
                  encoded.contains("project_config_path") && encoded.contains("work_directory"),
              "SessionRequest: every versioned field is emitted");
        Check(encoded.value("schema", "") == kRequestSchema,
              "SessionRequest: schema string is the frozen request schema");
        Check(encoded.value("api_version", 0u) == kApiVersion,
              "SessionRequest: api_version is the frozen API version");
    }

    SessionHandle handle;
    handle.id = "cpp-sgraph-session-1";
    handle.project_config_path = "C:/project/project.json";
    handle.work_directory = "C:/project/work";
    CheckRoundTrip(handle, "SessionHandle");
    {
        Json encoded = handle;
        Check(encoded.value("schema", "") == kSessionSchema,
              "SessionHandle: schema string is the frozen session schema");
    }

    RevisionToken token;
    token.snapshot_id = "abc123";
    token.draft_revision = 7;
    token.candidate_hash = "def456";
    CheckRoundTrip(token, "RevisionToken");
    {
        Json encoded = token;
        Check(encoded.contains("candidate_hash") && encoded.contains("snapshot_id") &&
                  encoded.contains("draft_revision"),
              "RevisionToken: all three staleness keys are emitted");
    }

    EngineError error;
    error.code = ErrorCode::stale_revision;
    error.message = "stale snapshot or draft revision";
    error.object_id = "conn-1";
    error.details = {{"expected", 3}, {"actual", 4}};
    CheckRoundTrip(error, "EngineError");
    {
        Json encoded = error;
        Check(encoded.value("code", "") == "stale_revision",
              "EngineError: error codes keep their stable string form");
    }

    OperationResult result;
    result.ok = false;
    result.operation_id = "apply";
    result.revision = token;
    result.payload = {{"revision", 7}};
    result.error = error;
    CheckRoundTrip(result, "OperationResult");
    {
        Json encoded = result;
        Check(encoded.value("schema", "") == kResultSchema,
              "OperationResult: schema string is the frozen result schema");
        Check(encoded.contains("ok") && encoded.contains("payload") && encoded.contains("error"),
              "OperationResult: success flag, payload and error are always present");
    }

    EngineState state;
    state.session_id = handle.id;
    state.revision = token;
    state.payload = {{"revision", 7}, {"top", "top"}};
    CheckRoundTrip(state, "EngineState");
    {
        Json encoded = state;
        Check(encoded.value("schema", "") == kStateSchema,
              "EngineState: schema string is the frozen state schema");
    }

    // --------------------------------------------------------- schema rejection
    {
        Json older = request;
        older["schema"] = "sigflow.sgraph-cpp-request/0";
        CheckRejected<SessionRequest>(older, "SessionRequest: older request schema is rejected");
        Json future = request;
        future["api_version"] = kApiVersion + 1;
        SessionRequest decoded_future;
        bool threw = false;
        try {
            decoded_future = future.get<SessionRequest>();
        } catch (const std::exception&) {
            threw = true;
        }
        Check(!threw && decoded_future.api_version == kApiVersion + 1,
              "SessionRequest: codec keeps the declared api_version for the engine to reject");
        GraphEditEngine engine;
        auto created = engine.CreateSession(decoded_future);
        Check(!created.ok && created.error.code == ErrorCode::incompatible_api,
              "CreateSession: a future api_version fails with incompatible_api");
        Check(created.error.message.find("version") != std::string::npos,
              "CreateSession: incompatible_api names the version problem");
    }
    {
        Json missing = request;
        missing.erase("work_directory");
        CheckRejected<SessionRequest>(missing, "SessionRequest: missing work directory is rejected");
        Json wrong = Json::array();
        CheckRejected<SessionHandle>(wrong, "SessionHandle: non-object document is rejected");
        Json older_result = result;
        older_result["schema"] = "sigflow.sgraph-cpp-result/0";
        CheckRejected<OperationResult>(older_result,
                                       "OperationResult: older result schema is rejected");
        Json older_state = state;
        older_state["schema"] = "sigflow.sgraph-cpp-state/0";
        CheckRejected<EngineState>(older_state, "EngineState: older state schema is rejected");
    }
    {
        Json unknown_code = {{"code", "made_up_code"}, {"message", "x"}};
        CheckRejected<EngineError>(unknown_code, "EngineError: unknown error code is rejected");
        Json every_code = Json::array();
        for (const auto code : {ErrorCode::none, ErrorCode::invalid_request,
                                ErrorCode::incompatible_api, ErrorCode::stale_revision,
                                ErrorCode::conflict, ErrorCode::unsupported,
                                ErrorCode::not_implemented, ErrorCode::io_error,
                                ErrorCode::internal_error}) {
            EngineError one;
            one.code = code;
            Json encoded = one;
            EngineError back = encoded.get<EngineError>();
            every_code.push_back(Json(back)["code"]);
            if (back.code != code) Check(false, std::string("EngineError: ") + ToString(code) +
                                                     " does not round trip");
        }
        Check(every_code.size() == 9, "EngineError: every declared code round trips");
    }

    // ------------------------------------------------- stale publication contract
    {
        TaskStamp completed;
        completed.session_id = "s";
        completed.revision = token;
        TaskStamp current = completed;
        Check(IsCurrentTask(completed, current, nullptr),
              "IsCurrentTask: identical stamps may publish");
        current.revision.draft_revision += 1;
        Check(!IsCurrentTask(completed, current, nullptr),
              "IsCurrentTask: a newer draft revision retires the old result");
        current = completed;
        CancellationToken cancellation;
        cancellation.Cancel();
        Check(!IsCurrentTask(completed, current, &cancellation),
              "IsCurrentTask: cancellation retires the result even when stamps match");
        current = completed;
        current.revision.candidate_hash = "other";
        Check(!IsCurrentTask(completed, current, nullptr),
              "IsCurrentTask: a different candidate hash retires the result");
        current = completed;
        current.session_id = "other";
        Check(!IsCurrentTask(completed, current, nullptr),
              "IsCurrentTask: results never cross session boundaries");
    }

    // ------------------------------------------------------------- engine guards
    {
        GraphEditEngine engine;
        SessionRequest empty;
        empty.project_config_path.clear();
        auto created = engine.CreateSession(empty);
        Check(!created.ok && created.error.code == ErrorCode::invalid_request,
              "CreateSession: empty request is refused");
        SessionHandle unknown;
        unknown.id = "does-not-exist";
        auto closed = engine.CloseSession(unknown);
        Check(!closed.ok && closed.error.code == ErrorCode::invalid_request,
              "CloseSession: unknown session is refused");
        auto st = engine.State(unknown);
        Check(!st.ok && st.error.code == ErrorCode::invalid_request,
              "State: unknown session is refused");
        auto applied = engine.Apply(unknown, Json::object(), RevisionToken{});
        Check(!applied.ok, "Apply: unknown session is refused, never a silent success");
        auto recovered = engine.Recover(unknown);
        Check(!recovered.ok, "Recover: unknown session is refused");
    }

    if (failures == 0) {
        std::cout << "SUMMARY codec_test passed\n";
        return 0;
    }
    std::cout << "SUMMARY codec_test failed=" << failures << "\n";
    return 1;
}
