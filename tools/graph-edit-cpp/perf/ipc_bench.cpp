// Performance U9.1 measurement tool: the cost of one `RunCli` round trip.
//
// This is deliberately the same mechanism the editor page uses (SgRunChildProcess in
// sg_editor_frame.cpp): create the child, drain its pipe, read the `--out` file, parse it
// as JSON.  Measuring `graph-edit-cli` through PowerShell would add PowerShell's own
// spawn cost to every sample, which is larger than the thing being measured.
//
// Usage:
//   ipc_bench <cli.exe> <work-dir> <script.json> [iterations] [warmup]
//
// The script file is copied verbatim for every iteration (the editor also writes a fresh
// script per call), so file-write cost is inside the measurement, as it is in the product.
//
// It prints one `SAMPLE` line per iteration and one `SUMMARY` line with p50/p95/min/max,
// following the plan's rule that a summary is a quantile with a sample count and never the
// best run.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <windows.h>

#include "nlohmann/json.hpp"

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

bool RunChild(const std::wstring& command_line, std::string* output, long* exit_code) {
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;
    HANDLE read_pipe = nullptr, write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &attributes, 0)) return false;
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    startup.hStdOutput = write_pipe;
    startup.hStdError = write_pipe;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    PROCESS_INFORMATION info{};
    std::vector<wchar_t> buffer(command_line.begin(), command_line.end());
    buffer.push_back(L'\0');
    const BOOL started = CreateProcessW(nullptr, buffer.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info);
    CloseHandle(write_pipe);
    if (!started) {
        CloseHandle(read_pipe);
        return false;
    }
    std::string collected;
    char chunk[4096];
    DWORD available = 0;
    for (;;) {
        if (PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr) && available) {
            DWORD got = 0;
            if (ReadFile(read_pipe, chunk, sizeof(chunk) - 1, &got, nullptr) && got) {
                collected.append(chunk, got);
                continue;
            }
        }
        if (WaitForSingleObject(info.hProcess, 15) == WAIT_OBJECT_0) {
            while (PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr) &&
                   available) {
                DWORD got = 0;
                if (!ReadFile(read_pipe, chunk, sizeof(chunk) - 1, &got, nullptr) || !got) break;
                collected.append(chunk, got);
            }
            break;
        }
    }
    DWORD code = 0;
    GetExitCodeProcess(info.hProcess, &code);
    CloseHandle(info.hProcess);
    CloseHandle(info.hThread);
    CloseHandle(read_pipe);
    if (exit_code) *exit_code = static_cast<long>(code);
    if (output) *output = collected;
    return true;
}

std::wstring Widen(const std::string& text) {
    if (text.empty()) return std::wstring();
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(size > 0 ? size - 1 : 0), L'\0');
    if (size > 1) MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(), size);
    return wide;
}

std::string Quote(const std::string& text) {
    std::string out = "\"";
    for (const char ch : text) {
        if (ch == '"') out += "\\\"";
        else out += ch;
    }
    out += "\"";
    return out;
}

std::string ReadFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

bool WriteFile(const fs::path& path, const std::string& text) {
    std::error_code ignored;
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ignored);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << text;
    out.flush();
    return static_cast<bool>(out);
}

double Percentile(const std::vector<double>& sorted, double fraction) {
    if (sorted.empty()) return 0.0;
    const std::size_t rank =
        static_cast<std::size_t>(std::ceil(fraction * static_cast<double>(sorted.size())));
    return sorted[rank == 0 ? 0 : std::min(rank - 1, sorted.size() - 1)];
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 4) {
        std::printf("usage: ipc_bench <cli.exe> <work-dir> <script.json> "
                    "[iterations] [warmup]\n");
        return 2;
    }
    const std::string cli = argv[1];
    const fs::path work = argv[2];
    const fs::path script_source = argv[3];
    const int iterations = argc > 4 ? std::atoi(argv[4]) : 15;
    const int warmup = argc > 5 ? std::atoi(argv[5]) : 2;

    const std::string script_text = ReadFile(script_source);
    if (script_text.empty()) {
        std::printf("FAIL the script template is empty: %s\n", script_source.string().c_str());
        return 2;
    }
    if (!fs::exists(cli)) {
        std::printf("FAIL no such cli: %s\n", cli.c_str());
        return 2;
    }
    std::error_code ignored;
    fs::create_directories(work, ignored);

    std::vector<double> samples;
    samples.reserve(static_cast<std::size_t>(iterations));
    int failures = 0;
    for (int index = 0; index < warmup + iterations; ++index) {
        const fs::path script_path = work / ("bench-" + std::to_string(index) + ".script.json");
        const fs::path out_path = work / ("bench-" + std::to_string(index) + ".json");
        if (!WriteFile(script_path, script_text)) {
            std::printf("FAIL cannot write %s\n", script_path.string().c_str());
            return 2;
        }
        const std::string command = Quote(cli) + " --script " + Quote(script_path.string()) +
                                    " --out " + Quote(out_path.string());
        const auto started = std::chrono::steady_clock::now();
        std::string captured;
        long code = -1;
        if (!RunChild(Widen(command), &captured, &code)) {
            std::printf("FAIL cannot start the cli\n");
            return 2;
        }
        const std::string produced = ReadFile(out_path);
        json document = json::parse(produced, nullptr, false);
        const auto finished = std::chrono::steady_clock::now();
        const double milliseconds =
            std::chrono::duration<double, std::milli>(finished - started).count();
        const bool ok = !document.is_discarded() && document.is_object();
        if (!ok) ++failures;
        if (index < warmup) continue;  // warm-up runs are not samples
        samples.push_back(milliseconds);
        std::printf("SAMPLE %s %.3f ms exit=%ld parsed=%s bytes=%zu\n",
                    script_source.filename().string().c_str(), milliseconds, code,
                    ok ? "yes" : "no", produced.size());
    }

    if (samples.empty()) {
        std::printf("SUMMARY no samples\n");
        return 1;
    }
    std::vector<double> sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0.0;
    for (const double value : sorted) sum += value;
    std::printf("SUMMARY %s n=%zu min=%.3f p50=%.3f p95=%.3f max=%.3f mean=%.3f failures=%d\n",
                script_source.filename().string().c_str(), sorted.size(), sorted.front(),
                Percentile(sorted, 0.50), Percentile(sorted, 0.95), sorted.back(),
                sum / static_cast<double>(sorted.size()), failures);
    return failures == 0 ? 0 : 1;
}
