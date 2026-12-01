#include "atomic_replace.h"
#include <iostream>
#include <iterator>

static std::string read(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    namespace fs = std::filesystem;
    const fs::path target = fs::path(argv[1]) / "transaction-test.v";
    { std::ofstream out(target, std::ios::binary); out << "original"; }
    fs::path backup;
    std::string error;
    const fs::path missing = fs::path(argv[1]) / "missing.v";
    if (AtomicReplace(missing, "candidate", [] { return true; }, &backup, &error) ||
        fs::exists(missing)) return 5;
    if (AtomicReplace(target, "candidate", [] { return false; }, &backup, &error) ||
        read(target) != "original") return 3;
#ifdef _WIN32
    bool writerDenied = false;
    if (AtomicReplace(target, "candidate", [&] {
            std::ofstream writer(target, std::ios::binary | std::ios::trunc);
            writerDenied = !writer;
            return false;
        }, &backup, &error) || !writerDenied || read(target) != "original") return 7;
#endif
    if (!AtomicReplace(target, "candidate", [] { return true; }, &backup, &error) ||
        read(target) != "candidate" || read(backup) != "original") {
        std::cerr << error << '\n';
        return 4;
    }
    const auto firstBackup = backup;
    fs::path recoveryBackup;
    if (!AtomicReplace(target, read(firstBackup), [&] { return read(target) == "candidate"; },
                       &recoveryBackup, &error) || read(target) != "original") return 8;
    { std::ofstream out(target, std::ios::binary | std::ios::trunc); out << "external edit"; }
    fs::path unused;
    if (AtomicReplace(target, read(firstBackup), [&] { return read(target) == "candidate"; },
                      &unused, &error) || read(target) != "external edit") return 9;
    fs::remove(target);
    fs::remove(firstBackup);
    fs::remove(recoveryBackup);
    if (fs::directory_iterator(fs::path(argv[1])) != fs::directory_iterator()) return 6;
    std::cout << "stale replacement refused; replacement and backup preserved\n";
}
