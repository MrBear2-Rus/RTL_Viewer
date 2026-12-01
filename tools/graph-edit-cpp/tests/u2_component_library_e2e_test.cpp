// U2.7 end to end: the component library is part of the real session path.
//
// A project that ships `component-library.json` gets a locked library identity
// on open, the lock is mirrored into an immutable content-addressed store, the
// session is bound to that identity, persisted instances are validated against
// it, and a drift or a missing library is refused instead of silently relocking.
//
// Run: graph-edit-u2_component_library_e2e_test   (exit code 0 == all checks pass)

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "graph_edit/engine.h"
#include "graph_edit/u2_library.h"
#include "u2_test_support.h"

namespace fs = std::filesystem;
using sigflow::graph_edit::GraphEditEngine;
using sigflow::graph_edit::SessionHandle;
using sigflow::graph_edit::SessionRequest;
using namespace sigflow::graph_edit::u2;
using u2_test::Check;
using u2_test::CheckFails;

namespace {

const char* kLibraryPath = U2_BASIC_LIBRARY_PATH;

bool Write(const fs::path& path, const std::string& bytes) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) return false;
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(file);
}

std::string Read(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

nlohmann::json LibraryState(const sigflow::graph_edit::OperationResult& state) {
    return state.payload.value("component_library", nlohmann::json::object());
}

ComponentInstance MakeInstance(const ComponentLibrary& library, const std::string& name,
                               std::initializer_list<std::string> path) {
    ComponentInstance instance;
    for (const auto& definition : library.locked.definitions) {
        if (definition.name != name) continue;
        instance.definition_id = definition.id;
        break;
    }
    instance.library_id = library.library_id;
    instance.library_version = library.library_version;
    instance.instance_path.segments.assign(path.begin(), path.end());
    instance.id = ComponentInstanceId(instance.definition_id, instance.instance_path);
    // Bind exactly the ports the definition requires.
    for (const auto& definition : library.locked.definitions) {
        if (definition.id != instance.definition_id) continue;
        for (const auto& port : definition.ports) {
            if (!port.required) continue;
            instance.port_bindings.push_back({port.name, port.name + "_net"});
        }
    }
    return instance;
}

}  // namespace

int main() {
    std::cout.setf(std::ios::unitbuf);
    const fs::path root = fs::temp_directory_path() / "sigflow-u2-library-e2e";
    std::error_code ec;
    fs::remove_all(root, ec);

    // ---- a project that ships a real component library --------------------
    Check(Write(root / "rtl/top.v",
                "module top(input [3:0] a, output [3:0] y);\n"
                "  assign y = a;\n"
                "endmodule\n"),
          "u2.7/e2e: the RTL fixture is written");
    const fs::path config = root / "project.json";
    Check(Write(config,
                "{\n"
                "  \"schema\": \"sigflow.sgraph-project/1\",\n"
                "  \"files\": [\"rtl/top.v\"],\n"
                "  \"top\": \"top\",\n"
                "  \"language\": \"verilog-2005\",\n"
                "  \"device\": \"generic\",\n"
                "  \"libraries\": [\"builtin:yosys\"],\n"
                "  \"primitives\": [\"builtin:generic\"],\n"
                "  \"includes\": [],\n"
                "  \"defines\": [],\n"
                "  \"params\": {},\n"
                "  \"synth\": {\"id\": \"hier-proc-optclean\"}\n"
                "}\n"),
          "u2.7/e2e: the project config is written");
    const std::string authored = Read(kLibraryPath);
    Check(!authored.empty(), "u2.7/e2e: the authored library artifact is readable");
    const fs::path library_path = ComponentLibraryPathFor(config.string());
    Check(Write(library_path, authored), "u2.7/e2e: the project ships its component library");

    ComponentLibrary library;
    std::string error;
    Check(LoadComponentLibraryFile(library_path.string(), &library, &error),
          "u2.7/e2e: the shipped library locks, " + error);

    const std::string work = (root / "session").string();
    GraphEditEngine engine;
    SessionRequest request;
    request.project_config_path = config.string();
    request.work_directory = work;
    const auto created = engine.CreateSession(request);
    Check(created.ok, "u2.7/e2e: the session is created");
    if (!created.ok) return u2_test::Summary("u2_component_library_e2e_test");
    const auto handle = created.payload.get<SessionHandle>();

    // ---- open locks the library and mirrors it ---------------------------
    const auto opened = engine.Open(handle);
    Check(opened.ok, "u2.7/e2e: open succeeds with a shipped library, " + opened.error.message);
    if (!opened.ok) return u2_test::Summary("u2_component_library_e2e_test");
    auto state = engine.State(handle);
    const nlohmann::json library_state = LibraryState(state);
    Check(library_state.value("locked", false), "u2.7/e2e: the session reports a locked library");
    Check(library_state.value("id", std::string{}) == library.library_id,
          "u2.7/e2e: the session reports the library id");
    Check(library_state.value("version", std::string{}) == library.library_version,
          "u2.7/e2e: the session reports the library version");
    Check(library_state.value("digest", std::string{}) == library.digest,
          "u2.7/e2e: the session reports the library content digest");
    const fs::path mirror =
        fs::path(ComponentLibraryDirectory(work)) / (library.digest + ".json");
    Check(fs::exists(mirror), "u2.7/e2e: the lock is mirrored into the immutable store");

    // ---- persisted instances are validated against the lock --------------
    Check(StoreLibraryInstances(work, {MakeInstance(library, "dff8", {"top", "u0"})}, &error),
          "u2.7/e2e: an instance is persisted, " + error);
    Check(engine.Open(handle).ok, "u2.7/e2e: reopen accepts an instance that matches the lock");
    Check(LibraryState(engine.State(handle)).value("instances", std::size_t{0}) == 1,
          "u2.7/e2e: the session reports the persisted instance count");

    ComponentInstance stale = MakeInstance(library, "dff8", {"top", "u1"});
    stale.library_version = "0.0.1";
    Check(StoreLibraryInstances(work, {MakeInstance(library, "dff8", {"top", "u0"}), stale},
                                &error),
          "u2.7/e2e: a mismatching instance is persisted for the negative check");
    const auto refused_instance = engine.Open(handle);
    Check(!refused_instance.ok &&
              refused_instance.error.code == sigflow::graph_edit::ErrorCode::conflict,
          "u2.7/e2e: an instance from another library version is refused on open");
    Check(LibraryState(engine.State(handle)).value("digest", std::string{}) == library.digest,
          "u2.7/e2e: the refused open leaves the bound library unchanged");
    Check(StoreLibraryInstances(work, {MakeInstance(library, "dff8", {"top", "u0"})}, &error),
          "u2.7/e2e: the mismatching instance is removed");

    // ---- copy identity, persisted ----------------------------------------
    const ComponentInstance original = MakeInstance(library, "half_adder", {"top", "u_ha"});
    const auto copied = CopyComponentInstance(original, InstancePath{{"top", "u_ha_copy"}});
    Check(copied.ok && copied.instance.id != original.id,
          "u2.7/e2e: copying an instance mints a new identity");
    Check(StoreLibraryInstances(work, {original, copied.instance}, &error),
          "u2.7/e2e: both instances persist, " + error);
    Check(engine.Open(handle).ok, "u2.7/e2e: reopen accepts two distinct instances");
    {
        std::vector<ComponentInstance> loaded;
        bool present = false;
        Check(LoadLibraryInstances(work, &loaded, &present, &error) && present &&
                  loaded.size() == 2 && loaded[0].id != loaded[1].id,
              "u2.7/e2e: the persisted instances keep distinct identities");
    }

    // ---- drift is refused, not silently relocked --------------------------
    const std::string original_authored = Read(library_path);
    std::string bumped = authored;
    const auto version_at = bumped.find("\"library_version\": \"1.2.0\"");
    Check(version_at != std::string::npos, "u2.7/e2e: the library version is in the artifact");
    if (version_at != std::string::npos) {
        bumped.replace(version_at, std::string("\"library_version\": \"1.2.0\"").size(),
                       "\"library_version\": \"1.3.0\"");
    }
    Check(Write(library_path, bumped), "u2.7/e2e: the library is bumped for the drift check");
    const auto drifted = engine.Open(handle);
    Check(!drifted.ok && drifted.error.code == sigflow::graph_edit::ErrorCode::conflict,
          "u2.7/e2e: a drifted library version is refused, " + drifted.error.message);
    Check(LibraryState(engine.State(handle)).value("version", std::string{}) ==
              library.library_version,
          "u2.7/e2e: the refused open keeps the previously locked version");
    Check(Read(library_path) == bumped, "u2.7/e2e: the drifted file is left untouched");
    Check(Write(library_path, original_authored), "u2.7/e2e: the library is restored");
    Check(engine.Open(handle).ok, "u2.7/e2e: the session opens again after the drift is undone");

    // ---- a deleted mirror is restored from the authored file -------------
    Check(fs::remove(mirror, ec) && !fs::exists(mirror),
          "u2.7/e2e: the mirrored lock is deleted");
    Check(engine.Open(handle).ok, "u2.7/e2e: the session still opens without the mirror");
    Check(LibraryState(engine.State(handle)).value("digest", std::string{}) == library.digest,
          "u2.7/e2e: the reproduced digest is identical");
    Check(fs::exists(mirror), "u2.7/e2e: the mirror is rebuilt content addressed");

    // ---- removing the library from the project is refused ----------------
    Check(fs::remove(library_path, ec), "u2.7/e2e: the project library is removed");
    const auto missing = engine.Open(handle);
    Check(!missing.ok && missing.error.code == sigflow::graph_edit::ErrorCode::conflict,
          "u2.7/e2e: a session locked to a missing library is refused");
    Check(LibraryState(engine.State(handle)).value("digest", std::string{}) == library.digest,
          "u2.7/e2e: the refused open keeps the last locked identity");
    Check(Write(library_path, original_authored), "u2.7/e2e: the project library is restored");
    Check(engine.Open(handle).ok, "u2.7/e2e: the session opens again with the library restored");

    // ---- a project without a library simply has none ---------------------
    const fs::path bare = root / "bare";
    Check(fs::remove_all(bare, ec) == 0 || true, "u2.7/e2e: the bare project directory is clean");
    Check(Write(bare / "rtl/top2.v",
                "module top2(input a, output y);\n  assign y = a;\nendmodule\n"),
          "u2.7/e2e: the bare RTL fixture is written");
    const fs::path bare_config = bare / "project.json";
    Check(Write(bare_config,
                "{\n"
                "  \"schema\": \"sigflow.sgraph-project/1\",\n"
                "  \"files\": [\"rtl/top2.v\"],\n"
                "  \"top\": \"top2\",\n"
                "  \"language\": \"verilog-2005\",\n"
                "  \"device\": \"generic\",\n"
                "  \"libraries\": [\"builtin:yosys\"],\n"
                "  \"primitives\": [\"builtin:generic\"],\n"
                "  \"includes\": [],\n"
                "  \"defines\": [],\n"
                "  \"params\": {},\n"
                "  \"synth\": {\"id\": \"hier-proc-optclean\"}\n"
                "}\n"),
          "u2.7/e2e: the bare project config is written");
    GraphEditEngine bare_engine;
    SessionRequest bare_request;
    bare_request.project_config_path = bare_config.string();
    bare_request.work_directory = (bare / "session").string();
    const auto bare_created = bare_engine.CreateSession(bare_request);
    Check(bare_created.ok, "u2.7/e2e: the bare session is created");
    if (bare_created.ok) {
        const auto bare_handle = bare_created.payload.get<SessionHandle>();
        const auto bare_opened = bare_engine.Open(bare_handle);
        Check(bare_opened.ok, "u2.7/e2e: a project without a library still opens, " +
                                  bare_opened.error.message);
        Check(!LibraryState(bare_engine.State(bare_handle)).value("locked", true),
              "u2.7/e2e: no library is claimed when the project ships none");
        bare_engine.CloseSession(bare_handle);
    }

    // ---- fragments edited inside the session -----------------------------
    {
        const std::string design_object =
            state.payload.value("graph", nlohmann::json::object())
                .value("ports", nlohmann::json::array())
                .empty()
            ? std::string{}
            : state.payload.at("graph").at("ports").front().value("id", std::string{});
        Check(!design_object.empty(), "u2.7/e2e: a design object id is available");

        FragmentEdit edit;
        edit.fragment_id = "frag-e2e-1";
        edit.definition_id = library.locked.definitions.front().id;
        edit.content = "assign y = a & b;";
        edit.provenance_kind = ProvenanceKind::authored;
        edit.source_reference = "e2e session authoring";
        Check(UpdateSessionFragment(work, library, edit, &error),
              "u2.7/e2e: a session fragment is written, " + error);
        Check(engine.Open(handle).ok, "u2.7/e2e: reopen accepts the session fragment");
        Check(LibraryState(engine.State(handle)).value("fragments", std::size_t{0}) == 1,
              "u2.7/e2e: the session reports its fragment count");

        FragmentEdit reattributed = edit;
        reattributed.provenance_kind = ProvenanceKind::extracted;
        reattributed.source_component_id = library.locked.definitions.front().id;
        CheckFails(UpdateSessionFragment(work, library, reattributed, &error),
                   "u2.7/e2e negative: a fragment cannot re-attribute its provenance");

        // A fragment that no longer matches the locked library is refused on open.
        {
            std::vector<ComponentFragment> fragments;
            ComponentFragment stray;
            stray.id = "frag-e2e-stray";
            stray.definition_id = "definition-that-is-gone";
            stray.content = "assign y = a;";
            stray.provenance.kind = ProvenanceKind::authored;
            stray.provenance.source_reference = "e2e";
            fragments.push_back(stray);
            Check(StoreLibraryFragments(work, fragments, &error),
                  "u2.7/e2e: a stale fragment collection is written for the negative check");
            const auto refused_fragment = engine.Open(handle);
            Check(!refused_fragment.ok &&
                      refused_fragment.error.code == sigflow::graph_edit::ErrorCode::conflict,
                  "u2.7/e2e negative: a fragment for an unknown definition is refused on open");
        }
        {
            const fs::path fragment_path =
                fs::path(work) / "cpp-engine" / "component-fragments.json";
            Check(Write(fragment_path, "{not-json"), "u2.7/e2e: the fragment collection is corrupted");
            const auto refused_corrupt = engine.Open(handle);
            Check(!refused_corrupt.ok &&
                      refused_corrupt.error.code == sigflow::graph_edit::ErrorCode::io_error,
                  "u2.7/e2e negative: a corrupt fragment collection is refused on open");
            Check(Read(fragment_path) == "{not-json",
                  "u2.7/e2e: the corrupt fragment collection is retained");
        }
        Check(StoreLibraryFragments(work, {}, &error), "u2.7/e2e: the fragment collection is cleared");
        Check(engine.Open(handle).ok, "u2.7/e2e: the session opens again after the negatives");

        // ---- a library instance bound to a design object ------------------
        const ComponentDefinition* dff = nullptr;
        for (const auto& definition : library.locked.definitions) {
            if (definition.name == "dff8") dff = &definition;
        }
        Check(dff != nullptr, "u2.7/e2e: the sequential definition is available");
        if (dff != nullptr) {
            ComponentInstance bound = MakeInstance(library, "dff8", {"top", "u_dff"});
            bound.object_id = design_object;
            Check(ValidateComponentInstance(bound, library.locked, &error),
                  "u2.7/e2e: a library instance may stand for a design object, " + error);
            const auto copy = CopyComponentInstance(bound, InstancePath{{"top", "u_dff_copy"}});
            Check(copy.ok && copy.instance.object_id.empty() && copy.instance.id != bound.id,
                  "u2.7/e2e: the copy gets a new identity and no design object");
            Check(StoreLibraryInstances(work, {bound, copy.instance}, &error),
                  "u2.7/e2e: both instances persist, " + error);
            Check(engine.Open(handle).ok,
                  "u2.7/e2e: reopen resolves the design object reference");
            Check(LibraryState(engine.State(handle)).value("instances", std::size_t{0}) == 2,
                  "u2.7/e2e: the session reports both instances");

            ComponentInstance dangling = bound;
            dangling.instance_path.segments = {"top", "u_dangling"};
            dangling.id = ComponentInstanceId(bound.definition_id, dangling.instance_path);
            dangling.object_id = "not-a-design-object";
            Check(StoreLibraryInstances(work, {bound, dangling}, &error),
                  "u2.7/e2e: a dangling design reference is written for the negative check");
            const auto refused_dangling = engine.Open(handle);
            Check(!refused_dangling.ok &&
                      refused_dangling.error.code == sigflow::graph_edit::ErrorCode::conflict,
                  "u2.7/e2e negative: an instance pointing at a missing design object is refused");
            Check(StoreLibraryInstances(work, {bound, copy.instance}, &error),
                  "u2.7/e2e: the dangling instance is removed");
            Check(engine.Open(handle).ok, "u2.7/e2e: the session opens again");
        }

        // ---- parameterized definition end to end -------------------------
        const ComponentLibrary* library_ptr = &library;
        const ComponentDefinition* bus = nullptr;
        for (const auto& definition : library_ptr->locked.definitions) {
            if (definition.name == "bus_and") bus = &definition;
        }
        Check(bus != nullptr, "u2.7/e2e: the parameterized definition is available");
        if (bus != nullptr) {
            const std::vector<std::pair<std::string, std::string>> narrow = {{"W", "4"}};
            std::vector<PortDecl> ports;
            Check(ResolvePorts(*bus, narrow, &ports, &error) && ports.front().type.width == 4,
                  "u2.7/e2e: the instance parameter decides the port width");
            ComponentInstance wide = MakeInstance(library, "bus_and", {"top", "u_wide"});
            wide.parameter_bindings = {{"W", "8"}};
            ComponentInstance narrow_instance = wide;
            narrow_instance.parameter_bindings = narrow;
            narrow_instance.instance_path.segments = {"top", "u_narrow"};
            narrow_instance.id = ComponentInstanceId(wide.definition_id, narrow_instance.instance_path);
            Check(StoreLibraryInstances(work, {wide, narrow_instance}, &error) &&
                      engine.Open(handle).ok,
                  "u2.7/e2e: two parameterizations of one definition coexist");
            ComponentInstance zero_width = wide;
            zero_width.parameter_bindings = {{"W", "0"}};
            zero_width.instance_path.segments = {"top", "u_zero"};
            zero_width.id = ComponentInstanceId(wide.definition_id, zero_width.instance_path);
            Check(StoreLibraryInstances(work, {wide, zero_width}, &error),
                  "u2.7/e2e: a zero width instance is written for the negative check");
            const auto refused_width = engine.Open(handle);
            Check(!refused_width.ok &&
                      refused_width.error.code == sigflow::graph_edit::ErrorCode::conflict,
                  "u2.7/e2e negative: an instance whose width parameter is zero is refused");
            Check(StoreLibraryInstances(work, {wide, narrow_instance}, &error),
                  "u2.7/e2e: the zero width instance is removed");
            Check(engine.Open(handle).ok, "u2.7/e2e: the session opens again");
        }

        // ---- the proof refuses what it cannot discharge -------------------
        if (bus != nullptr) {
            const ComponentProof proof = ProveDefinition(library, bus->id);
            CheckFails(proof.ok,
                       "u2.7/e2e negative: a parameterized definition is refused a proof");
        }
        for (const auto& definition : library.locked.definitions) {
            if (definition.name != "dff8") continue;
            const ComponentProof proof = ProveDefinition(library, definition.id);
            CheckFails(proof.ok,
                       "u2.7/e2e negative: a sequential definition is refused a proof");
        }
        for (const auto& definition : library.locked.definitions) {
            if (definition.name != "and2") continue;
            const ComponentProof proof = ProveDefinition(library, definition.id);
            Check(proof.ok && proof.rows == 4 && proof.assignments >= 1,
                  "u2.7/e2e: the combinational definition proves against its emitted RTL");
        }
    }

    engine.CloseSession(handle);
    fs::remove_all(root, ec);
    return u2_test::Summary("u2_component_library_e2e_test");
}
