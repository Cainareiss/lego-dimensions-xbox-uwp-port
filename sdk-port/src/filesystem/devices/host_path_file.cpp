/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <rex/filesystem/devices/host_path_entry.h>
#include <rex/filesystem/devices/host_path_file.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/string.h>

#if REX_PLATFORM_WIN32
#include <windows.h>
#endif

namespace rex::filesystem {

#if REX_PLATFORM_WIN32
namespace {

X_STATUS HostIoErrorStatus(DWORD error) {
  switch (error) {
    case ERROR_HANDLE_EOF:
      return X_STATUS_END_OF_FILE;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
      // NT STATUS_DISK_FULL is not currently named in rex/system/xtypes.h.
      return static_cast<X_STATUS>(0xC000007FL);
    case ERROR_ACCESS_DENIED:
      return X_STATUS_ACCESS_DENIED;
    case ERROR_INVALID_HANDLE:
      return X_STATUS_INVALID_HANDLE;
    case ERROR_INVALID_PARAMETER:
      return X_STATUS_INVALID_PARAMETER;
    default:
      return X_STATUS_UNSUCCESSFUL;
  }
}

}  // namespace
#endif

HostPathFile::HostPathFile(uint32_t file_access, HostPathEntry* entry,
                           std::unique_ptr<rex::filesystem::FileHandle> file_handle)
    : File(file_access, entry), file_handle_(std::move(file_handle)) {}

HostPathFile::~HostPathFile() = default;

void HostPathFile::Destroy() {
  delete this;
}

X_STATUS HostPathFile::ReadSync(std::span<uint8_t> buffer, size_t byte_offset,
                                size_t* out_bytes_read) {
  if (!(file_access_ & (FileAccess::kGenericRead | FileAccess::kFileReadData))) {
    return X_STATUS_ACCESS_DENIED;
  }

  if (file_handle_->Read(byte_offset, buffer.data(), buffer.size(), out_bytes_read)) {
    return X_STATUS_SUCCESS;
  } else {
#if REX_PLATFORM_WIN32
    const DWORD error = GetLastError();
    // Reaching EOF is expected when probing an archive; other I/O errors must
    // not silently masquerade as a short/finished file.
    if (error != ERROR_HANDLE_EOF) {
      REXFS_ERROR("Host read failed: path='{}', offset={}, length={}, error={}",
                  rex::path_to_utf8(file_handle_->path()), byte_offset, buffer.size(), error);
    }
    return HostIoErrorStatus(error);
#else
    return X_STATUS_END_OF_FILE;
#endif
  }
}

X_STATUS HostPathFile::WriteSync(std::span<const uint8_t> buffer, size_t byte_offset,
                                 size_t* out_bytes_written) {
  if (!(file_access_ &
        (FileAccess::kGenericWrite | FileAccess::kFileWriteData | FileAccess::kFileAppendData))) {
    return X_STATUS_ACCESS_DENIED;
  }

  if (file_handle_->Write(byte_offset, buffer.data(), buffer.size(), out_bytes_written)) {
    if (*out_bytes_written != buffer.size()) {
      REXFS_ERROR("Partial host write: path='{}', offset={}, length={}, written={}",
                  rex::path_to_utf8(file_handle_->path()), byte_offset, buffer.size(),
                  *out_bytes_written);
      return X_STATUS_UNSUCCESSFUL;
    }
    return X_STATUS_SUCCESS;
  } else {
#if REX_PLATFORM_WIN32
    const DWORD error = GetLastError();
    REXFS_ERROR("Host write failed: path='{}', offset={}, length={}, error={}",
                rex::path_to_utf8(file_handle_->path()), byte_offset, buffer.size(), error);
    return HostIoErrorStatus(error);
#else
    return X_STATUS_END_OF_FILE;
#endif
  }
}

X_STATUS HostPathFile::SetLength(size_t length) {
  if (!(file_access_ & (FileAccess::kGenericWrite | FileAccess::kFileWriteData))) {
    return X_STATUS_ACCESS_DENIED;
  }

  if (file_handle_->SetLength(length)) {
    return X_STATUS_SUCCESS;
  } else {
#if REX_PLATFORM_WIN32
    const DWORD error = GetLastError();
    REXFS_ERROR("Host resize failed: path='{}', length={}, error={}",
                rex::path_to_utf8(file_handle_->path()), length, error);
    return HostIoErrorStatus(error);
#else
    return X_STATUS_END_OF_FILE;
#endif
  }
}

}  // namespace rex::filesystem
