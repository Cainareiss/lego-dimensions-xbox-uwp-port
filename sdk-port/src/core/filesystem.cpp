/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>

#include <rex/filesystem.h>

#if defined(REXGLUE_XBOX_UWP)
#include <windows.h>
#include <fileapifromapp.h>
#endif

namespace rex {
namespace filesystem {

bool CreateFolder(const std::filesystem::path& path) {
#if defined(REXGLUE_XBOX_UWP)
  FileInfo info;
  if (GetInfo(path, &info)) {
    if (info.type == FileInfo::Type::kDirectory) return true;
    SetLastError(ERROR_ALREADY_EXISTS);
    return false;
  }
  const DWORD error = GetLastError();
  if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return false;
  const auto parent = path.parent_path();
  if (parent == path) return false;
  if (!parent.empty() && !CreateFolder(parent)) return false;
  if (CreateDirectoryFromAppW(path.c_str(), nullptr)) return true;
  // Another thread may have created it after the metadata query.
  const DWORD create_error = GetLastError();
  if (create_error == ERROR_ALREADY_EXISTS && GetInfo(path, &info) &&
      info.type == FileInfo::Type::kDirectory) return true;
  SetLastError(create_error);
  return false;
#else
  std::error_code error;
  if (std::filesystem::create_directories(path, error)) return true;
  return !error && std::filesystem::is_directory(path, error) && !error;
#endif
}

bool CreateParentFolder(const std::filesystem::path& path) {
  return !path.has_parent_path() || CreateFolder(path.parent_path());
}

}  // namespace filesystem
}  // namespace rex
