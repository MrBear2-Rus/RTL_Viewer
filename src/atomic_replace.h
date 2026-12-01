#pragma once
#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <system_error>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

// A single-file commit. The caller must still rebuild after success; multi-file
// transactions and rollback after a failed rebuild are separate requirements.
inline bool AtomicReplace(const std::filesystem::path& target, const std::string& bytes,
                          const std::function<bool()>& baselineCurrent,
                          std::filesystem::path* backup, std::string* error) {
    namespace fs = std::filesystem;
    static std::atomic<unsigned long> counter{0};
#ifdef _WIN32
    const auto pid = GetCurrentProcessId();
#else
    const auto pid = getpid();
#endif
    fs::path staged;
    fs::path saved;
    std::error_code ec;
    for (int attempt = 0; attempt != 100; ++attempt) {
        const auto suffix = ".sigflow-" + std::to_string(pid) + "-" + std::to_string(++counter);
        staged = target; staged += suffix + ".tmp";
        saved = target; saved += suffix + ".bak";
        if (!fs::exists(staged, ec) && !fs::exists(saved, ec) && !ec) break;
        staged.clear();
    }
    if (staged.empty()) { *error = "cannot allocate a staging file"; return false; }
    {
        std::ofstream out(staged, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.flush();
        if (!out) { *error = "cannot write staging file"; fs::remove(staged, ec); return false; }
    }
#ifdef _WIN32
    HANDLE stagedHandle = CreateFileW(staged.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (stagedHandle == INVALID_HANDLE_VALUE) {
        *error = "cannot open staging file for flush: " + std::to_string(GetLastError());
        fs::remove(staged, ec);
        return false;
    }
    const bool flushed = FlushFileBuffers(stagedHandle) != 0;
    const auto flushError = flushed ? 0 : GetLastError();
    CloseHandle(stagedHandle);
    if (!flushed) {
        *error = "cannot flush staging file: " + std::to_string(flushError);
        fs::remove(staged, ec);
        return false;
    }
#else
    const int stagedFd = open(staged.c_str(), O_RDONLY);
    if (stagedFd < 0) { *error = "cannot open staging file for fsync"; fs::remove(staged, ec); return false; }
    const int syncResult = fsync(stagedFd);
    close(stagedFd);
    if (syncResult != 0) { *error = "cannot fsync staging file"; fs::remove(staged, ec); return false; }
#endif
#ifdef _WIN32
    // Deny new in-place writers from the final validation through replacement.
    // Delete sharing is necessary for ReplaceFileW, so another process may still
    // rename/replace the path; this is not a general compare-and-swap primitive.
    HANDLE guarded = CreateFileW(target.c_str(), GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    if (guarded == INVALID_HANDLE_VALUE) {
        *error = "cannot guard source: " + std::to_string(GetLastError());
        fs::remove(staged, ec);
        return false;
    }
    struct HandleGuard { HANDLE handle; ~HandleGuard() { CloseHandle(handle); } } guard{guarded};
#endif
    if (!baselineCurrent()) {
        *error = "source changed before replacement";
        fs::remove(staged, ec);
        return false;
    }
#ifdef _WIN32
    if (!ReplaceFileW(target.c_str(), staged.c_str(), saved.c_str(), 0, nullptr, nullptr)) {
        *error = "ReplaceFileW failed: " + std::to_string(GetLastError());
        fs::remove(staged, ec);
        return false;
    }
#else
    fs::copy_file(target, saved, fs::copy_options::none, ec);
    if (ec) { *error = "backup failed: " + ec.message(); fs::remove(staged, ec); return false; }
    fs::rename(staged, target, ec);
    if (ec) { *error = "rename failed: " + ec.message(); fs::remove(staged, ec); return false; }
#endif
    *backup = saved;
    return true;
}
