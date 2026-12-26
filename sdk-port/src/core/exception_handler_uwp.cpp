// UWP does not support the desktop minidump path, but it does support a
// process-wide unhandled-exception filter. Keep the host facts in the normal
// runtime log so Xbox/PC package crashes can be diagnosed without a dump.
#include <rex/exception_handler.h>

#include <rex/logging.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <utility>

#include <windows.h>

#include "host_stack_unwind_uwp.h"

namespace rex::arch {

namespace {

ExceptionHandler::CrashReporter crash_reporter = nullptr;
std::mutex handlers_mutex;
std::array<std::pair<ExceptionHandler::Handler, void*>, 8> handlers{};

// UWP exposes SetUnhandledExceptionFilter, but not the desktop vectored-handler
// API. A continuable guest memory fault may be resumed from this filter too.
// SharedMemory relies on this dispatch to clear write watches before retrying
// the CPU store. Logging all such faults as fatal made normal GPU coherence
// accesses terminate the game.
bool DispatchRuntimeException(PEXCEPTION_POINTERS info) {
  const auto* record = info->ExceptionRecord;
  if (record->ExceptionFlags & EXCEPTION_NONCONTINUABLE) return false;
  if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION &&
      record->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION) return false;

  static thread_local bool dispatching = false;
  if (dispatching) return false;
  struct DispatchGuard {
    bool& active;
    explicit DispatchGuard(bool& value) : active(value) { active = true; }
    ~DispatchGuard() { active = false; }
  } guard(dispatching);

  HostThreadContext host{};
  auto* native = info->ContextRecord;
#if REX_ARCH_AMD64
  host.rip = native->Rip;
  host.eflags = native->EFlags;
  std::memcpy(host.int_registers, &native->Rax, sizeof(host.int_registers));
  std::memcpy(host.xmm_registers, &native->Xmm0, sizeof(host.xmm_registers));
#elif REX_ARCH_ARM64
  std::memcpy(host.x, native->X, sizeof(host.x));
  host.sp = native->Sp;
  host.pc = native->Pc;
  host.pstate = native->Cpsr;
  host.fpsr = native->Fpsr;
  host.fpcr = native->Fpcr;
  std::memcpy(host.v, native->V, sizeof(host.v));
#else
  return false;
#endif

  Exception exception;
  if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
    if (record->NumberParameters < 2) return false;
    auto operation = Exception::AccessViolationOperation::kUnknown;
    if (record->ExceptionInformation[0] == 0) {
      operation = Exception::AccessViolationOperation::kRead;
    } else if (record->ExceptionInformation[0] == 1) {
      operation = Exception::AccessViolationOperation::kWrite;
    }
    exception.InitializeAccessViolation(&host, record->ExceptionInformation[1], operation);
  } else {
    exception.InitializeIllegalInstruction(&host);
  }

  decltype(handlers) snapshot;
  {
    std::lock_guard lock(handlers_mutex);
    snapshot = handlers;
  }
  for (const auto& [handler, data] : snapshot) {
    if (!handler) break;
    if (!handler(&exception, data)) continue;
#if REX_ARCH_AMD64
    native->Rip = host.rip;
    native->EFlags = host.eflags;
    for (uint32_t i = 0; i < 16; ++i) {
      if (exception.modified_int_registers() & (uint16_t(1) << i)) {
        (&native->Rax)[i] = host.int_registers[i];
      }
      if (exception.modified_xmm_registers() & (uint16_t(1) << i)) {
        std::memcpy(&native->Xmm0 + i, &host.xmm_registers[i], sizeof(vec128_t));
      }
    }
#elif REX_ARCH_ARM64
    native->Pc = host.pc;
    native->Cpsr = static_cast<DWORD>(host.pstate);
    native->Sp = host.sp;
    native->Fpsr = host.fpsr;
    native->Fpcr = host.fpcr;
    for (uint32_t i = 0; i < 31; ++i) {
      if (exception.modified_x_registers() & (uint32_t(1) << i)) native->X[i] = host.x[i];
    }
    for (uint32_t i = 0; i < 32; ++i) {
      if (exception.modified_v_registers() & (uint32_t(1) << i)) {
        std::memcpy(&native->V[i], &host.v[i], sizeof(vec128_t));
      }
    }
#endif
    static std::atomic<bool> recovery_logged{false};
    if (!recovery_logged.exchange(true, std::memory_order_relaxed)) {
      REXLOG_INFO("UWP runtime exception handled; resuming guest access at host 0x{:016X}",
                  exception.fault_address());
    }
    return true;
  }
  return false;
}

bool RunCrashReporterGuarded(ExceptionHandler::CrashReporter reporter) noexcept {
  if (!reporter) {
    return true;
  }
  __try {
    reporter();
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

void LogHostCodeLocation(const char* label, uintptr_t address) {
  MEMORY_BASIC_INFORMATION region{};
  if (!VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region))) {
    REXLOG_CRITICAL("[FATAL] {} 0x{:016X}: VirtualQuery failed ({})", label,
                    address, GetLastError());
    return;
  }
  wchar_t wide_path[512]{};
  char utf8_path[1024]{};
  if (region.Type == MEM_IMAGE &&
      GetModuleFileNameW(static_cast<HMODULE>(region.AllocationBase), wide_path,
                         DWORD(std::size(wide_path))) &&
      WideCharToMultiByte(CP_UTF8, 0, wide_path, -1, utf8_path,
                          int(std::size(utf8_path)), nullptr, nullptr)) {
    REXLOG_CRITICAL("[FATAL] {} {}+0x{:X}", label, utf8_path,
                    address - reinterpret_cast<uintptr_t>(region.AllocationBase));
  } else {
    REXLOG_CRITICAL("[FATAL] {} 0x{:016X}: region type 0x{:X}", label,
                    address, region.Type);
  }
}

LONG WINAPI UwpLastChanceExceptionFilter(PEXCEPTION_POINTERS info) {
  if (!info || !info->ExceptionRecord || !info->ContextRecord) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  if (DispatchRuntimeException(info)) {
    return EXCEPTION_CONTINUE_EXECUTION;
  }

  const auto* record = info->ExceptionRecord;
  const auto* context = info->ContextRecord;
  REXLOG_CRITICAL("[FATAL] UWP unhandled exception 0x{:08X} at host 0x{:016X}",
                  static_cast<uint32_t>(record->ExceptionCode),
                  reinterpret_cast<uint64_t>(record->ExceptionAddress));
  LogHostCodeLocation("Exception module", reinterpret_cast<uintptr_t>(record->ExceptionAddress));

  if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
      record->NumberParameters >= 2) {
    REXLOG_CRITICAL("[FATAL] Access violation: {} of 0x{:016X}",
                    record->ExceptionInformation[0] ? "write" : "read",
                    static_cast<uint64_t>(record->ExceptionInformation[1]));
  }

#if defined(_M_X64) || defined(__x86_64__)
  REXLOG_CRITICAL(
      "[FATAL] Host registers: RIP={:016X} RSP={:016X} RAX={:016X} RCX={:016X} "
      "RDX={:016X} R8={:016X} R9={:016X} R10={:016X} R11={:016X}",
      context->Rip, context->Rsp, context->Rax, context->Rcx, context->Rdx,
      context->R8, context->R9, context->R10, context->R11);
  // A driver breakpoint may occur several calls below our renderer. Unwind
  // a copy so the log identifies the actual SDK caller without modifying or
  // continuing the exception. Stop at damaged or unavailable unwind metadata.
  CONTEXT unwind_context = *context;
  for (uint32_t frame = 0; frame < 24; ++frame) {
    char label[48]{};
    std::snprintf(label, sizeof(label), "Host stack frame %u", frame);
    LogHostCodeLocation(label, static_cast<uintptr_t>(unwind_context.Rip));
    if (!detail::TryUnwindHostFrame(&unwind_context)) {
      break;
    }
  }
#endif

  if (auto logger = rex::GetLogger()) {
    logger->flush();
  }
  if (crash_reporter && !RunCrashReporterGuarded(crash_reporter)) {
    REXLOG_CRITICAL("[FATAL] Guest crash reporter faulted; skipping its report");
    if (auto logger = rex::GetLogger()) {
      logger->flush();
    }
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

void UwpInvalidParameter(const wchar_t* expression, const wchar_t* function,
                         const wchar_t* file, unsigned int line, uintptr_t) {
  // The default CRT handler fast-fails before the SEH filter can log anything.
  // Match the desktop runtime: report the bad argument and let recoverable CRT
  // calls return their documented error value to the I/O caller.
  OutputDebugStringW(L"ReXGlue UWP: CRT invalid parameter\n");
  try {
    auto narrow = [](const wchar_t* value, char* output, int capacity) {
      if (value && !WideCharToMultiByte(CP_UTF8, 0, value, -1, output, capacity,
                                       nullptr, nullptr)) output[0] = 0;
    };
    char expression_text[512] = "(not supplied)";
    char function_text[256] = "(not supplied)";
    char file_text[512] = "(not supplied)";
    narrow(expression, expression_text, sizeof(expression_text));
    narrow(function, function_text, sizeof(function_text));
    narrow(file, file_text, sizeof(file_text));
    REXLOG_ERROR("[CRT] Invalid parameter: function={} expression={} file={} line={}",
                  function_text, expression_text, file_text, line);
    if (auto logger = rex::GetLogger()) logger->flush();
  } catch (...) {
    // Logging itself may fail when the disk is full. Don't recursively fail
    // inside the CRT error handler.
  }
}

[[noreturn]] void UwpTerminate() {
  try {
    if (auto exception = std::current_exception()) {
      try {
        std::rethrow_exception(exception);
      } catch (const std::exception& error) {
        REXLOG_CRITICAL("[FATAL] Uncaught UWP C++ exception: {}", error.what());
      } catch (...) {
        REXLOG_CRITICAL("[FATAL] Uncaught UWP non-std C++ exception");
      }
    } else {
      REXLOG_CRITICAL("[FATAL] std::terminate called in UWP runtime");
    }
    if (auto logger = rex::GetLogger()) logger->flush();
    if (crash_reporter) RunCrashReporterGuarded(crash_reporter);
  } catch (...) {
    OutputDebugStringW(L"ReXGlue UWP: unable to persist fatal CRT report\n");
  }
  std::abort();
}

const bool kLastChanceFilterInstalled = [] {
  SetUnhandledExceptionFilter(UwpLastChanceExceptionFilter);
  _set_invalid_parameter_handler(UwpInvalidParameter);
  std::set_terminate(UwpTerminate);
  return true;
}();

}  // namespace

void ExceptionHandler::Install(Handler handler, void* data) {
  assert_not_null(handler);
  {
    std::lock_guard lock(handlers_mutex);
    bool installed = false;
    for (auto& entry : handlers) {
      if (!entry.first) {
        entry = {handler, data};
        installed = true;
        break;
      }
    }
    assert_true(installed);
  }
  // Some Windows components may replace the filter while initializing. Apply
  // it again once the emulated runtime is ready.
  SetUnhandledExceptionFilter(UwpLastChanceExceptionFilter);
}

void ExceptionHandler::Uninstall(Handler handler, void* data) {
  std::lock_guard lock(handlers_mutex);
  for (size_t i = 0; i < handlers.size(); ++i) {
    if (handlers[i] != std::pair{handler, data}) continue;
    for (size_t j = i; j + 1 < handlers.size(); ++j) handlers[j] = handlers[j + 1];
    handlers.back() = {};
    break;
  }
}

void ExceptionHandler::SetCrashReporter(CrashReporter reporter) {
  crash_reporter = reporter;
}

bool ExceptionHandler::WriteDump(const char*) { return false; }

}  // namespace rex::arch
