#include <rex/platform.h>
#include <rex/platform/dynlib.h>

static_assert(REX_PLATFORM_WIN32, "This file is Windows-only");

#include "platform_win.h"

namespace rex::platform {

DynamicLibrary::~DynamicLibrary() {
  Close();
}

DynamicLibrary::DynamicLibrary(DynamicLibrary&& other) noexcept : handle_(other.handle_) {
  other.handle_ = nullptr;
}

DynamicLibrary& DynamicLibrary::operator=(DynamicLibrary&& other) noexcept {
  if (this != &other) {
    Close();
    handle_ = other.handle_;
    other.handle_ = nullptr;
  }
  return *this;
}

bool DynamicLibrary::Load(const std::filesystem::path& path, SymbolResolution /*mode*/) {
  // Windows resolves all imports at load time; mode is informational only.
  Close();
#if defined(REXGLUE_XBOX_UWP)
  // UWP/AppContainer cannot use the desktop loader. GPU plugins must be
  // packaged and loaded from the package graph. LoadPackagedLibrary accepts
  // a package-relative module name; an absolute staging path (for example
  // R:\pc-stage\rexgpu-xenos.dll in the PC diagnostic registration) is
  // rejected even when the file is present in the package root.
  const auto packaged_name = path.filename().wstring();
  handle_ = static_cast<void*>(LoadPackagedLibrary(packaged_name.c_str(), 0));
#else
  handle_ = static_cast<void*>(LoadLibraryW(path.c_str()));
#endif
  return handle_ != nullptr;
}

void DynamicLibrary::Close() {
  if (handle_) {
    FreeLibrary(static_cast<HMODULE>(handle_));
    handle_ = nullptr;
  }
}

void* DynamicLibrary::GetRawSymbol(const char* name) const {
  if (!handle_)
    return nullptr;
  return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(handle_), name));
}

}  // namespace rex::platform
