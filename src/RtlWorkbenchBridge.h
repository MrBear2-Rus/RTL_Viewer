#pragma once

#include <wx/panel.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace sigflow::workbench {

struct RtlWorkbenchHandle;

using RtlSourceNavigateCallback =
    std::function<void(const std::string& absFilePath, std::uint32_t line, std::uint32_t byteOffset)>;

std::unique_ptr<RtlWorkbenchHandle> CreateRtlWorkbenchHandle(
    wxWindow* parent, RtlSourceNavigateCallback onNavigateSource);
void DestroyRtlWorkbenchHandle(RtlWorkbenchHandle* handle);

struct RtlWorkbenchDeleter {
    void operator()(RtlWorkbenchHandle* h) const { DestroyRtlWorkbenchHandle(h); }
};
using RtlWorkbenchPtr = std::unique_ptr<RtlWorkbenchHandle, RtlWorkbenchDeleter>;

inline RtlWorkbenchPtr MakeRtlWorkbench(wxWindow* parent, RtlSourceNavigateCallback cb) {
    return RtlWorkbenchPtr(CreateRtlWorkbenchHandle(parent, std::move(cb)).release());
}

wxPanel* GetRtlWorkbenchPanel(RtlWorkbenchHandle* handle);
bool OpenRtlWorkbenchProject(RtlWorkbenchHandle* handle, const std::string& projectFile, std::string& outErr);
bool ImportRtlWorkbenchFiles(RtlWorkbenchHandle* handle,
                             const std::string& defaultRoot,
                             const std::vector<std::string>& files,
                             bool createIfEmpty,
                             std::string& outErr);
bool ImportRtlWorkbenchFilelist(RtlWorkbenchHandle* handle,
                                const std::string& flistPath,
                                std::string& outErr);

} // namespace sigflow::workbench
