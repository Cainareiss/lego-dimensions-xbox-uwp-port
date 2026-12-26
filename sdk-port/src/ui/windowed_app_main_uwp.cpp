// Native AppContainer entry point. This path deliberately does not initialize
// SDL's Win32 video driver: the Xbox shell supplies a CoreWindow via WinRT.
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <exception>
#include <map>
#include <memory>
#include <string>

#include <windows.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.ApplicationModel.Activation.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.UI.Core.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/system/xmemory.h>
#include <rex/ui/windowed_app.h>
#include <rex/ui/windowed_app_context_uwp.h>

namespace {

std::atomic<bool> g_log_ready{false};
std::atomic<uint32_t> g_back_requests{0};

class FrameworkView
    : public winrt::implements<FrameworkView,
                               winrt::Windows::ApplicationModel::Core::IFrameworkViewSource,
                               winrt::Windows::ApplicationModel::Core::IFrameworkView> {
 public:
  winrt::Windows::ApplicationModel::Core::IFrameworkView CreateView() { return *this; }

  void Initialize(winrt::Windows::ApplicationModel::Core::CoreApplicationView const& view) {
    activation_revoker_ = view.Activated(winrt::auto_revoke,
        [this](auto const&, auto const&) {
          activated_ = true;
          window_.Activate();
        });
  }

  void SetWindow(winrt::Windows::UI::Core::CoreWindow const& window) {
    window_ = window;
    window_.PointerCursor(nullptr);
    // On Xbox every unhandled B press raises BackRequested, and an unhandled
    // back request suspends the app and returns to Dev Home. The game and the
    // launcher read B through XInput, so the shell never gets it.
    back_revoker_ =
        winrt::Windows::UI::Core::SystemNavigationManager::GetForCurrentView().BackRequested(
            winrt::auto_revoke,
            [](auto const&, winrt::Windows::UI::Core::BackRequestedEventArgs const& args) {
              args.Handled(true);
              const uint32_t count = g_back_requests.fetch_add(1) + 1;
              if (g_log_ready.load() && (count <= 5 || count % 50 == 0)) {
                REXLOG_INFO("UWP BackRequested #{} handled", count);
              }
            });
    using winrt::Windows::ApplicationModel::Core::CoreApplication;
    suspending_token_ = CoreApplication::Suspending([](auto const&, auto const&) {
      if (g_log_ready.load()) {
        REXLOG_WARN("UWP lifecycle: Suspending");
      }
    });
    resuming_token_ = CoreApplication::Resuming([](auto const&, auto const&) {
      if (g_log_ready.load()) {
        REXLOG_WARN("UWP lifecycle: Resuming");
      }
    });
  }

  void Load(winrt::hstring const&) {}

  void Run() {
    using namespace winrt::Windows::UI::Core;
    // Deliver the shell's activation before creating the graphics/runtime UI.
    while (!activated_) {
      window_.Dispatcher().ProcessEvents(CoreProcessEventsOption::ProcessOneAndAllPending);
    }

    char name[] = "legodimensions";
    char* argv[] = {name};
    rex::cvar::Init(1, argv);
    rex::cvar::ApplyEnvironment();
    rex::InitLoggingEarly();
    g_log_ready.store(true);
    REXLOG_INFO("Xbox UWP activation received; starting CoreWindow runtime host");
    // Recompiled code bakes in the physical memory layout; importing this also
    // keeps the exe from loading next to a runtime without it.
    if (rex::memory::UwpPhysicalLayoutVersion() != rex::memory::kUwpPhysicalLayoutVersion) {
      REXLOG_ERROR("Runtime physical memory layout {} does not match the exe's layout {}",
                   rex::memory::UwpPhysicalLayoutVersion(),
                   rex::memory::kUwpPhysicalLayoutVersion);
      return;
    }

    rex::ui::UWPWindowedAppContext context(window_);
    auto app = rex::ui::GetWindowedAppCreator()(context);
    app->SetParsedArguments({});
    try {
      if (app->OnInitialize()) {
        // CoreWindow was activated as soon as the shell delivered launch, while
        // the UWP splash screen was still covering the view. Activate again
        // after the app has created its window, swap chain, and initial UI so
        // the shell transitions from the splash image to the rendered view.
        REXLOG_INFO("UWP host: activating CoreWindow after app initialization");
        window_.Activate();
        context.RunMainMessageLoop();
      } else {
        REXLOG_ERROR("UWP application initialization returned failure");
      }
    } catch (winrt::hresult_error const& error) {
      REXLOG_ERROR("UWP application failed: {:#x} {}", uint32_t(error.code().value),
                   winrt::to_string(error.message()));
    } catch (std::exception const& error) {
      REXLOG_ERROR("UWP application exception: {}", error.what());
    }
    app->InvokeOnDestroy();
  }

  void Uninitialize() {
    activation_revoker_.revoke();
    back_revoker_.revoke();
    using winrt::Windows::ApplicationModel::Core::CoreApplication;
    CoreApplication::Suspending(suspending_token_);
    CoreApplication::Resuming(resuming_token_);
  }

 private:
  bool activated_ = false;
  winrt::Windows::UI::Core::CoreWindow window_{nullptr};
  winrt::Windows::ApplicationModel::Core::CoreApplicationView::Activated_revoker
      activation_revoker_;
  winrt::Windows::UI::Core::SystemNavigationManager::BackRequested_revoker back_revoker_;
  winrt::event_token suspending_token_{};
  winrt::event_token resuming_token_{};
};

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
  winrt::init_apartment(winrt::apartment_type::multi_threaded);
  try {
    winrt::Windows::ApplicationModel::Core::CoreApplication::Run(winrt::make<FrameworkView>());
    return EXIT_SUCCESS;
  } catch (winrt::hresult_error const& error) {
    OutputDebugStringW(error.message().c_str());
    return EXIT_FAILURE;
  }
}
