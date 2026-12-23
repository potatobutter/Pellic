#pragma once

#include <optional>
#include <string>

namespace pellic {

// Packaged (MSIX / Microsoft Store) mode. A process has package identity when
// GetCurrentPackageFullName succeeds; every unpackaged build (installer, portable zip, dev
// build) fails with APPMODEL_ERROR_NO_PACKAGE. The answer is resolved once per process.
//
// Packaged rules (see docs/architecture.md): no legacy-name migration, no portable mode,
// autostart goes through the manifest's StartupTask, and the app never elevates.
bool IsPackagedApp();

// "<name>_<publisher id>" of the running package, or empty when unpackaged.
std::wstring GetPackageFamilyName();

// Forces the packaged / unpackaged answer. std::nullopt restores the real detection. Tests use
// it so that routing can be checked on any machine without installing a package.
void SetPackagedOverrideForTest(std::optional<bool> packaged);

}  // namespace pellic
