#include "slang/ast/ASTSerializer.h"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/SyntaxPrinter.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/Json.h"
#include "slang/text/SourceManager.h"
#include "slang/util/VersionInfo.h"

#include <fstream>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>
#include <unordered_map>

struct BinaryOriginProbe : slang::ast::ASTVisitor<BinaryOriginProbe, slang::ast::VisitFlags::AllGood> {
    explicit BinaryOriginProbe(const slang::SourceManager& sourceManager) : sm(sourceManager) {}
    const slang::SourceManager& sm;
    int binaryCount = 0;
    int macroCount = 0;
    void handle(const slang::ast::BinaryExpression& expression) {
        ++binaryCount;
        const auto token = expression.opRange.start();
        const auto tokenEnd = expression.opRange.end();
        if (sm.isFileLoc(token) && sm.isFileLoc(tokenEnd) && token.buffer() == tokenEnd.buffer()) {
            std::cout << "operator byte-range: " << token.offset() << ".." << tokenEnd.offset()
                      << "; source file: " << sm.getFileName(token) << "\n";
        }
        if (sm.isMacroLoc(token)) {
            ++macroCount;
            const auto spelling = sm.getFullyOriginalLoc(token);
            const auto expansion = sm.getFullyExpandedLoc(token);
            std::cout << "macro operator spelling: " << sm.getLineNumber(spelling) << ":"
                      << sm.getColumnNumber(spelling) << "; expansion: "
                      << sm.getLineNumber(expansion) << ":" << sm.getColumnNumber(expansion) << "\n";
            std::cout << "macro spelling file: " << sm.getFileName(spelling)
                      << "; expansion file: " << sm.getFileName(expansion) << "\n";
        }
        visitDefault(expression);
    }
};

int main(int argc, char** argv) {
    if (argc < 4) {
        std::cerr << "usage: seir_slang_probe input.v roundtrip.v semantic.json "
                     "[additional.v | --header logical-path snapshot-file | --audit-headers | --single-unit]...\n";
        return 2;
    }
    std::ifstream input(argv[1], std::ios::binary);
    if (!input) return 3;
    const std::string bytes((std::istreambuf_iterator<char>(input)), {});
    slang::SourceManager sources;
    std::vector<std::string> headers;
    std::vector<std::string> extraPaths;
    std::unordered_map<std::string, std::string> registeredHeaders;
    std::vector<slang::BufferID> includeEvents;
    int skippedIncludes = 0;
    bool auditHeaders = false;
    bool singleUnit = false;
    headers.reserve(static_cast<size_t>(argc));
    for (int i = 4; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--audit-headers") {
            auditHeaders = true;
            continue;
        }
        if (std::string_view(argv[i]) == "--single-unit") {
            singleUnit = true;
            continue;
        }
        if (std::string_view(argv[i]) != "--header") {
            extraPaths.emplace_back(argv[i]);
            continue;
        }
        if (i + 2 >= argc) return 2;
        const std::string logical = argv[++i];
        const char* snapshotPath = argv[++i];
        std::ifstream snapshot(snapshotPath, std::ios::binary);
        if (!snapshot) return 3;
        headers.emplace_back(std::istreambuf_iterator<char>(snapshot), std::istreambuf_iterator<char>());
        try {
            sources.assignText(logical, headers.back());
            const auto key = std::filesystem::absolute(std::filesystem::u8path(logical))
                                 .lexically_normal().generic_string();
            if (!registeredHeaders.emplace(key, headers.back()).second) {
                std::cerr << "duplicate normalized header path\n";
                return 7;
            }
        } catch (const std::exception& error) {
            std::cerr << "cannot register header snapshot: " << error.what() << "\n";
            return 7;
        }
    }
    // function_ref is non-owning: this named lambda and its captured objects
    // must outlive every parse that receives these options.
    auto includeObserver = [&](slang::BufferID id, bool isBack, bool isSkip) {
        if (!isBack && sources.getBufferKind(id) == slang::SourceManager::BufferKind::IncludeFile) {
            includeEvents.push_back(id);
            if (isSkip) ++skippedIncludes;
        }
    };
    slang::Bag options;
    options.insertOrGet<slang::parsing::PreprocessorOptions>().bufferChangeCB = includeObserver;
    std::vector<std::string> otherBytes;
    otherBytes.reserve(extraPaths.size());
    for (const auto& path : extraPaths) {
        std::ifstream other(path, std::ios::binary);
        if (!other) return 3;
        otherBytes.emplace_back(std::istreambuf_iterator<char>(other), std::istreambuf_iterator<char>());
    }
    std::vector<std::shared_ptr<slang::syntax::SyntaxTree>> trees;
    if (singleUnit) {
        std::vector<slang::SourceBuffer> buffers;
        buffers.push_back(sources.assignText(std::string_view(argv[1]), std::string_view(bytes)));
        for (size_t i = 0; i < extraPaths.size(); ++i)
            buffers.push_back(sources.assignText(extraPaths[i], otherBytes[i]));
        trees.push_back(slang::syntax::SyntaxTree::fromBuffers(buffers, sources, options));
    } else {
        trees.push_back(slang::syntax::SyntaxTree::fromFileInMemory(
            std::string_view(bytes), sources, std::string_view(argv[1]), std::string_view(argv[1]), options));
        for (size_t i = 0; i < extraPaths.size(); ++i)
            trees.push_back(slang::syntax::SyntaxTree::fromFileInMemory(
                otherBytes[i], sources, extraPaths[i], extraPaths[i], options));
    }
    const auto& tree = trees.front();
    slang::ast::Compilation compilation;
    for (const auto& item : trees) compilation.addSyntaxTree(item);
    const auto& diagnostics = compilation.getAllDiagnostics();
    for (const auto& diagnostic : diagnostics) {
        if (diagnostic.isError()) {
            std::cerr << "compilation error\n";
            return 4;
        }
    }
    // Feasibility experiment only: this detects undeclared loaded headers after
    // preprocessing. The library may already have read them from disk, so this
    // is deliberately not advertised as a strict no-disk snapshot resolver.
    if (auditHeaders) {
        auto isRegistered = [&](slang::BufferID id) {
            const auto path = std::filesystem::absolute(sources.getFullPath(id))
                                  .lexically_normal().generic_string();
            const auto registered = registeredHeaders.find(path);
            auto loaded = sources.getSourceText(id);
            if (!loaded.empty() && loaded.back() == '\0') loaded.remove_suffix(1);
            if (registered == registeredHeaders.end() || loaded != registered->second) {
                std::cerr << "unregistered or mismatched include was loaded: " << path << "\n";
                return false;
            }
            return true;
        };
        for (const auto id : includeEvents)
            if (!isRegistered(id)) return 8;
        for (const auto& item : trees) {
            for (const auto id : item->getSourceBufferIds()) {
                if (sources.getBufferKind(id) != slang::SourceManager::BufferKind::IncludeFile) continue;
                if (!isRegistered(id)) return 8;
            }
        }
    }
    const std::string roundtrip = slang::syntax::SyntaxPrinter::printFile(*tree);
    std::ofstream rtl(argv[2], std::ios::binary);
    rtl.write(roundtrip.data(), static_cast<std::streamsize>(roundtrip.size()));
    if (!rtl) return 5;
    slang::JsonWriter writer;
    writer.setPrettyPrint(true);
    slang::ast::ASTSerializer serializer(compilation, writer);
    serializer.setIncludeAddresses(false);
    serializer.setIncludeSourceInfo(true);
    serializer.setDetailedTypeInfo(true);
    serializer.serialize(compilation.getRoot());
    std::ofstream out(argv[3], std::ios::binary);
    const auto json = writer.view();
    out.write(json.data(), static_cast<std::streamsize>(json.size()));
    if (!out) return 6;
    BinaryOriginProbe origins(*compilation.getSourceManager());
    origins.visit(compilation.getRoot());
    std::cout << "slang version: " << slang::VersionInfo::getVersionString()
              << "\nbyte-for-byte: " << (bytes == roundtrip ? "yes" : "no")
              << "\ndiagnostics: " << diagnostics.size()
              << "\ninclude events: " << includeEvents.size() << "; skipped: " << skippedIncludes
              << "\nbinary operators: " << origins.binaryCount
              << "; macro operators: " << origins.macroCount << "\n";
    return 0;
}
