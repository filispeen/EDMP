#pragma once

namespace edmp {

// Lazily loads System32\version.dll and resolves all 17 exported entry points.
// Thread-safe and never called from DllMain to avoid loader lock issues.
bool VersionProxyResolveAll() noexcept;

// Frees the loaded real version.dll module and clears resolved function pointers.
void VersionProxyUnload() noexcept;

}  // namespace edmp
