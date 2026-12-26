#include <rex/ui/windowed_app_context_uwp.h>

#include <chrono>
#include <cstdlib>

#include <rex/logging.h>

#include "uwp_main_loop_internal.h"

namespace rex::ui {

UWPWindowedAppContext::UWPWindowedAppContext(
    winrt::Windows::UI::Core::CoreWindow const& window)
    : window_(window), dispatcher_(window.Dispatcher()) {}

UWPWindowedAppContext::~UWPWindowedAppContext() {
  alive_->store(false);
  ExecutePendingFunctionsFromUIThread();
}

void UWPWindowedAppContext::NotifyUILoopOfPendingFunctions() {
  using namespace winrt::Windows::UI::Core;
  auto alive = alive_;
  try {
    // Never wait for this action from a producer: presentation and guest
    // threads are allowed to enqueue work while the UI is handling shutdown.
    dispatcher_.RunAsync(CoreDispatcherPriority::Normal, [this, alive] {
      if (alive->load()) {
        ExecutePendingFunctionsFromUIThread();
      }
    });
  } catch (winrt::hresult_error const& error) {
    REXLOG_ERROR("UWP dispatcher rejected work: {:#x}", uint32_t(error.code().value));
  }
}

void UWPWindowedAppContext::PlatformQuitFromUIThread() {
  // The quit flag is checked after every dispatched event. StopProcessEvents
  // also releases ProcessOneAndAllPending if it is blocked waiting for input.
  dispatcher_.StopProcessEvents();
}

int UWPWindowedAppContext::RunMainMessageLoop() {
  using namespace winrt::Windows::UI::Core;
  using clock = std::chrono::steady_clock;
  // Microsoft's CoreWindow game loop: never block while a frame is wanted
  // (ProcessAllIfPresent), block in ProcessOneAndAllPending only when idle.
  // Launcher frames used to come only from RunAsync callbacks the UI thread
  // posted to itself, and on the console the launcher then stopped drawing
  // until an input event woke the dispatcher.
  const auto start = clock::now();
  auto next_report = start + std::chrono::seconds(1);
  uint32_t paints = 0;
  uint32_t idle_waits = 0;
  while (!HasQuitFromUIThread()) {
    const bool frame_wanted = uwp_internal::HasPendingPaint();
    if (!frame_wanted) ++idle_waits;
    dispatcher_.ProcessEvents(frame_wanted ? CoreProcessEventsOption::ProcessAllIfPresent
                                           : CoreProcessEventsOption::ProcessOneAndAllPending);
    ExecutePendingFunctionsFromUIThread();
    if (HasQuitFromUIThread()) break;
    if (uwp_internal::RunPendingPaint()) ++paints;
    const auto now = clock::now();
    if (now >= next_report && now - start <= std::chrono::seconds(30)) {
      uint32_t presented = 0, skipped = 0;
      uwp_internal::TakePresentCounts(&presented, &skipped);
      bool visible = false;
      try {
        visible = window_.Visible();
      } catch (winrt::hresult_error const&) {
      }
      REXLOG_INFO("UWP main loop v39 heartbeat: paints={} presents={} skipped={} idle_waits={} "
                  "visible={}",
                  paints, presented, skipped, idle_waits, visible);
      paints = 0;
      idle_waits = 0;
      next_report = now + std::chrono::seconds(1);
    }
  }
  return EXIT_SUCCESS;
}

}  // namespace rex::ui
