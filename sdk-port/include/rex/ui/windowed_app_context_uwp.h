#pragma once

#include <atomic>
#include <memory>

#include <winrt/Windows.UI.Core.h>

#include <rex/ui/windowed_app_context.h>

namespace rex::ui {

class UWPWindowedAppContext final : public WindowedAppContext {
 public:
  explicit UWPWindowedAppContext(winrt::Windows::UI::Core::CoreWindow const& window);
  ~UWPWindowedAppContext() override;

  const winrt::Windows::UI::Core::CoreWindow& core_window() const { return window_; }
  int RunMainMessageLoop();

 protected:
  void NotifyUILoopOfPendingFunctions() override;
  void PlatformQuitFromUIThread() override;

 private:
  winrt::Windows::UI::Core::CoreWindow window_{nullptr};
  winrt::Windows::UI::Core::CoreDispatcher dispatcher_{nullptr};
  // A dispatcher callback can remain queued after the context has shut down.
  // Its lifetime token prevents dereferencing the context in that case.
  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
};

}  // namespace rex::ui
