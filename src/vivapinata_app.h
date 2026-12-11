// vivapinata_app.h - ReXApp lifecycle for Viva Pinata (2006, 4D5307F2)
//
// Lifecycle (rex/rex_app.h):
//   SetupEnvironment   OnConfigurePaths -> config TOML -> logging -> OnPostInitLogging
//   SetupPresentation  OnPreSetup(RuntimeConfig&) -> window/ImGui (OnConfigureFonts)
//                      -> OnCreateDialogs
//   OnFinalizePaths    launcher (src/launcher.h); runtime is built after PLAY
//   ConstructRuntime   OnLoadXexImage -> LoadXexImage -> OnPostLoadXexImage -> OnPostSetup
//   LaunchModule       OnPreLaunchModule -> OnPostLaunchModule(XThread*) -> OnGuestThreadExit
//   OnShutdown
#pragma once

#include <cstdlib>
#include <memory>

#include <rex/cvar.h>
#include <rex/input/flags.h>
#include <rex/input/input_system.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/rex_app.h>
#include <rex/runtime.h>
#include <rex/system/gpu_plugin.h>

#include "debug_tools.h"
#include "game_cvars.h"
#include "game_timing.h"
#include "launcher.h"
#include "shader_seed/shader_seed.h"
#include "utils.h"
#include "vp_tools/crash_log.h"
#include "vp_tools/perf_overlay.h"
#include "vp_tools/remote_input.h"
#include "vp_tools/tools_dialog.h"

class VivapinataApp : public rex::ReXApp
{
public:
  using rex::ReXApp::ReXApp;

  static std::unique_ptr<rex::ui::WindowedApp> Create(rex::ui::WindowedAppContext &ctx)
  {
    return std::unique_ptr<VivapinataApp>(new VivapinataApp(ctx, "vivapinata", PPCImageConfig));
  }

  void OnConfigurePaths(rex::PathConfig &paths) override
  {
    // --game_data_root / REX_GAME_DATA_ROOT are read before any config file,
    // so if they were given the path is already non-empty here.
    // game_files/ is the extracted disc: default.xex + Beta\ (Rare's data
    // root: bundles_packages, movie, font, xwavebank...). The SDK mounts it
    // as game: and d:, so guest paths like game:\Beta\... resolve directly.
    if (paths.game_data_root.empty())
    {
      paths.game_data_root = utils::RepoRoot() / "game_files";
    }

    // settings/hardware.toml becomes the SDK's primary config file (also the
    // target of the in-game Settings overlay "Save to config").
    paths.config_path = utils::SettingsDir() / "hardware.toml";

    // First pass: window/input cvars exist already. GPU cvars register later
    // and are picked up by the second pass in OnPostSetup.
    utils::LoadSettingsFiles();
  }

  void OnPreSetup(rex::RuntimeConfig &config) override
  {
    // Before the GPU API is chosen: the old Accurate mode (D3D12 ROV) is Vulkan
    // FSI now. Then the settings files are loaded again: the SDK loads its
    // primary config (settings/hardware.toml) after OnConfigurePaths, which
    // undoes launcher.toml for keys that hardware.toml has too, such as
    // graphics_backend. This also updates the values kept for the GPU cvars,
    // which register with the plugin below.
    vp_launcher::MigrateLegacyRenderMode(utils::SettingsDir() / "launcher.toml");
    utils::LoadSettingsFiles();

    // 0.10 selected a backend here. 0.14 loads the SDL input module on Linux
    // and has no input_backend setting. Windows still uses the older SDK.
#if defined(_WIN32)
    REXCVAR_SET(input_backend, "xinput");
#endif

    std::string backend = REXCVAR_GET(graphics_backend);
    vp_launcher::ActiveBackend() = backend;
    if (backend != "any" && !config.gpu_plugin.empty())
    {
      config.graphics = rex::system::LoadGpuPlugin(config.gpu_plugin, backend);
      if (!config.graphics)
      {
        REXLOG_WARN("graphics_backend '{}' unavailable, falling back to automatic selection",
                    backend);
        vp_launcher::BackendFallback() = true;
      }
    }
  }

  // Pre-commit the physical aliases (0xA0000000 uncached, 0xC0000000,
  // 0xE0000000) so a GPU ring-buffer write through an alias never faults
  // on an uncommitted page (AO2 sub_82A50FF0 incident, KB ERROR_LOOKUP_TABLE).
  // Cheap insurance for a Xenos title; remove if profiling shows RSS pressure.
  static void PrecommitMemoryAliases()
  {
    auto *rt = rex::Runtime::instance();
    uint8_t *base = rt ? rt->virtual_membase() : nullptr;
    if (!base)
    {
      return;
    }

#if defined(_WIN32)
    VirtualAlloc(base + 0xA0000000ull, 0x20000000ull, MEM_COMMIT, PAGE_READWRITE);
    VirtualAlloc(base + 0xC0000000ull, 0x20000000ull, MEM_COMMIT, PAGE_READWRITE);
    VirtualAlloc(base + 0xE0000000ull, 0x1FD00000ull, MEM_COMMIT, PAGE_READWRITE);
#else
    rex::memory::AllocFixed(base + 0xA0000000ull, 0x20000000ull, rex::memory::AllocationType::kCommit, rex::memory::PageAccess::kReadWrite);
    rex::memory::AllocFixed(base + 0xC0000000ull, 0x20000000ull, rex::memory::AllocationType::kCommit, rex::memory::PageAccess::kReadWrite);
    rex::memory::AllocFixed(base + 0xE0000000ull, 0x1FD00000ull, rex::memory::AllocationType::kCommit, rex::memory::PageAccess::kReadWrite);
#endif
    REXLOG_INFO("Pre-committed guest physical aliases (0xA0000000, 0xC0000000, 0xE0000000)");
  }

  // Segoe UI with Cyrillic for the launcher (the SDK font is Latin-1 only).
  void OnConfigureFonts(ImFontAtlas *atlas) override
  {
    vp_launcher::LoadFonts(atlas);
  }

  // Launcher: keep the runtime unbuilt until PLAY, so the GPU settings
  // chosen there (render path, resolution scale) apply to this launch.
  // --vp_show_launcher=false (or unticking it in the launcher) starts directly.
  std::optional<rex::PathConfig> OnFinalizePaths(const rex::PathConfig &defaults,
                                                 std::function<void(rex::PathConfig)> resume) override
  {
    if (!REXCVAR_GET(vp_show_launcher) || !imgui_drawer())
    {
      ApplyGameLanguage(defaults.game_data_root);
      return defaults;
    }
    launcher_ = std::make_unique<vp_launcher::LauncherDialog>(
        imgui_drawer(), immediate_drawer(), utils::RepoRoot(), defaults.game_data_root,
        [this, defaults, resume]() {
          // Called inside the launcher's ImGui frame: leave it first, then drop
          // the dialog and build the runtime.
          app_context().CallInUIThreadDeferred([this, defaults, resume]() {
            launcher_.reset();
            ApplyGameLanguage(defaults.game_data_root);
            resume(defaults);
          });
        },
        [this]() {
          app_context().CallInUIThreadDeferred([this]() {
            if (window())
            {
              window()->RequestClose();
            }
          });
        });
    return std::nullopt;
  }

  void OnPostLoadXexImage() override
  {
    PrecommitMemoryAliases();
    // Byte patches to the loaded image go here (game_patches::* once any
    // address is verified against this XEX).
  }

  // VP Tools menu (src/vp_tools/tools_dialog.h): stays registered and draws
  // nothing until F1 / a Back hold opens it in the game. The performance
  // overlay (src/vp_tools/perf_overlay.h) likewise until F2.
  void OnCreateDialogs(rex::ui::ImGuiDrawer *drawer) override
  {
    tools_ = std::make_unique<vp_tools::ToolsDialog>(drawer, window());
    perf_overlay_ = std::make_unique<vp_tools::PerfOverlay>(drawer, window());
  }

  void OnPostSetup() override
  {
    // Second config pass: GPU-backend cvars (vsync, resolution_scale,
    // render_target_path_d3d12...) are registered by now.
    utils::LoadSettingsFiles();

    // Names the guest code behind a bad guest memory access in the log
    // (the SDK reports only the address).
    vp_tools::CrashLog::Install();

    // No guest pad input while the VP Tools menu is open; otherwise the SDK's
    // usual checks (window focus, ImGui not using the mouse). Same scheme as
    // ReTiP's RetipApp::OnPostSetup.
    if (auto *input = static_cast<rex::input::InputSystem *>(runtime()->input_system()))
    {
      // --vp_tools_remote=<dir>: synthetic pad for unattended lab runs; it
      // ignores the focus check below (src/vp_tools/remote_input.h).
      if (const std::string remote = REXCVAR_GET(vp_tools_remote); !remote.empty())
      {
        auto driver = std::make_unique<vp_tools::RemoteInputDriver>(window(), remote);
        if (XSUCCEEDED(driver->Setup()))
        {
          input->AddDriver(std::move(driver));
        }
      }
      input->SetActiveCallback([this]() {
        if (vp_tools::g_menu_open)
        {
          return false;
        }
        // Wayland often never marks the window focused, which dropped the pad
        // for the whole session. Windows still requires focus.
#if defined(_WIN32)
        if (window() && !window()->HasFocus())
        {
          return false;
        }
#endif
        return !imgui_drawer() || !imgui_drawer()->GetIO().WantCaptureMouse;
      });
    }

    if (REXCVAR_GET(vp_high_res_timer))
    {
      vp_timing::EnableHighResTimer();  // TiP-Recomp: timeBeginPeriod(1)
    }

    if (REXCVAR_GET(dev_debug_runtime))
    {
      // Discovery mode. Order matters: the pointer scan asks the dispatcher
      // which targets are registered, the sweep then registers a stub on
      // every remaining address. (PerformMissingFunctionScan is available
      // too but dumps ~1.5M interior addresses - not useful by default.)
      debug_tools::PerformDataPointerScan();
      debug_tools::PerformStubSweep();
    }
  }

  // Runs right before the SDK opens its shader storage (ReXApp::LaunchModule).
  // The storage is filled from the player's own game files here, so a first
  // run starts with the shaders and pipelines of a later one
  // (src/shader_seed/shader_seed.h).
  void OnPreLaunchModule() override
  {
    const uint8_t *guest = runtime()->virtual_membase();
    const uint32_t image_base = PPCImageConfig.image_base;
    const uint32_t image_size = PPCImageConfig.image_size;
    if (const std::string dump = REXCVAR_GET(vp_dev_dump_image); !dump.empty())
    {
      const bool saved = vp_shader_seed::DumpImage(dump, guest, image_base, image_size);
      REXLOG_INFO("[shader seed] default.xex image dump: {}", saved ? "saved" : "FAILED");
    }
    if (REXCVAR_GET(vp_shader_seed))
    {
      vp_shader_seed::Apply(utils::RepoRoot() / "assets" / "shader_seed", runtime()->game_data_root(),
                            runtime()->cache_root(), guest, image_base, image_size);
    }
  }

  void OnShutdown() override
  {
    launcher_.reset();
    tools_.reset();
    perf_overlay_.reset();
    if (REXCVAR_GET(vp_high_res_timer))
    {
      vp_timing::DisableHighResTimer();
    }
  }

  // Available for later phases:
  // void OnPostInitLogging() override {}
  // void OnLoadXexImage(std::string& xex_image) override {}   // default: game:\default.xex
  // void OnPostLaunchModule(rex::system::XThread* thread) override {}
  // std::unique_ptr<rex::ui::ImGuiDialog> CreateAchievementsOverlay() override;
  // std::unique_ptr<rex::ui::AchievementNotificationDialog> CreateAchievementNotificationDialog() override;

private:
  // Swaps the text bundles before the guest opens them (vp_language).
  static void ApplyGameLanguage(const std::filesystem::path &game_root)
  {
    vp_launcher::ApplyLanguage(game_root, REXCVAR_GET(vp_language) == "ru");
  }

  std::unique_ptr<vp_launcher::LauncherDialog> launcher_;
  std::unique_ptr<vp_tools::ToolsDialog> tools_;
  std::unique_ptr<vp_tools::PerfOverlay> perf_overlay_;
};
