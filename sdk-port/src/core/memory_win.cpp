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

#include "platform_win.h"

#include <algorithm>
#include <atomic>

#include <rex/memory/utils.h>
#include <rex/logging/macros.h>

#if WINAPI_FAMILY_PARTITION(WINAPI_PARTITION_DESKTOP | WINAPI_PARTITION_SYSTEM | \
                            WINAPI_PARTITION_GAMES)
#define REX_BASE_MEMORY_WIN_USE_DESKTOP_FUNCTIONS
#endif

namespace rex {
namespace memory {

#if defined(REXGLUE_XBOX_UWP) && !defined(REX_BASE_MEMORY_WIN_USE_DESKTOP_FUNCTIONS)
namespace {
// The released Xenia Canary UWP 1.1.5a AppContainer imports these classic
// entry points from kernel32. Resolve them without changing this module's
// API family, and retain the FromApp implementations when unavailable.
using ClassicMapViewOfFileExFn =
    LPVOID(WINAPI*)(HANDLE, DWORD, DWORD, DWORD, SIZE_T, LPVOID);
using ClassicVirtualAllocFn = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD);

FARPROC ResolveClassicUwpMemoryFunction(const char* name) {
  constexpr const wchar_t* module_names[] = {L"kernel32.dll", L"KernelBase.dll"};
  for (const wchar_t* module_name : module_names) {
    if (auto module = GetModuleHandleW(module_name)) {
      if (auto function = GetProcAddress(module, name)) return function;
    }
  }
  return nullptr;
}

bool CanRetryClassicUwpAllocation(DWORD error) {
  switch (error) {
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
    case ERROR_COMMITMENT_LIMIT:
    case ERROR_NO_SYSTEM_RESOURCES:
    case ERROR_PAGEFILE_QUOTA:
    case ERROR_NOT_ENOUGH_QUOTA:
    case ERROR_INVALID_PARAMETER:
    case ERROR_NOT_SUPPORTED:
    case ERROR_CALL_NOT_IMPLEMENTED:
      return true;
    default:
      return false;
  }
}

// Guest physical memory is backed by several smaller sections on Xbox, so one
// guest range may cover adjacent views. VirtualAlloc(MEM_COMMIT) and
// VirtualProtect reject ranges spanning allocations with ERROR_INVALID_ADDRESS;
// apply the operation to each allocation in turn. Returns false without calling
// the operation when the range lies inside a single allocation.
template <typename Operation>
bool ForEachUwpAllocationSpan(void* base_address, size_t length, bool* handled,
                              Operation&& operation) {
  *handled = false;
  auto cursor = reinterpret_cast<uintptr_t>(base_address);
  const auto end = cursor + length;
  MEMORY_BASIC_INFORMATION first{};
  if (!VirtualQuery(base_address, &first, sizeof(first))) return false;
  bool spans_allocations = false;
  for (auto probe = reinterpret_cast<uintptr_t>(first.BaseAddress) + first.RegionSize;
       probe < end;) {
    MEMORY_BASIC_INFORMATION next{};
    if (!VirtualQuery(reinterpret_cast<void*>(probe), &next, sizeof(next))) return false;
    if (next.AllocationBase != first.AllocationBase) {
      spans_allocations = true;
      break;
    }
    probe = reinterpret_cast<uintptr_t>(next.BaseAddress) + next.RegionSize;
  }
  if (!spans_allocations) return false;
  *handled = true;
  while (cursor < end) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(reinterpret_cast<void*>(cursor), &info, sizeof(info))) return false;
    auto span_end = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
    // Merge following regions of the same allocation into one call.
    while (span_end < end) {
      MEMORY_BASIC_INFORMATION next{};
      if (!VirtualQuery(reinterpret_cast<void*>(span_end), &next, sizeof(next)) ||
          next.AllocationBase != info.AllocationBase || next.State == MEM_FREE) {
        break;
      }
      span_end = reinterpret_cast<uintptr_t>(next.BaseAddress) + next.RegionSize;
    }
    span_end = std::min(span_end, end);
    if (span_end <= cursor ||
        !operation(reinterpret_cast<void*>(cursor), size_t(span_end - cursor))) {
      return false;
    }
    cursor = span_end;
  }
  return true;
}
}  // namespace
#endif

size_t page_size() {
  static size_t value = 0;
  if (!value) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    value = si.dwPageSize;
  }
  return value;
}

size_t allocation_granularity() {
  static size_t value = 0;
  if (!value) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    value = si.dwAllocationGranularity;
  }
  return value;
}

DWORD ToWin32ProtectFlags(PageAccess access) {
  switch (access) {
    case PageAccess::kNoAccess:
      return PAGE_NOACCESS;
    case PageAccess::kReadOnly:
      return PAGE_READONLY;
    case PageAccess::kReadWrite:
      return PAGE_READWRITE;
    case PageAccess::kExecuteReadOnly:
      return PAGE_EXECUTE_READ;
    case PageAccess::kExecuteReadWrite:
      return PAGE_EXECUTE_READWRITE;
    default:
      assert_unhandled_case(access);
      return PAGE_NOACCESS;
  }
}

PageAccess ToXeniaProtectFlags(DWORD access) {
  if (access & PAGE_GUARD) {
    // Strip the page guard flag for now...
    access &= ~PAGE_GUARD;
  }

  switch (access) {
    case PAGE_NOACCESS:
      return PageAccess::kNoAccess;
    case PAGE_READONLY:
      return PageAccess::kReadOnly;
    case PAGE_READWRITE:
      return PageAccess::kReadWrite;
    case PAGE_EXECUTE_READ:
      return PageAccess::kExecuteReadOnly;
    case PAGE_EXECUTE_READWRITE:
      return PageAccess::kExecuteReadWrite;
    default:
      return PageAccess::kNoAccess;
  }
}

bool IsWritableExecutableMemorySupported() {
#ifdef REX_BASE_MEMORY_WIN_USE_DESKTOP_FUNCTIONS
  return true;
#else
  // To test FromApp functions on desktop, undefine
  // REX_BASE_MEMORY_WIN_USE_DESKTOP_FUNCTIONS and link to WindowsApp.lib.
  return false;
#endif
}

void* AllocFixed(void* base_address, size_t length, AllocationType allocation_type,
                 PageAccess access) {
  DWORD alloc_type = 0;
  switch (allocation_type) {
    case AllocationType::kReserve:
      alloc_type = MEM_RESERVE;
      break;
    case AllocationType::kCommit:
      alloc_type = MEM_COMMIT;
      break;
    case AllocationType::kReserveCommit:
      alloc_type = MEM_RESERVE | MEM_COMMIT;
      break;
    default:
      assert_unhandled_case(allocation_type);
      break;
  }
  DWORD protect = ToWin32ProtectFlags(access);
#ifdef REX_BASE_MEMORY_WIN_USE_DESKTOP_FUNCTIONS
  return VirtualAlloc(base_address, length, alloc_type, protect);
#else
  void* allocation =
      VirtualAllocFromApp(base_address, length, ULONG(alloc_type), ULONG(protect));
#if defined(REXGLUE_XBOX_UWP)
  if (allocation) return allocation;
  const DWORD from_app_error = GetLastError();
  if (from_app_error == ERROR_INVALID_ADDRESS && base_address && alloc_type == MEM_COMMIT) {
    bool split = false;
    const bool committed = ForEachUwpAllocationSpan(
        base_address, length, &split, [&](void* span, size_t span_length) {
          return AllocFixed(span, span_length, allocation_type, access) == span;
        });
    if (split) {
      if (committed) return base_address;
      return nullptr;  // The failing span preserved its own error.
    }
    SetLastError(from_app_error);
  }
  // Keep UWP executable-memory policy unchanged. The compatibility path is
  // for ordinary guest data allocations, not executable protection requests.
  if (access == PageAccess::kExecuteReadOnly || access == PageAccess::kExecuteReadWrite ||
      !alloc_type || !CanRetryClassicUwpAllocation(from_app_error)) {
    SetLastError(from_app_error);
    return nullptr;
  }
  static const auto classic_allocate = reinterpret_cast<ClassicVirtualAllocFn>(
      ResolveClassicUwpMemoryFunction("VirtualAlloc"));
  if (!classic_allocate) {
    static std::atomic_flag unavailable_logged = ATOMIC_FLAG_INIT;
    if (!unavailable_logged.test_and_set(std::memory_order_relaxed)) {
      REXSYS_WARN("UWP allocation compatibility unavailable: VirtualAlloc was not exported; "
                   "preserving FromApp OS error={}", from_app_error);
    }
    SetLastError(from_app_error);
    return nullptr;
  }
  allocation = classic_allocate(base_address, length, alloc_type, protect);
  if (allocation) {
    // Precommitting the physical pool uses thousands of small allocations.
    // Record the strategy once, rather than emit one line for every chunk.
    static std::atomic_flag compatibility_logged = ATOMIC_FLAG_INIT;
    if (!compatibility_logged.test_and_set(std::memory_order_relaxed)) {
      REXSYS_INFO("UWP allocation compatibility succeeded: strategy=VirtualAlloc "
                   "base={:016X} bytes={:X} allocation_type={:X} protect={:X}; "
                   "FromApp OS error={}", reinterpret_cast<uintptr_t>(allocation), length,
                   alloc_type, protect, from_app_error);
    }
    return allocation;
  }
  const DWORD classic_error = GetLastError();
  REXSYS_ERROR("UWP allocation compatibility failed: strategy=VirtualAlloc "
                "base={:016X} bytes={:X} allocation_type={:X} protect={:X} OS error={}; "
                "FromApp OS error={}", reinterpret_cast<uintptr_t>(base_address), length,
                alloc_type, protect, classic_error, from_app_error);
  // An unsupported optional compatibility entry point must not mask the
  // original allocation failure. Otherwise report its actionable failure.
  SetLastError(!classic_error || classic_error == ERROR_NOT_SUPPORTED ||
                       classic_error == ERROR_CALL_NOT_IMPLEMENTED
                   ? from_app_error
                   : classic_error);
#endif
  return allocation;
#endif
}

bool DeallocFixed(void* base_address, size_t length, DeallocationType deallocation_type) {
  DWORD free_type = 0;
  switch (deallocation_type) {
    case DeallocationType::kRelease:
      free_type = MEM_RELEASE;
      length = 0;
      break;
    case DeallocationType::kDecommit:
      free_type = MEM_DECOMMIT;
      break;
    default:
      assert_unhandled_case(deallocation_type);
      break;
  }
  return VirtualFree(base_address, length, free_type) ? true : false;
}

bool Protect(void* base_address, size_t length, PageAccess access, PageAccess* out_old_access) {
  if (out_old_access) {
    *out_old_access = PageAccess::kNoAccess;
  }
  DWORD new_protect = ToWin32ProtectFlags(access);
#ifdef REX_BASE_MEMORY_WIN_USE_DESKTOP_FUNCTIONS
  DWORD old_protect = 0;
  BOOL result = VirtualProtect(base_address, length, new_protect, &old_protect);
#else
  ULONG old_protect = 0;
  BOOL result = VirtualProtectFromApp(base_address, length, ULONG(new_protect), &old_protect);
#if defined(REXGLUE_XBOX_UWP)
  if (!result && GetLastError() == ERROR_INVALID_ADDRESS) {
    bool split = false;
    bool first_span = true;
    const bool protected_all = ForEachUwpAllocationSpan(
        base_address, length, &split, [&](void* span, size_t span_length) {
          ULONG span_old_protect = 0;
          if (!VirtualProtectFromApp(span, span_length, ULONG(new_protect), &span_old_protect)) {
            return false;
          }
          if (first_span) old_protect = span_old_protect;
          first_span = false;
          return true;
        });
    if (split) {
      result = protected_all ? TRUE : FALSE;
    } else {
      SetLastError(ERROR_INVALID_ADDRESS);
    }
  }
#endif
#endif
  if (!result) {
    return false;
  }
  if (out_old_access) {
    *out_old_access = ToXeniaProtectFlags(DWORD(old_protect));
  }
  return true;
}

bool QueryProtect(void* base_address, size_t& length, PageAccess& access_out) {
  access_out = PageAccess::kNoAccess;

  MEMORY_BASIC_INFORMATION info;
  ZeroMemory(&info, sizeof(info));

  SIZE_T result = VirtualQuery(base_address, &info, sizeof(info));
  if (!result) {
    return false;
  }

  length = info.RegionSize;
  // Reserved/free pages have Protect == 0, which is not a valid protection
  // enum. Treat them as inaccessible so the MMIO handler can commit a reserved
  // canonical physical page rather than asserting while querying its state.
  if (info.State == MEM_COMMIT) {
    access_out = ToXeniaProtectFlags(info.Protect);
  }
  return true;
}

uint32_t LastOsError() { return static_cast<uint32_t>(GetLastError()); }

FileMappingHandle CreateFileMappingHandle(const std::filesystem::path& path, size_t length,
                                          PageAccess access, bool commit) {
  DWORD protect = ToWin32ProtectFlags(access) | (commit ? SEC_COMMIT : SEC_RESERVE);
  auto full_path = "Local" / path;
#ifdef REX_BASE_MEMORY_WIN_USE_DESKTOP_FUNCTIONS
  HANDLE h =
      CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, protect, static_cast<DWORD>(length >> 32),
                         static_cast<DWORD>(length), full_path.c_str());
#else
  HANDLE h = CreateFileMappingFromApp(INVALID_HANDLE_VALUE, nullptr, ULONG(protect),
                                      ULONG64(length), full_path.c_str());
#endif
  if (!h) {
    return kFileMappingHandleInvalid;
  }
  return reinterpret_cast<FileMappingHandle>(h);
}

void CloseFileMappingHandle(FileMappingHandle handle, const std::filesystem::path& path) {
  CloseHandle(reinterpret_cast<HANDLE>(handle));
}

void* MapFileView(FileMappingHandle handle, void* base_address, size_t length, PageAccess access,
                  size_t file_offset) {
#ifdef REX_BASE_MEMORY_WIN_USE_DESKTOP_FUNCTIONS
  DWORD target_address_low = static_cast<DWORD>(file_offset);
  DWORD target_address_high = static_cast<DWORD>(file_offset >> 32);
  DWORD file_access = 0;
  switch (access) {
    case PageAccess::kReadOnly:
      file_access = FILE_MAP_READ;
      break;
    case PageAccess::kReadWrite:
      file_access = FILE_MAP_ALL_ACCESS;
      break;
    case PageAccess::kExecuteReadOnly:
      file_access = FILE_MAP_READ | FILE_MAP_EXECUTE;
      break;
    case PageAccess::kExecuteReadWrite:
      file_access = FILE_MAP_ALL_ACCESS | FILE_MAP_EXECUTE;
      break;
    case PageAccess::kNoAccess:
    default:
      assert_unhandled_case(access);
      return nullptr;
  }
  return MapViewOfFileEx(reinterpret_cast<HANDLE>(handle), file_access, target_address_high,
                         target_address_low, length, base_address);
#else
  // VirtualAlloc2FromApp and MapViewOfFile3FromApp were added in 10.0.17134.0.
  // https://docs.microsoft.com/en-us/uwp/win32-and-com/win32-apis
  HANDLE process = GetCurrentProcess();
  const auto protection = ULONG(ToWin32ProtectFlags(access));

#if defined(REXGLUE_XBOX_UWP)
  static const auto classic_map = reinterpret_cast<ClassicMapViewOfFileExFn>(
      ResolveClassicUwpMemoryFunction("MapViewOfFileEx"));
  if (classic_map) {
    DWORD file_access = 0;
    switch (access) {
      case PageAccess::kReadOnly:
        file_access = FILE_MAP_READ;
        break;
      case PageAccess::kReadWrite:
        file_access = FILE_MAP_WRITE;
        break;
      case PageAccess::kExecuteReadOnly:
        file_access = FILE_MAP_READ | FILE_MAP_EXECUTE;
        break;
      case PageAccess::kExecuteReadWrite:
        file_access = FILE_MAP_WRITE | FILE_MAP_EXECUTE;
        break;
      default:
        break;
    }
    // PAGE_NOACCESS is not a section-view access mode. Leave such requests
    // with the existing FromApp implementation and its normal error path.
    if (file_access) {
      void* classic_view = classic_map(
          reinterpret_cast<HANDLE>(handle), file_access,
          static_cast<DWORD>(file_offset >> 32), static_cast<DWORD>(file_offset), length,
          base_address);
      if (classic_view && (!base_address || classic_view == base_address)) {
        REXSYS_INFO("UWP section view mapped: strategy=MapViewOfFileEx base={:016X} "
                     "bytes={:X} section_offset={:X} access={:X}",
                     reinterpret_cast<uintptr_t>(classic_view), length, file_offset, file_access);
        return classic_view;
      }
      const DWORD classic_error = classic_view ? ERROR_INVALID_ADDRESS : GetLastError();
      if (classic_view) {
        REXSYS_ERROR("UWP section view address mismatch: strategy=MapViewOfFileEx "
                      "requested={:016X} actual={:016X} bytes={:X}",
                      reinterpret_cast<uintptr_t>(base_address),
                      reinterpret_cast<uintptr_t>(classic_view), length);
        if (!UnmapViewOfFile(classic_view)) {
          const DWORD cleanup_error = GetLastError();
          REXSYS_ERROR("UWP unexpected section view cleanup failed: "
                        "strategy=MapViewOfFileEx base={:016X} OS error={}",
                        reinterpret_cast<uintptr_t>(classic_view), cleanup_error);
          SetLastError(ERROR_INVALID_ADDRESS);
          return nullptr;
        }
      }
      REXSYS_WARN("UWP MapViewOfFileEx failed: base={:016X} bytes={:X} "
                   "section_offset={:X} access={:X} OS error={}; trying FromApp mapping",
                   reinterpret_cast<uintptr_t>(base_address), length, file_offset, file_access,
                   classic_error);
    }
  } else {
    static std::atomic_flag unavailable_logged = ATOMIC_FLAG_INIT;
    if (!unavailable_logged.test_and_set(std::memory_order_relaxed)) {
      REXSYS_WARN("UWP section-view compatibility unavailable: MapViewOfFileEx was not "
                   "exported; using FromApp mapping");
    }
  }
#endif

  // A fixed-address section view does not require a placeholder. Prefer this
  // operation on Xbox, where replacing a placeholder with a committed section
  // may fail even after the placeholder itself was reserved successfully. Both
  // strategies map the same section and offset, preserving physical aliases.
  void* mapping = MapViewOfFile3FromApp(reinterpret_cast<HANDLE>(handle), process, base_address,
                                      ULONG64(file_offset), length, 0, protection, nullptr, 0);
  if (mapping) {
    if (!base_address || mapping == base_address) {
      REXSYS_INFO("UWP section view mapped: strategy=direct base={:016X} bytes={:X} "
                  "section_offset={:X} protect={:X}",
                  reinterpret_cast<uintptr_t>(mapping), length, file_offset, protection);
      return mapping;
    }
    REXSYS_ERROR("UWP section view address mismatch: strategy=direct requested={:016X} "
                 "actual={:016X} bytes={:X}",
                 reinterpret_cast<uintptr_t>(base_address), reinterpret_cast<uintptr_t>(mapping),
                 length);
    if (!UnmapViewOfFile(mapping)) {
      const DWORD cleanup_error = GetLastError();
      REXSYS_ERROR("UWP unexpected section view cleanup failed: strategy=direct base={:016X} "
                   "OS error={}",
                   reinterpret_cast<uintptr_t>(mapping), cleanup_error);
      SetLastError(ERROR_INVALID_ADDRESS);
      return nullptr;
    }
    SetLastError(ERROR_INVALID_ADDRESS);
  }
  const DWORD direct_error = GetLastError();
  // Some FromApp implementations reject the optional direct strategy with
  // ERROR_INVALID_PARAMETER even for an aligned, otherwise valid fixed view.
  // In that case the placeholder attempt supplies the actionable failure
  // (for example invalid handle, address conflict, or commitment shortage).
  const auto mapping_error = [direct_error](DWORD placeholder_error) {
    return direct_error == ERROR_INVALID_PARAMETER || direct_error == ERROR_NOT_SUPPORTED ||
                   direct_error == ERROR_CALL_NOT_IMPLEMENTED
               ? placeholder_error
               : direct_error;
  };
  REXSYS_WARN("UWP MapViewOfFile3FromApp failed: strategy=direct base={:016X} bytes={:X} "
              "section_offset={:X} protect={:X} OS error={}; trying placeholder replacement",
              reinterpret_cast<uintptr_t>(base_address), length, file_offset, protection,
              direct_error);

  void* placeholder =
      VirtualAlloc2FromApp(process, base_address, length, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                           PAGE_NOACCESS, nullptr, 0);
  if (!placeholder) {
    const DWORD error = GetLastError();
    REXSYS_ERROR("UWP VirtualAlloc2FromApp failed: strategy=placeholder base={:016X} "
                 "bytes={:X} OS error={}; direct OS error={}",
                 reinterpret_cast<uintptr_t>(base_address), length, error, direct_error);
    SetLastError(mapping_error(error));
    return nullptr;
  }
  const auto release_placeholder = [placeholder, length]() {
    // MEM_RELEASE must use zero size, including for a placeholder. A nonzero
    // size leaks the reservation and makes the next startup fail with error 487.
    if (!VirtualFree(placeholder, 0, MEM_RELEASE)) {
      const DWORD cleanup_error = GetLastError();
      REXSYS_ERROR("UWP placeholder cleanup failed: base={:016X} bytes={:X} OS error={}",
                   reinterpret_cast<uintptr_t>(placeholder), length, cleanup_error);
    }
  };
  if (base_address && placeholder != base_address) {
    REXSYS_ERROR("UWP placeholder address mismatch: requested={:016X} actual={:016X} bytes={:X}",
                 reinterpret_cast<uintptr_t>(base_address),
                 reinterpret_cast<uintptr_t>(placeholder), length);
    release_placeholder();
    SetLastError(mapping_error(ERROR_INVALID_ADDRESS));
    return nullptr;
  }
  mapping = MapViewOfFile3FromApp(reinterpret_cast<HANDLE>(handle), process, placeholder,
                                ULONG64(file_offset), length, MEM_REPLACE_PLACEHOLDER,
                                protection, nullptr, 0);
  if (!mapping) {
    const DWORD error = GetLastError();
    REXSYS_ERROR(
        "UWP MapViewOfFile3FromApp failed: strategy=placeholder base={:016X} bytes={:X} "
        "section_offset={:X} protect={:X} OS error={}; direct OS error={}",
        reinterpret_cast<uintptr_t>(placeholder), length, file_offset, protection, error,
        direct_error);
    release_placeholder();
    // Preserve the actionable mapping failure rather than a cleanup/logging
    // error or an unsupported optional direct strategy.
    SetLastError(mapping_error(error));
    return nullptr;
  }
  if (mapping != placeholder) {
    REXSYS_ERROR("UWP section view address mismatch: strategy=placeholder requested={:016X} "
                 "actual={:016X} bytes={:X}",
                 reinterpret_cast<uintptr_t>(placeholder), reinterpret_cast<uintptr_t>(mapping),
                 length);
    if (!UnmapViewOfFile(mapping)) {
      const DWORD cleanup_error = GetLastError();
      REXSYS_ERROR("UWP unexpected section view cleanup failed: strategy=placeholder "
                   "base={:016X} OS error={}",
                   reinterpret_cast<uintptr_t>(mapping), cleanup_error);
    }
    release_placeholder();
    SetLastError(mapping_error(ERROR_INVALID_ADDRESS));
    return nullptr;
  }
  REXSYS_INFO("UWP section view mapped: strategy=placeholder base={:016X} bytes={:X} "
              "section_offset={:X} protect={:X}; direct OS error={}",
              reinterpret_cast<uintptr_t>(mapping), length, file_offset, protection, direct_error);
  return mapping;
#endif
}

bool UnmapFileView(FileMappingHandle handle, void* base_address, size_t length) {
  return UnmapViewOfFile(base_address) ? true : false;
}

}  // namespace memory
}  // namespace rex
