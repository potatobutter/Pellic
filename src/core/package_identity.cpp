#include "core/package_identity.h"

#include <windows.h>

#include <appmodel.h>

#include <mutex>

namespace pellic {

namespace {

std::mutex g_packageMutex;
std::optional<bool> g_override;
std::optional<bool> g_detected;

bool DetectPackaged() {
    UINT32 length = 0;
    return ::GetCurrentPackageFullName(&length, nullptr) != APPMODEL_ERROR_NO_PACKAGE;
}

}  // namespace

bool IsPackagedApp() {
    std::lock_guard<std::mutex> lock(g_packageMutex);
    if (g_override.has_value()) {
        return *g_override;
    }
    if (!g_detected.has_value()) {
        g_detected = DetectPackaged();
    }
    return *g_detected;
}

std::wstring GetPackageFamilyName() {
    if (!IsPackagedApp()) {
        return {};
    }
    UINT32 length = 0;
    if (::GetCurrentPackageFamilyName(&length, nullptr) != ERROR_INSUFFICIENT_BUFFER || length == 0) {
        return {};
    }
    std::wstring name(length, L'\0');
    if (::GetCurrentPackageFamilyName(&length, name.data()) != ERROR_SUCCESS || length == 0) {
        return {};
    }
    name.resize(length - 1);  // length includes the terminator
    return name;
}

void SetPackagedOverrideForTest(std::optional<bool> packaged) {
    std::lock_guard<std::mutex> lock(g_packageMutex);
    g_override = packaged;
}

}  // namespace pellic
