// U2: cross-process single writer.
//
// A real child process takes the writer lease on a work directory; this test then
// proves from a second process that the directory is exclusive, that the lease is
// released when the owner exits, and that a killed owner's lease is reclaimed
// instead of locking the directory forever.
//
// Run: graph-edit-u2_writer_lease_test    (exit code 0 == all checks pass)

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <process.h>
#include <string>
#include <thread>

#include "graph_edit/engine.h"
#include "graph_edit/project.h"
#include "graph_edit/transaction.h"
#include "u2_test_support.h"

namespace fs = std::filesystem;
using sigflow::graph_edit::ErrorCode;
using sigflow::graph_edit::GraphEditEngine;
using sigflow::graph_edit::SessionHandle;
using sigflow::graph_edit::SessionRequest;
using sigflow::graph_edit::WriterLease;
using u2_test::Check;

namespace {

bool Write(const fs::path& path, const std::string& bytes) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) return false;
    file << bytes;
    return static_cast<bool>(file);
}

std::string ConfigFor(const std::string& top, const std::string& file) {
    return "{\n"
           "  \"schema\": \"sigflow.sgraph-project/1\",\n"
           "  \"files\": [\"" + file + "\"],\n"
           "  \"top\": \"" + top + "\",\n"
           "  \"language\": \"verilog-2005\",\n"
           "  \"device\": \"generic\",\n"
           "  \"libraries\": [\"builtin:yosys\"],\n"
           "  \"primitives\": [\"builtin:generic\"],\n"
           "  \"includes\": [],\n"
           "  \"defines\": [],\n"
           "  \"params\": {},\n"
           "  \"synth\": {\"id\": \"hier-proc-optclean\"}\n"
           "}\n";
}

fs::path MarkerOf(const fs::path& work) { return work / "cpp-engine" / ".test-locked"; }

bool WaitFor(const fs::path& marker, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    std::error_code ec;
    while (std::chrono::steady_clock::now() < deadline) {
        if (fs::exists(marker, ec)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return false;
}

// Child mode: take the lease through a real GraphEditEngine, announce it, hold it,
// then exit normally (releasing) -- or exit abruptly without releasing.
int RunChild(int argc, char** argv) {
    const bool crash = std::string(argv[1]) == "--crash";
    const std::string work = argv[2];
    const std::string config = argv[3];
    const int hold_ms = crash ? 0 : std::atoi(argv[4]);
    GraphEditEngine engine;
    SessionRequest request;
    request.project_config_path = config;
    request.work_directory = work;
    const auto created = engine.CreateSession(request);
    if (!created.ok) return 10;
    const auto handle = created.payload.get<SessionHandle>();
    const auto opened = engine.Open(handle);
    if (!opened.ok) return 11;
    Write(MarkerOf(work), "locked\n");
    if (crash) {
        // Terminated while owning the lease: the file stays behind on purpose.
        std::_Exit(0);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms));
    engine.CloseSession(handle);
    return 0;
}

int SpawnSelf(const std::string& self, const std::string& mode, const std::string& work,
              const std::string& config, const std::string& hold_ms) {
    const intptr_t pid = _spawnl(_P_NOWAIT, self.c_str(), self.c_str(), mode.c_str(),
                                 work.c_str(), config.c_str(), hold_ms.c_str(), nullptr);
    return static_cast<int>(pid);
}

}  // namespace

// A racer: try once, report the verdict, hold the lease briefly if it won.
int RunRace(char** argv) {
    const std::string work = argv[2];
    const std::string config = argv[3];
    const int hold_ms = std::atoi(argv[4]);
    const std::string tag = argv[5];
    WriterLease lease;
    std::string error;
    const bool won = lease.Acquire(work, &error);
    Write(fs::path(work) / ("race." + tag), won ? "OK\n" : "BUSY\n");
    if (!won) return 0;
    std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms));
    (void)config;
    lease.Release();
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 3) {
        const std::string mode = argv[1];
        if (mode == "--hold" || mode == "--crash") return RunChild(argc, argv);
        if (mode == "--race") return RunRace(argv);
    }
    std::cout.setf(std::ios::unitbuf);
    const std::string self = argv[0];
    const fs::path root = fs::temp_directory_path() / "sigflow-u2-writer-lease";
    std::error_code ec;
    fs::remove_all(root, ec);

    Check(Write(root / "rtl/design.v",
                "module top (input [3:0] a, output [3:0] y);\n"
                "  assign y = a;\n"
                "endmodule\n"),
          "u2.7/lease: the design is written");
    Check(Write(root / "design.json", ConfigFor("top", "rtl/design.v")),
          "u2.7/lease: the project config is written");
    const std::string config = (root / "design.json").string();
    const std::string work = (root / "work").string();

    // ---- a second spelling of the same directory is the same writer ----------
    {
        WriterLease first;
        std::string error;
        Check(first.Acquire(work, &error), "u2.7/lease: the directory is acquired, " + error);
#if defined(_WIN32)
        std::error_code delete_error;
        const bool deleted = fs::remove(fs::path(first.Path()), delete_error);
        Check(!deleted && static_cast<bool>(delete_error),
              "u2.7/lease: a held Windows lock file cannot be deleted or replaced");
#endif
        WriterLease alias;
        const std::string aliased = (root / "work" / ".." / "work").string();
        Check(!alias.Acquire(aliased, &error),
              "u2.7/lease: a `..` alias of the same directory is refused");
        Check(!alias.Acquire(work + "/", &error),
              "u2.7/lease: a trailing separator alias is refused");
        first.Release();
        Check(alias.Acquire(aliased, &error),
              "u2.7/lease: the alias is acquirable once released, " + error);
        alias.Release();
    }

    // ---- a real child process owns the directory ----------------------------
    {
        const intptr_t child = static_cast<intptr_t>(
            SpawnSelf(self, "--hold", work, config, "4000"));
        Check(child > 0, "u2.7/lease: the child process starts");
        Check(WaitFor(MarkerOf(fs::path(work)), 30000),
              "u2.7/lease: the child reports that it holds the lease");

        GraphEditEngine other;
        SessionRequest request;
        request.project_config_path = config;
        request.work_directory = work;
        const auto created = other.CreateSession(request);
        Check(created.ok, "u2.7/lease: a second engine can register a session");
        if (created.ok) {
            const auto handle = created.payload.get<SessionHandle>();
            const auto opened = other.Open(handle);
            Check(!opened.ok && opened.error.code == ErrorCode::conflict,
                  "u2.7/lease: opening the same work directory from another process is refused");
            other.CloseSession(handle);
        }

        int status = 0;
        _cwait(&status, static_cast<intptr_t>(child), 0);
        Check(status == 0, "u2.7/lease: the child exits cleanly");

        GraphEditEngine after;
        const auto created_after = after.CreateSession(request);
        Check(created_after.ok, "u2.7/lease: a session can be registered after release");
        if (created_after.ok) {
            const auto handle = created_after.payload.get<SessionHandle>();
            const auto opened_after = after.Open(handle);
            Check(opened_after.ok,
                  "u2.7/lease: the directory is acquirable once the owner released it, " +
                      opened_after.error.message);
            after.CloseSession(handle);
        }
    }

    // ---- a killed owner does not lock the directory forever ------------------
    {
        fs::remove(MarkerOf(fs::path(work)), ec);
        const intptr_t crashed = static_cast<intptr_t>(
            SpawnSelf(self, "--crash", work, config, "0"));
        Check(crashed > 0, "u2.7/lease: the crashing child starts");
        Check(WaitFor(MarkerOf(fs::path(work)), 30000),
              "u2.7/lease: the crashing child held the lease");
        int status = 0;
        _cwait(&status, static_cast<intptr_t>(crashed), 0);
        std::error_code lease_ec;
        Check(fs::exists(fs::path(work) / "transactions" / ".writer", lease_ec),
              "u2.7/lease: the crashed owner leaves its lock file behind");

        GraphEditEngine reclaimed;
        SessionRequest request;
        request.project_config_path = config;
        request.work_directory = work;
        const auto created = reclaimed.CreateSession(request);
        Check(created.ok, "u2.7/lease: a session is registered after the crash");
        if (created.ok) {
            const auto handle = created.payload.get<SessionHandle>();
            const auto opened = reclaimed.Open(handle);
            Check(opened.ok,
                  "u2.7/lease: a dead owner's lease is reclaimed, " + opened.error.message);
            reclaimed.CloseSession(handle);
            Check(fs::exists(fs::path(work) / "transactions" / ".writer", lease_ec),
                  "u2.7/lease: the lock file remains as diagnostics after release");
        }
    }

    // ---- simultaneous contention: at most one winner ----------------------
    {
        // Pre-seed the lock file the way a killed writer would leave it. An
        // OS-held lock does not exist here, so the file must not block anyone and
        // must not be deleted by a winner either.
        const fs::path lock_file = fs::path(work) / "transactions" / ".writer";
        Check(Write(lock_file, "sigflow graph-edit writer\npid=999999\n"),
              "u2.7/lease: a dead owner's lock file is planted");
        const int racers = 4;
        std::vector<intptr_t> children;
        for (int index = 0; index < racers; ++index) {
            const std::string tag = std::to_string(index);
            const intptr_t pid = _spawnl(
                _P_NOWAIT, self.c_str(), self.c_str(), "--race", work.c_str(),
                config.c_str(), "2500", tag.c_str(), nullptr);
            Check(pid > 0, "u2.7/lease: racer " + tag + " starts");
            children.push_back(static_cast<intptr_t>(pid));
        }
        std::vector<fs::path> results;
        for (int index = 0; index < racers; ++index) {
            results.push_back(fs::path(work) / ("race." + std::to_string(index)));
        }
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(30000);
        bool all_reported = true;
        while (std::chrono::steady_clock::now() < deadline) {
            all_reported = true;
            for (const auto& result : results) {
                std::error_code result_ec;
                if (!fs::exists(result, result_ec)) all_reported = false;
            }
            if (all_reported) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        Check(all_reported, "u2.7/lease: every racer reports its result");
        for (const auto& pid : children) {
            int status = 0;
            _cwait(&status, pid, 0);
        }
        std::size_t winners = 0;
        for (const auto& result : results) {
            std::ifstream in(result, std::ios::binary);
            std::string verdict;
            std::getline(in, verdict);
            if (verdict == "OK") ++winners;
        }
        Check(winners == 1,
              "u2.7/lease: exactly one of " + std::to_string(racers) +
                  " racing processes wins, got " + std::to_string(winners));
        std::error_code winner_ec;
        Check(fs::exists(lock_file, winner_ec),
              "u2.7/lease: a winner never deletes the lock file");
    }

    // ---- a corrupted session is never overwritten ---------------------------
    {
        const fs::path session_file = fs::path(work) / "cpp-engine" / "session.json";
        const std::string corrupted = "{\"schema\":\"sigflow.ir/session/1\",\"broken\":";
        Check(Write(session_file, corrupted), "u2.7/lease: the session is corrupted");
        GraphEditEngine engine;
        SessionRequest request;
        request.project_config_path = config;
        request.work_directory = work;
        const auto created = engine.CreateSession(request);
        if (created.ok) {
            const auto handle = created.payload.get<SessionHandle>();
            const auto opened = engine.Open(handle);
            Check(!opened.ok, "u2.7/lease negative: a corrupted session is refused");
            engine.CloseSession(handle);
        }
        std::ifstream in(session_file, std::ios::binary);
        const std::string kept((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        Check(kept == corrupted,
              "u2.7/lease: the corrupted session bytes are left untouched");
    }

    fs::remove_all(root, ec);
    return u2_test::Summary("u2_writer_lease_test");
}
