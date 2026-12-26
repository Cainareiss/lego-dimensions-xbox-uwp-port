/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <string>
#include <algorithm>
#include <cerrno>
#include <fcntl.h>

#include <io.h>
#if !defined(REXGLUE_XBOX_UWP)
#include <shlobj.h>
#else
// C++/WinRT is part of the Windows SDK.  The Xbox/UWP package cannot use the
// desktop Known Folders APIs, so ApplicationData is the supported writable
// location for logs, configuration and save data.
#include <winrt/Windows.Storage.h>
#endif

#undef CreateFile

#include "platform_win.h"

#if defined(REXGLUE_XBOX_UWP)
#include <fileapifromapp.h>
#endif

#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/string.h>

namespace rex {

std::string path_to_utf8(const std::filesystem::path& path) {
  return rex::string::to_utf8(path.u16string());
}

std::u16string path_to_utf16(const std::filesystem::path& path) {
  return path.u16string();
}

std::filesystem::path to_path(const std::string_view source) {
  return rex::string::to_utf16(source);
}

std::filesystem::path to_path(const std::u16string_view source) {
  return source;
}

namespace filesystem {

#if defined(REXGLUE_XBOX_UWP)
HANDLE OpenAppFile(const wchar_t* path, DWORD access, DWORD share, DWORD disposition,
                   DWORD attributes = FILE_ATTRIBUTE_NORMAL,
                   DWORD flags = 0) {
  CREATEFILE2_EXTENDED_PARAMETERS params{};
  params.dwSize = sizeof(params);
  params.dwFileAttributes = attributes;
  params.dwFileFlags = flags;
  return CreateFile2FromAppW(path, access, share, disposition, &params);
}
#endif

std::filesystem::path GetExecutablePath() {
  wchar_t* path;
  auto error = _get_wpgmptr(&path);
  return !error ? std::filesystem::path(path) : std::filesystem::path();
}

std::filesystem::path GetExecutableFolder() {
  return GetExecutablePath().parent_path();
}

std::filesystem::path GetUserFolder() {
#if defined(REXGLUE_XBOX_UWP)
  // Xbox Dev Mode has no desktop Known Folders broker.  The package install
  // directory is read-only, so always resolve the app's writable LocalState
  // folder through Windows.Storage.ApplicationData instead.
  try {
    const auto local_folder =
        winrt::Windows::Storage::ApplicationData::Current().LocalFolder();
    return std::filesystem::path(local_folder.Path().c_str());
  } catch (...) {
    // Keep startup alive if the activation API is unavailable in a malformed
    // package.  Callers will report the empty path and can still use an
    // explicitly supplied user_data_root/log_file for diagnostics.
    return {};
  }
#else
  std::filesystem::path result;
  PWSTR path;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DEFAULT, nullptr, &path))) {
    result.assign(path);
    CoTaskMemFree(path);
  }
  return result;
#endif
}

bool CreateEmptyFile(const std::filesystem::path& path) {
#if defined(REXGLUE_XBOX_UWP)
  auto handle = OpenAppFile(path.c_str(), GENERIC_WRITE, 0, CREATE_ALWAYS);
#else
  auto handle =
      CreateFileW(path.c_str(), 0, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
#endif
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }

  CloseHandle(handle);
  return true;
}

FILE* OpenFile(const std::filesystem::path& path, const std::string_view mode) {
#if defined(REXGLUE_XBOX_UWP)
  // CRT fopen doesn't use the UWP broker for broadFileSystemAccess paths.
  // Keep stdio buffering/ownership, but open its underlying handle FromApp.
  // Validate normal stdio modes before a 'w' open can truncate anything.
  // CRT-specific encoding/hint extensions aren't used by runtime callers.
  if (mode.empty() || (mode[0] != 'r' && mode[0] != 'w' && mode[0] != 'a') ||
      mode.substr(1).find_first_not_of("+btx") != std::string_view::npos ||
      std::count(mode.begin(), mode.end(), '+') > 1 ||
      std::count(mode.begin(), mode.end(), 'b') + std::count(mode.begin(), mode.end(), 't') > 1 ||
      std::count(mode.begin(), mode.end(), 'x') > 1 ||
      (mode.find('x') != std::string_view::npos && mode[0] != 'w')) {
    errno = EINVAL;
    SetLastError(ERROR_INVALID_PARAMETER);
    return nullptr;
  }
  std::string terminated_mode(mode);
  std::erase(terminated_mode, 'x');  // Exclusive creation was handled by CREATE_NEW.
  const bool update = mode.find('+') != std::string_view::npos;
  DWORD access = mode[0] == 'r' ? GENERIC_READ : GENERIC_WRITE;
  if (update) access = GENERIC_READ | GENERIC_WRITE;
  DWORD disposition = mode[0] == 'r' ? OPEN_EXISTING :
                      mode[0] == 'w' ? CREATE_ALWAYS : OPEN_ALWAYS;
  if (mode.find('x') != std::string_view::npos && mode[0] == 'w') disposition = CREATE_NEW;
  auto handle = OpenAppFile(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            disposition);
  if (handle == INVALID_HANDLE_VALUE) {
    const DWORD error = GetLastError();
    switch (error) {
      case ERROR_FILE_NOT_FOUND:
      case ERROR_PATH_NOT_FOUND: errno = ENOENT; break;
      case ERROR_ACCESS_DENIED:
      case ERROR_SHARING_VIOLATION: errno = EACCES; break;
      case ERROR_FILE_EXISTS:
      case ERROR_ALREADY_EXISTS: errno = EEXIST; break;
      case ERROR_DISK_FULL:
      case ERROR_HANDLE_DISK_FULL: errno = ENOSPC; break;
      case ERROR_TOO_MANY_OPEN_FILES: errno = EMFILE; break;
      default: errno = EIO; break;
    }
    _set_doserrno(error);
    SetLastError(error);
    return nullptr;
  }
  int flags = update ? _O_RDWR : mode[0] == 'r' ? _O_RDONLY : _O_WRONLY;
  flags |= mode.find('b') != std::string_view::npos ? _O_BINARY : _O_TEXT;
  if (mode[0] == 'a') flags |= _O_APPEND;
  const int descriptor = _open_osfhandle(reinterpret_cast<intptr_t>(handle), flags);
  if (descriptor == -1) {
    CloseHandle(handle);
    return nullptr;
  }
  FILE* file = _fdopen(descriptor, terminated_mode.c_str());
  if (!file) _close(descriptor);  // Also closes the transferred Win32 handle.
  return file;
#else
  // Dumb, but OK.
  const auto wmode = rex::string::to_utf16(mode);
  FILE* file = nullptr;
  if (_wfopen_s(&file, path.c_str(), reinterpret_cast<const wchar_t*>(wmode.c_str())) != 0) {
    return nullptr;
  }
  return file;
#endif
}

bool Seek(FILE* file, int64_t offset, int origin) {
  return _fseeki64(file, offset, origin) == 0;
}

int64_t Tell(FILE* file) {
  return _ftelli64(file);
}

bool TruncateStdioFile(FILE* file, uint64_t length) {
  // Flush is necessary - if not flushing, stream position may be out of sync.
  if (fflush(file)) {
    return false;
  }
  int64_t position = Tell(file);
  if (position < 0) {
    return false;
  }
  if (_chsize_s(_fileno(file), int64_t(length))) {
    return false;
  }
  // Always reposition, even when the position is already at the new end. A
  // stream that was last read without hitting EOF may only switch to writing
  // after a seek (C11 7.21.5.3). The Windows CRT lets it slide; Wine's msvcrt
  // (Proton, the Steam Deck) sets the error flag instead, and every later
  // fwrite is dropped - the pipeline cache never grew past its first session.
  (void)position;
  if (!Seek(file, 0, SEEK_END)) {
    return false;
  }
  return true;
}

class Win32FileHandle : public FileHandle {
 public:
  Win32FileHandle(const std::filesystem::path& path, HANDLE handle)
      : FileHandle(path), handle_(handle) {}
  ~Win32FileHandle() override {
    CloseHandle(handle_);
    handle_ = nullptr;
  }
  bool Read(size_t file_offset, void* buffer, size_t buffer_length,
            size_t* out_bytes_read) override {
    *out_bytes_read = 0;
    OVERLAPPED overlapped{};
    overlapped.Pointer = (PVOID)file_offset;
    overlapped.hEvent = NULL;
    DWORD bytes_read = 0;
    BOOL read = ReadFile(handle_, buffer, (DWORD)buffer_length, &bytes_read, &overlapped);
    if (read) {
      *out_bytes_read = bytes_read;
      return true;
    } else {
      if (GetLastError() == ERROR_NOACCESS) {
        REXLOG_WARN(
            "Win32FileHandle::Read(..., {}, 0x{:X}, ...) returned "
            "ERROR_NOACCESS. Read-only memory?",
            buffer, buffer_length);
      }
      return false;
    }
  }
  bool Write(size_t file_offset, const void* buffer, size_t buffer_length,
             size_t* out_bytes_written) override {
    *out_bytes_written = 0;
    OVERLAPPED overlapped{};
    overlapped.Pointer = (PVOID)file_offset;
    overlapped.hEvent = NULL;
    DWORD bytes_written = 0;
    BOOL wrote = WriteFile(handle_, buffer, (DWORD)buffer_length, &bytes_written, &overlapped);
    if (wrote) {
      *out_bytes_written = bytes_written;
      return true;
    } else {
      return false;
    }
  }
  bool SetLength(size_t length) override {
    LARGE_INTEGER position;
    position.QuadPart = length;
    if (!SetFilePointerEx(handle_, position, nullptr, SEEK_SET)) {
      return false;
    }
    if (!SetEndOfFile(handle_)) {
      return false;
    }
    return true;
  }
  void Flush() override { FlushFileBuffers(handle_); }

 private:
  HANDLE handle_ = nullptr;
};

std::unique_ptr<FileHandle> FileHandle::OpenExisting(const std::filesystem::path& path,
                                                     uint32_t desired_access,
                                                     bool allow_share_delete) {
  DWORD open_access = 0;
  if (desired_access & FileAccess::kGenericRead) {
    open_access |= GENERIC_READ;
  }
  if (desired_access & FileAccess::kGenericWrite) {
    open_access |= GENERIC_WRITE;
  }
  if (desired_access & FileAccess::kGenericExecute) {
    open_access |= GENERIC_EXECUTE;
  }
  if (desired_access & FileAccess::kGenericAll) {
    open_access |= GENERIC_READ | GENERIC_WRITE;
  }
  if (desired_access & FileAccess::kFileReadData) {
    open_access |= FILE_READ_DATA;
  }
  if (desired_access & FileAccess::kFileWriteData) {
    open_access |= FILE_WRITE_DATA;
  }
  if (desired_access & FileAccess::kFileAppendData) {
    open_access |= FILE_APPEND_DATA;
  }
  DWORD share_mode = FILE_SHARE_READ | FILE_SHARE_WRITE;
  if (allow_share_delete) {
    share_mode |= FILE_SHARE_DELETE;
  }
  // We assume we've already created the file in the caller.
  DWORD creation_disposition = OPEN_EXISTING;
#if defined(REXGLUE_XBOX_UWP)
  HANDLE handle = OpenAppFile(path.c_str(), open_access, share_mode, creation_disposition,
                              FILE_ATTRIBUTE_NORMAL, FILE_FLAG_BACKUP_SEMANTICS);
#else
  HANDLE handle = CreateFileW(path.c_str(), open_access, share_mode, nullptr, creation_disposition,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
#endif
  if (handle == INVALID_HANDLE_VALUE) {
    // TODO(benvanik): pick correct response.
    return nullptr;
  }
  return std::make_unique<Win32FileHandle>(path, handle);
}

#define COMBINE_TIME(t) (((uint64_t)t.dwHighDateTime << 32) | t.dwLowDateTime)

bool GetInfo(const std::filesystem::path& path, FileInfo* out_info) {
  *out_info = FileInfo{};
  WIN32_FILE_ATTRIBUTE_DATA data = {};
#if defined(REXGLUE_XBOX_UWP)
  if (!GetFileAttributesExFromAppW(path.c_str(), GetFileExInfoStandard, &data)) {
#else
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
#endif
    return false;
  }
  if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
    out_info->type = FileInfo::Type::kDirectory;
    out_info->total_size = 0;
  } else {
    out_info->type = FileInfo::Type::kFile;
    out_info->total_size = (data.nFileSizeHigh * (size_t(MAXDWORD) + 1)) + data.nFileSizeLow;
  }
  out_info->path = path.parent_path();
  out_info->name = path.filename();
  out_info->create_timestamp = COMBINE_TIME(data.ftCreationTime);
  out_info->access_timestamp = COMBINE_TIME(data.ftLastAccessTime);
  out_info->write_timestamp = COMBINE_TIME(data.ftLastWriteTime);
  return true;
}

std::vector<FileInfo> ListFiles(const std::filesystem::path& path) {
  std::vector<FileInfo> result;

  WIN32_FIND_DATAW ffd;
#if defined(REXGLUE_XBOX_UWP)
  HANDLE handle = FindFirstFileExFromAppW((path / "*").c_str(), FindExInfoBasic, &ffd,
                                          FindExSearchNameMatch, nullptr, 0);
#else
  HANDLE handle = FindFirstFileW((path / "*").c_str(), &ffd);
#endif
  if (handle == INVALID_HANDLE_VALUE) {
    return result;
  }
  do {
    if (std::wcscmp(ffd.cFileName, L".") == 0 || std::wcscmp(ffd.cFileName, L"..") == 0) {
      continue;
    }
    FileInfo info;
    if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      info.type = FileInfo::Type::kDirectory;
      info.total_size = 0;
    } else {
      info.type = FileInfo::Type::kFile;
      info.total_size = (ffd.nFileSizeHigh * (size_t(MAXDWORD) + 1)) + ffd.nFileSizeLow;
    }
    info.path = path;
    info.name = ffd.cFileName;
    info.create_timestamp = COMBINE_TIME(ffd.ftCreationTime);
    info.access_timestamp = COMBINE_TIME(ffd.ftLastAccessTime);
    info.write_timestamp = COMBINE_TIME(ffd.ftLastWriteTime);
    result.push_back(info);
  } while (FindNextFileW(handle, &ffd) != 0);
  FindClose(handle);
  SetLastError(ERROR_SUCCESS);

  return result;
}

}  // namespace filesystem
}  // namespace rex
