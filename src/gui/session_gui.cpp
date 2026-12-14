#include "core/cermu.hpp"
#include "gui/session_gui.hpp"
#include "gui/gl_api.hpp"
#include "gui/display_pipeline.hpp"
#include "gui/decoder/signal_decoder.hpp"
#include "gui/decoder/composite_signal_decoder.hpp"
#include "gui/decoder/rgb_signal_decoder.hpp"
#include "gui/decoder/indexed_signal_decoder.hpp"
#include "gui/decoder/vector_signal_decoder.hpp"
#include "gui/display_panel.hpp"
#include "gui/port_icons.hpp"
#include "gui/launcher_theme.hpp"
#include "gui/vfs_file_system.hpp"
#define IMGUI_DEFINE_MATH_OPERATORS
#include <imgui.h>
#include <imgui_impl_sdl2.h>
#include <imgui_impl_opengl3.h>
#include "core/config/path_discovery.hpp"
#include "core/archive_scanner.hpp"
#include "core/formats/format_handler.hpp"
#include "core/formats/format_registry.hpp"
#include "core/rom_set.hpp"
#include "core/vfs/vfs.hpp"
#include "devices/storage/drive_1541.hpp"
#include "devices/display/display_device.hpp"
#include "devices/display/generic_crt.hpp"
#include "devices/display/generic_lcd.hpp"
#include "core/device_registry.hpp"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <chrono>
#include <ctime>
#include <algorithm>

#ifdef __has_include
#if __has_include("ImGuiFileDialog.h")
#include "gui/cermu_file_dialog.hpp"
#define HAS_IMGUIFILEDIALOG 1
#endif
#endif

// ============================================================================
// Helpers
// ============================================================================

/**
 * Normalize a keysym from its scancode when the physical key is a function key.
 *
 * On keyboards whose F-row defaults to media functions, SDL reports the media
 * keycode (e.g. SDLK_AUDIOMUTE) as keysym while the scancode still reflects
 * the physical F-key position.  This helper detects that mismatch and returns
 * the correct SDLK_F* keysym so that all system handlers and the fullscreen
 * toggle see function keys regardless of the Fn-lock state.
 *
 * For non-function-key scancodes, the original keysym is returned unchanged.
 */
static SDL_Keycode normalize_fkey_keysym(SDL_Keycode sym, SDL_Scancode sc) {
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) {
        SDL_Keycode expected = SDL_SCANCODE_TO_KEYCODE(sc);
        if (sym != expected)
            return expected;
    }
    return sym;
}

// ============================================================================
// Constructor / Destructor
// ============================================================================

SessionGUI::SessionGUI(std::unique_ptr<System> system, const char* pending_file)
    : EmulatorHost()
    , session_()
    , system_selection_dialog_()
    , pending_file_path_(pending_file ? pending_file : "")
{
    if (system) {
        const char* name = system->get_descriptor().short_name;
        system_ = session_.add_system(name ? name : "default", std::move(system));
    }

    // Set emulation running if we already have a system loaded
    if (system_) {
        emulation_running_.store(true);
    }
    // Load scan root configuration (§12)
    scan_root_manager_.load(scan_roots::ScanRootManager::default_config_path());

    // Pass scan root paths + auto-discovered candidates to the launcher's
    // file browser so it can navigate to TOSEC collections and other
    // external ROM directories when a system is selected.
    {
        std::vector<std::string> search_paths;
        for (const auto& r : scan_root_manager_.get_roots())
            search_paths.push_back(r.path);
        // Also include auto-discovered candidates (e.g. TOSEC download dirs)
        auto candidates = scan_root_manager_.discover_candidates();
        for (const auto& c : candidates) {
            if (c.exists)
                search_paths.push_back(c.path);
        }
        launcher_panel_.set_external_search_paths(search_paths);
    }

    if (system_) {
        // System already initialised + file loaded before entering the GUI,
        // so clear the pending file path — it must not survive into a later
        // system switch (otherwise the new system would try to load it).
        pending_file_path_.clear();
        log_info("SessionGUI created for system: %s\n",
               system_->get_descriptor().name);
    } else {
        log_info("SessionGUI created without system - launcher will be shown\n");
        launcher_panel_.open();  // Open launcher if no system provided
    }
}

SessionGUI::~SessionGUI() {
    stop_emu_thread();
    close_audio_device();
    teardown_current_system();
    PortIcons::cleanup();
}

// ============================================================================
// Initialization Override
// ============================================================================

bool SessionGUI::init(const char* window_title, int width, int height) {
    // Call base class init to create OpenGL context
    if (!EmulatorHost::init(window_title, width, height)) {
        return false;
    }
    
    // Now that OpenGL context exists, allocate framebuffer and create texture
    allocate_framebuffer();

    // Create connector icon textures (shared across all systems)
    PortIcons::init();

    // Open SDL audio for the current system (if it has audio)
    open_audio_device();

    // Start the emulation thread (runs independently of the GUI loop)
    start_emu_thread();

    // Set window title with system name and loaded program (if any)
    update_window_title();

    return true;
}

// ============================================================================
// Virtual Hook Implementations
// ============================================================================

void SessionGUI::handle_events() {
    // Dynamically toggle keyboard navigation based on whether any GUI
    // overlay is active (menus, popups, dialogs, settings windows).
    // When enabled, ImGui reports WantCaptureKeyboard=true for focused
    // widgets / nav-active windows, and the event routing below naturally
    // keeps those keys from reaching the emulated system.  When disabled
    // (the common case — just the screen + menu bar), WantCaptureKeyboard
    // stays false so all keys go to emulation.
    {
        ImGuiIO& io = ImGui::GetIO();
        bool gui_wants_kbd = false;

        // Any popup or menu open (menus are popups in ImGui)
        if (ImGui::IsPopupOpen((const char*)nullptr,
                               ImGuiPopupFlags_AnyPopupId |
                               ImGuiPopupFlags_AnyPopupLevel))
            gui_wants_kbd = true;

#ifdef HAS_IMGUIFILEDIALOG
        // File dialogs are regular windows, not popups
        if (cermu::FileDialogInstance()->IsOpened("ChooseFileDlgKey") ||
            cermu::FileDialogInstance()->IsOpened("DriveInsertDiskKey") ||
            cermu::FileDialogInstance()->IsOpened("ScanRootFolderPicker"))
            gui_wants_kbd = true;
#endif

        // Launcher or system selection dialog
        if (launcher_panel_.is_open() || system_selection_dialog_.is_open())
            gui_wants_kbd = true;

        // Auxiliary windows (settings, memory viewer, about)
        if (show_settings_ || show_memory_viewer_ || show_about_)
            gui_wants_kbd = true;

        if (gui_wants_kbd)
            io.ConfigFlags |=  ImGuiConfigFlags_NavEnableKeyboard;
        else
            io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard;
    }

    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        ImGui_ImplSDL2_ProcessEvent(&event);

        // When a GUI overlay is active, treat Enter/Return as a left mouse
        // click so the user can confirm hovered items without reaching for
        // the mouse.  ImGui's nav system handles Enter for nav-focused
        // items, but when the user hovers with the mouse no nav focus
        // exists — the synthesized click covers that gap.
        {
            ImGuiIO& io = ImGui::GetIO();
            if (io.WantCaptureKeyboard &&
                (event.type == SDL_KEYDOWN || event.type == SDL_KEYUP)) {
                SDL_Keycode sym = event.key.keysym.sym;
                if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER) {
                    bool pressed = (event.type == SDL_KEYDOWN) && !event.key.repeat;
                    bool released = (event.type == SDL_KEYUP);
                    if (pressed)
                        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
                    else if (released)
                        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
                }
            }
        }

        // Consume F11 — fullscreen toggle (filter repeats; don't forward to emulation).
        // Match on scancode (physical key position) rather than keysym so that
        // keyboards whose F-row defaults to media functions still toggle
        // fullscreen without requiring the Fn-lock key.
        if ((event.type == SDL_KEYDOWN || event.type == SDL_KEYUP) &&
            event.key.keysym.scancode == SDL_SCANCODE_F11) {
            if (event.type == SDL_KEYDOWN && !event.key.repeat) {
                Uint32 flags = SDL_GetWindowFlags(get_window());
                if (flags & SDL_WINDOW_FULLSCREEN_DESKTOP) {
                    SDL_SetWindowFullscreen(get_window(), 0);
                } else {
                    SDL_SetWindowFullscreen(get_window(), SDL_WINDOW_FULLSCREEN_DESKTOP);
                }
            }
            continue;
        }

        // Consume F12 — toggle auto-hide menu bar (§11.1).
        if ((event.type == SDL_KEYDOWN || event.type == SDL_KEYUP) &&
            event.key.keysym.scancode == SDL_SCANCODE_F12) {
            if (event.type == SDL_KEYDOWN && !event.key.repeat) {
                if (menu_bar_visible_ && menu_bar_pinned_) {
                    // Already pinned and visible — hide and unpin
                    menu_bar_visible_ = false;
                    menu_bar_pinned_ = false;
                } else {
                    // Show and pin (stays until F12 again)
                    menu_bar_visible_ = true;
                    menu_bar_pinned_ = true;
                    menu_bar_show_time_ = SDL_GetTicks();
                }
            }
            continue;
        }

        // Escape key hierarchy (§11.3): dismiss topmost UI element.
        // 1) Any detached chip panel → close it
        // 2) Menu bar visible (fullscreen) → hide it
        // 3) Otherwise → pass through to emulation
        if ((event.type == SDL_KEYDOWN || event.type == SDL_KEYUP) &&
            event.key.keysym.scancode == SDL_SCANCODE_ESCAPE) {
            if (event.type == SDL_KEYDOWN && !event.key.repeat &&
                !launcher_panel_.is_open() && !system_selection_dialog_.is_open()) {

                // Try to close topmost detached chip panel first
                bool consumed = false;
                if (system_) {
                    auto& chips = system_->get_registered_chips();
                    for (int i = static_cast<int>(chips.size()) - 1; i >= 0; --i) {
                        if (chips[i].show_detached) {
                            chips[i].show_detached = 0;
                            consumed = true;
                            break;
                        }
                    }
                }

                if (!consumed) {
                    // Hide the auto-hide menu bar if visible in fullscreen
                    Uint32 wflags = SDL_GetWindowFlags(get_window());
                    if ((wflags & SDL_WINDOW_FULLSCREEN_DESKTOP) &&
                        menu_bar_visible_) {
                        menu_bar_visible_ = false;
                        menu_bar_pinned_ = false;
                        consumed = true;
                    }
                }

                if (consumed) continue;
                // Not consumed — fall through to event queue below
            }
        }
        
        // Handle quit events
        if (event.type == SDL_QUIT ||
            (event.type == SDL_WINDOWEVENT &&
             event.window.event == SDL_WINDOWEVENT_CLOSE &&
             event.window.windowID == SDL_GetWindowID(get_window()))) {
            should_quit_ = true;
        }

        // Handle drag-and-drop — store the path for processing next frame.
        // Deferred to update_frame() to avoid heavy work inside the event loop.
        if (event.type == SDL_DROPFILE && event.drop.file) {
            pending_drop_path_ = event.drop.file;
            SDL_free(event.drop.file);
        }
        
        // Release all keys on window focus loss to prevent stuck keys
        if (event.type == SDL_WINDOWEVENT &&
            event.window.event == SDL_WINDOWEVENT_FOCUS_LOST &&
            system_) {
            // Queue a synthetic focus-loss event for the emu thread
            std::lock_guard<std::mutex> lock(input_mutex_);
            input_queue_.push_back(event);
        }
        
        // Queue keyboard/text/mouse/controller events for the emulation thread.
        // ImGui capture filtering is applied HERE on the GUI thread so the emu
        // thread doesn't need to know about ImGui state.
        if (system_) {
            ImGuiIO& io = ImGui::GetIO();

            bool is_keyboard_event =
                (event.type == SDL_KEYDOWN || event.type == SDL_KEYUP ||
                 event.type == SDL_TEXTINPUT);
            bool is_mouse_event =
                (event.type == SDL_MOUSEMOTION ||
                 event.type == SDL_MOUSEBUTTONDOWN ||
                 event.type == SDL_MOUSEBUTTONUP);
            bool is_controller_event =
                (event.type == SDL_JOYAXISMOTION ||
                 event.type == SDL_JOYBUTTONDOWN ||
                 event.type == SDL_JOYBUTTONUP ||
                 event.type == SDL_JOYHATMOTION ||
                 event.type == SDL_CONTROLLERAXISMOTION ||
                 event.type == SDL_CONTROLLERBUTTONDOWN ||
                 event.type == SDL_CONTROLLERBUTTONUP);

            bool should_queue = false;
            if (is_keyboard_event && !io.WantCaptureKeyboard) should_queue = true;
            if (is_mouse_event && !io.WantCaptureMouse)       should_queue = true;
            if (is_controller_event)                          should_queue = true;

            if (should_queue) {
                std::lock_guard<std::mutex> lock(input_mutex_);
                input_queue_.push_back(event);
            }
        }
    }
    
    // Check if the system requested application exit (e.g. ESC in SID player)
    if (system_ && system_->is_quit_requested()) {
        should_quit_ = true;
    }
}

// ============================================================================
// Virtual Mouse Detection
// ============================================================================

bool SessionGUI::has_virtual_mouse_attached() const {
    if (!system_) return false;

    for (auto& port : system_->get_ports()) {
        for (auto* dev : port->get_attached_devices()) {
            auto* input = dev->as_input_device();
            if (!input) continue;
            if (input->get_host_input_binding().type == HostInputType::HOST_MOUSE)
                return true;
        }
    }
    return false;
}

void SessionGUI::update_frame() {
    // Emulation now runs on a separate thread (emu_thread_func).
    // The GUI thread only updates the FPS counter from the atomic frame count.
    update_fps();

    // Keep host cursor visible while the launcher or system selection dialog is open
    force_cursor_visible_ = launcher_panel_.is_open() || system_selection_dialog_.is_open();

    // ========================================================================
    // Auto-hide menu bar — hover dwell trigger and idle auto-hide (§11.1)
    // ========================================================================
    {
        Uint32 now = SDL_GetTicks();
        int mx, my;
        SDL_GetMouseState(&mx, &my);

        // Don't auto-hide/show while launcher is open (launcher has its own UI)
        if (!launcher_panel_.is_open() && !system_selection_dialog_.is_open()) {
            // Hover trigger: cursor at top edge of window
            if (my <= static_cast<int>(kMenuBarHoverZone) && !menu_bar_visible_) {
                if (!menu_bar_hover_active_) {
                    menu_bar_hover_active_ = true;
                    menu_bar_show_time_ = now;  // Start dwell timer
                } else if (now - menu_bar_show_time_ >= kMenuBarHoverDelay) {
                    // Dwell threshold reached — show (not pinned)
                    menu_bar_visible_ = true;
                    menu_bar_pinned_ = false;
                    menu_bar_show_time_ = now;
                    menu_bar_hover_active_ = false;
                }
            } else {
                menu_bar_hover_active_ = false;
            }

            // Auto-hide after idle (only for hover-triggered, not pinned)
            if (menu_bar_visible_ && !menu_bar_pinned_) {
                // Don't hide while a menu is open
                bool menu_open = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
                if (!menu_open && now - menu_bar_show_time_ >= kMenuBarIdleHide) {
                    // Check if cursor is still near the bar
                    float bar_h = ImGui::GetFrameHeight() + 4.0f;  // approx menu bar height
                    if (my > static_cast<int>(bar_h * 1.5f)) {
                        menu_bar_visible_ = false;
                    } else {
                        // Still near bar — reset timer
                        menu_bar_show_time_ = now;
                    }
                }
            }
        } else {
            // Launcher open — bar follows launcher state
            menu_bar_visible_ = false;
        }

        // Animate the bar position
        float target = menu_bar_visible_ ? 1.0f : 0.0f;
        if (menu_bar_anim_ < target) {
            menu_bar_anim_ += kMenuBarAnimSpeed * ImGui::GetIO().DeltaTime;
            if (menu_bar_anim_ > 1.0f) menu_bar_anim_ = 1.0f;
        } else if (menu_bar_anim_ > target) {
            menu_bar_anim_ -= kMenuBarAnimSpeed * ImGui::GetIO().DeltaTime;
            if (menu_bar_anim_ < 0.0f) menu_bar_anim_ = 0.0f;
        }
    }

    // Process a pending drag-and-drop file (captured in handle_events).
    if (!pending_drop_path_.empty()) {
        std::string path = std::move(pending_drop_path_);
        pending_drop_path_.clear();

        // Route drops to launcher when it's open (§10.3)
        if (launcher_panel_.is_open()) {
            launcher_panel_.handle_drop(path);
        } else {
            handle_dropped_file(path);
        }
    }

    // Refresh window title periodically — systems may update program_title_,
    // mode label, or subtitle info asynchronously (e.g. subtune switches).
    update_window_title();
}

void SessionGUI::render_frame() {
    begin_frame();

    // Re-scan for the active display device each frame.
    // Port device swaps (via the port icon popup) destroy the old device
    // and attach a new one without notifying EmulatorHost, so the cached
    // display_device_ pointer can go stale.
    refresh_display_device();

    // Detect signal type changes at runtime (e.g. C128 40/80 toggle)
    // and rebuild the signal decoder + display pipeline to match.
    if (system_ && system_->get_video_signal_type() != active_signal_type_) {
        rebuild_signal_pipeline();
    }
    
    // Only render dialog if it's actually open
    if (system_selection_dialog_.is_open()) {
        system_selection_dialog_.render(system_ != nullptr);  // Allow cancel/close only when a system is already active
        
        // Check if dialog selection was confirmed
        if (system_selection_dialog_.selection_confirmed()) {
            const char* selected = system_selection_dialog_.get_selected_system();
            int memory_opt = system_selection_dialog_.get_selected_memory_option();
            int region_opt = system_selection_dialog_.get_selected_region_option();
            const auto& peripherals = system_selection_dialog_.get_selected_peripherals();
            const auto& custom_settings = system_selection_dialog_.get_selected_custom_settings();
            if (selected) {
                // Pass pending file so switch_system applies config before init
                const char* pf = pending_file_path_.empty() ? nullptr : pending_file_path_.c_str();
                switch_system(selected, memory_opt, region_opt, &peripherals, pf, &custom_settings);
                pending_file_path_.clear();
            }
            system_selection_dialog_.reset();
        }
    }

    // Launcher panel (new unified UI)
    if (launcher_panel_.is_open()) {
        launcher_panel_.render(system_ != nullptr);

        // First-run setup: show scan root setup when no roots configured (§12.1)
        if (scan_root_manager_.should_show_setup()) {
            // Overlay on the right side of the launcher
            ImGuiViewport* vp = ImGui::GetMainViewport();
            float left_w = launcher_theme::kLeftPanelWidth * sqrtf(launcher_panel_.get_ui_scale());
            ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + left_w, vp->Pos.y + 36),
                                    ImGuiCond_Always);
            ImGui::SetNextWindowSize(ImVec2(vp->Size.x - left_w, vp->Size.y - 60),
                                     ImGuiCond_Always);
            ImGui::Begin("##ScanRootSetupOverlay", nullptr,
                         ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                         ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse);
            if (scan_root_manager_.render_setup_panel()) {
                // User clicked "Start scanning" — kick off the catalog pipeline
#ifndef CERMU_NO_SQLITE
                auto& store = launcher_panel_.catalog_store();
                auto& pipeline = launcher_panel_.catalog_pipeline();
                pipeline.start(scan_root_manager_, store);
                // Update file browser search paths with newly-added roots
                std::vector<std::string> search_paths;
                for (const auto& r : scan_root_manager_.get_roots())
                    search_paths.push_back(r.path);
                launcher_panel_.set_external_search_paths(search_paths);
#endif
            }
            ImGui::End();
        }

        if (launcher_panel_.selection_confirmed()) {
            const char* selected = launcher_panel_.get_selected_system();
            int memory_opt = launcher_panel_.get_selected_memory_option();
            int region_opt = launcher_panel_.get_selected_region_option();
            const auto& peripherals = launcher_panel_.get_selected_peripherals();
            const auto& custom_settings = launcher_panel_.get_selected_custom_settings();
            if (selected) {
                // Use launcher's pending file if set, otherwise session's pending file
                const auto& launcher_file = launcher_panel_.get_pending_file_path();
                const char* pf = nullptr;
                if (!launcher_file.empty())
                    pf = launcher_file.c_str();
                else if (!pending_file_path_.empty())
                    pf = pending_file_path_.c_str();

                switch_system(selected, memory_opt, region_opt, &peripherals, pf, &custom_settings);
                pending_file_path_.clear();
            }
            launcher_panel_.reset();
            launcher_panel_.close();
        }
    }
    
#ifdef HAS_IMGUIFILEDIALOG
    // Display file dialog wrapped in our own window for the close (X) button.
    // The NoDialog flag makes Display() render content without its own Begin/End,
    // so we provide our own ImGui::Begin() with p_open to get the title-bar X.
    if (cermu::FileDialogInstance()->IsOpened("ChooseFileDlgKey")) {
        bool dlg_open = true;
        ImGui::SetNextWindowSizeConstraints(ImVec2(800, 450), ImVec2(FLT_MAX, FLT_MAX));
        ImGui::Begin("Choose File##ChooseFileDlgKey", &dlg_open,
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar);
        bool result = cermu::FileDialogInstance()->Display("ChooseFileDlgKey",
            ImGuiWindowFlags_NoCollapse);
        ImGui::End();

        if (!dlg_open) {
            // Close (X) button clicked — treat as cancel
            std::string currentPath = cermu::FileDialogInstance()->GetCurrentPath();
            if (!currentPath.empty()) {
                last_file_path_ = currentPath;
            }
            cermu::FileDialogInstance()->Close();
        } else if (result) {
            if (cermu::FileDialogInstance()->IsOk()) {
                std::string filePathName = cermu::FileDialogInstance()->GetFilePathName();
                log_info("User selected file: %s\n", filePathName.c_str());

                // Save the dialog's current directory for next time.
                std::string currentPath = cermu::FileDialogInstance()->GetCurrentPath();
                if (!currentPath.empty()) {
                    last_file_path_ = currentPath;
                }

                // Translate the dialog path to a VFS path.  Archives and
                // containers are navigated as virtual folders inside the
                // dialog, so the selected path may pass through one or
                // more archive boundaries (e.g. .zip → .d64 → .prg).
                // The format layer's format_read_entire_file() handles
                // container extraction transparently.
                std::string vfs_path = VfsFileSystem::to_vfs_path(filePathName);
                log_info("VFS path: %s\n", vfs_path.c_str());
                load_selected_file(vfs_path);
            } else {
                // User canceled via Cancel button
                std::string currentPath = cermu::FileDialogInstance()->GetCurrentPath();
                if (!currentPath.empty()) {
                    last_file_path_ = currentPath;
                }
            }
            cermu::FileDialogInstance()->Close();
        }
    }

    // Display drive insert disk dialog (also wrapped for close button)
    if (cermu::FileDialogInstance()->IsOpened("DriveInsertDiskKey")) {
        bool dlg_open = true;
        ImGui::SetNextWindowSizeConstraints(ImVec2(800, 450), ImVec2(FLT_MAX, FLT_MAX));
        ImGui::Begin("Insert Disk##DriveInsertDiskKey", &dlg_open,
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar);
        bool result = cermu::FileDialogInstance()->Display("DriveInsertDiskKey",
            ImGuiWindowFlags_NoCollapse);
        ImGui::End();

        if (!dlg_open) {
            // Close (X) button clicked — treat as cancel
            std::string currentPath = cermu::FileDialogInstance()->GetCurrentPath();
            if (!currentPath.empty()) {
                last_file_path_ = currentPath;
            }
            pending_drive_insert_ = nullptr;
            cermu::FileDialogInstance()->Close();
        } else if (result) {
            if (cermu::FileDialogInstance()->IsOk() && pending_drive_insert_) {
                std::string filePathName = cermu::FileDialogInstance()->GetFilePathName();
                std::string vfs_path = VfsFileSystem::to_vfs_path(filePathName);
                log_info("Drive insert: user selected file: %s\n", filePathName.c_str());
                if (vfs_path != filePathName) {
                    log_info("Drive insert VFS path: %s\n", vfs_path.c_str());
                }
                last_file_path_ = filePathName;

                std::lock_guard<std::mutex> lock(emu_mutex_);
                if (pending_drive_insert_->insert_disk(vfs_path.c_str())) {
                    log_info("Disk inserted successfully into drive %d: %s\n",
                           pending_drive_insert_->get_device_number(), filePathName.c_str());
                } else {
                    log_info("Failed to insert disk into drive %d: %s\n",
                           pending_drive_insert_->get_device_number(), filePathName.c_str());
                }
            } else {
                // User canceled
                std::string currentPath = cermu::FileDialogInstance()->GetCurrentPath();
                if (!currentPath.empty()) {
                    last_file_path_ = currentPath;
                }
            }
            pending_drive_insert_ = nullptr;
            cermu::FileDialogInstance()->Close();
        }
    }

    // Poll attached drives for file dialog requests
    poll_drive_file_dialog_requests();
#endif
    
    // Render screen (full-screen background)
    if (show_screen_ && system_) {
        render_screen();
    }
    
    // Render menu bar — animated slide in/out (§11.1)
    // In windowed mode the bar is always visible; in fullscreen it auto-hides
    // and slides via menu_bar_anim_ (0=hidden above viewport, 1=fully visible).
    if (!launcher_panel_.is_open()) {
        Uint32 window_flags = SDL_GetWindowFlags(get_window());
        bool fullscreen = (window_flags & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;

        if (!fullscreen) {
            // Windowed — always show the menu bar normally
            render_menu_bar();
        } else if (menu_bar_anim_ > 0.01f) {
            // Fullscreen with animation > 0 — offset the viewport origin so
            // BeginMainMenuBar() slides in from above.
            ImGuiViewport* vp = ImGui::GetMainViewport();
            float bar_h = ImGui::GetFrameHeight() + ImGui::GetStyle().FramePadding.y * 2.0f;
            float offset_y = -bar_h * (1.0f - menu_bar_anim_);

            ImVec2 saved_pos = vp->Pos;
            vp->Pos.y += offset_y;
            render_menu_bar();
            vp->Pos = saved_pos;
        }

        // The port-icon popup (rendered inside render_menu_bar) can destroy
        // and replace a display device via attach_device_to_port().  Re-scan
        // so that display_device_ is valid for the rest of this frame.
        refresh_display_device();
    }
    
    // Render optional windows
    if (show_memory_viewer_) {
        render_memory_viewer();
    }
    if (show_settings_) {
        render_settings();
    }
    if (show_about_) {
        render_about();
    }
    if (show_display_settings_) {
        render_display_settings();
    }

    // Title browser "Set up scan roots" button → open scan roots dialog
#ifndef CERMU_NO_SQLITE
    if (launcher_panel_.consume_scan_roots_request()) {
        scan_root_manager_.prepare_setup();
        show_scan_roots_dialog_ = true;
    }
    // Title browser "Rescan" button → re-run the catalog pipeline
    if (launcher_panel_.consume_rescan_request()) {
        auto& store = launcher_panel_.catalog_store();
        auto& pipeline = launcher_panel_.catalog_pipeline();
        if (!pipeline.is_running()) {
            pipeline.start(scan_root_manager_, store);
        }
    }
#endif

    // Scan roots dialog (§12)
    if (show_scan_roots_dialog_) {
        ImGui::SetNextWindowSize(ImVec2(500, 400), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Scan Roots##ScanRootsDialog", &show_scan_roots_dialog_)) {
            if (scan_root_manager_.render_manage_dialog()) {
                show_scan_roots_dialog_ = false;
            }
        }
        ImGui::End();
    }

    // Folder picker dialog for scan roots (§12)
    scan_root_manager_.poll_folder_picker();
    
    // Performance metrics window
    render_performance_window();

    // Emulation HUD (§11.4) — semi-transparent corner overlay
    if (show_hud_ && system_ && !launcher_panel_.is_open()) {
        render_emulation_hud();
    }

    // Let system render its debug windows (try_lock: skip if emu thread is busy)
    if (system_) {
        system_->render_debug_windows(nullptr, emu_mutex_);
    }
    
    end_frame();
}

void SessionGUI::render_menu_bar() {
    if (!ImGui::BeginMainMenuBar()) {
        return;
    }
    
    // File menu
    if (ImGui::BeginMenu("File")) {
        // Switch System option
        if (ImGui::MenuItem("Switch System...")) {
            launcher_panel_.open();
        }
        
        ImGui::Separator();
        // Load File option (only if system is loaded)
        ImGui::BeginDisabled(!system_);
        if (ImGui::MenuItem("Load File...")) {
            load_file_dialog();
        }
        ImGui::EndDisabled();
        
        ImGui::Separator();
        
        render_file_menu_generic();
        ImGui::EndMenu();
    }
    
    // System menu
    if (ImGui::BeginMenu("System")) {
        // Generic system controls (only if system is loaded)
        ImGui::BeginDisabled(!system_);
        
        if (ImGui::MenuItem("Reset")) {
            reset_emulation();
        }
        
        bool is_running = emulation_running_ && !emulation_paused_;
        if (ImGui::MenuItem(is_running ? "Pause" : "Resume")) {
            if (is_running) {
                pause_emulation();
            } else {
                start_emulation();
            }
        }
        
        if (ImGui::MenuItem("Single Step", nullptr, false, emulation_paused_)) {
            step_emulation();
        }
        
        ImGui::Separator();
        
        // Speed control
        if (ImGui::SliderFloat("Speed", &speed_multiplier_, 0.1f, 5.0f, "%.1fx")) {
            if (system_) {
                std::unique_lock<std::mutex> lock(emu_mutex_, std::try_to_lock);
                if (lock.owns_lock()) {
                    system_->set_speed_multiplier(speed_multiplier_);
                }
            }
        }
        
        ImGui::EndDisabled();
        
        // System-specific menu items (if system is loaded)
        // Rendered without holding emu_mutex_ so they never flicker;
        // actions triggered on click (reset, eject, …) are brief and
        // safe to call from the GUI thread.
        if (system_) {
            ImGui::Separator();
            system_->render_system_menu_items();
        }
        
        ImGui::EndMenu();
    }
    
    // Library menu (§11.2)
    if (ImGui::BeginMenu("Library")) {
        if (ImGui::MenuItem("Scan roots...")) {
            scan_root_manager_.prepare_setup();
            show_scan_roots_dialog_ = true;
        }
#ifndef CERMU_NO_SQLITE
        {
            bool pipeline_busy = launcher_panel_.catalog_pipeline().is_running();
            ImGui::BeginDisabled(pipeline_busy);
            if (ImGui::MenuItem("Rescan all")) {
                auto& store = launcher_panel_.catalog_store();
                auto& pipeline = launcher_panel_.catalog_pipeline();
                pipeline.start(scan_root_manager_, store);
            }
            ImGui::EndDisabled();
        }
#endif
        ImGui::BeginDisabled(true);
        if (ImGui::MenuItem("Rescan missing only")) {}
        if (ImGui::MenuItem("Process orphans...")) {}
        ImGui::EndDisabled();
        ImGui::Separator();
        if (ImGui::MenuItem("Switch to file browser")) {
            launcher_panel_.set_view_mode(LauncherPanel::ViewMode::FileBrowser);
            launcher_panel_.open();
        }
        if (ImGui::MenuItem("Switch to title browser")) {
            launcher_panel_.set_view_mode(LauncherPanel::ViewMode::TitleBrowser);
            launcher_panel_.open();
        }
        ImGui::EndMenu();
    }

    // Hardware menu — grouped by entity type (Chips, Connectors, Peripherals)
    // with chip category prefixes (e.g. "CPU: MOS 6510 CPU").
    //
    // When only chips are present, the menu is flat.
    // When connectors and/or peripherals also exist, entity types are grouped
    // into submenus (2+ entries) or shown as prefixed items (1 entry).
    if (system_) {
        auto& chips = system_->get_registered_chips();
        auto& ports = system_->get_ports();
        auto& devices = system_->get_owned_devices();

        // Count non-internal connector ports (only external ports are shown)
        int ext_port_count = 0;
        for (auto& p : ports) {
            if (!p->get_definition().is_internal)
                ext_port_count++;
        }

        bool has_entities = !chips.empty() || ext_port_count > 0 || !devices.empty();
        bool needs_grouping = has_entities && (ext_port_count > 0 || !devices.empty());

        // Helper lambda — renders a single chip submenu entry (pin button,
        // debug/layout/settings content, width lock).  Reused by both the
        // flat and grouped code paths.
        auto render_chip_entry = [&](size_t idx, const char* label) {
            auto& sc = chips[idx];
            bool has_content = sc.chip && (
                sc.chip->has_debug_content() ||
                sc.chip->has_layout_content() ||
                sc.chip->has_settings_content());

            if (!has_content) {
                ImGui::TextDisabled("%s", label);
                return;
            }

            ImGui::PushID(static_cast<int>(idx));

            // Lock the width after first render so it doesn't jitter
            // as register values change; height auto-sizes freely.
            {
                float min_w = sc.submenu_locked_w > 0.0f
                            ? sc.submenu_locked_w : 600.0f;
                ImGui::SetNextWindowSizeConstraints(
                    ImVec2(min_w, 0.0f),
                    ImVec2(min_w, FLT_MAX));
            }
            if (ImGui::BeginMenu(label)) {
                // Pin button at top-right to detach into a standalone window
                {
                    float avail = ImGui::GetContentRegionAvail().x;
                    float btn_h = ImGui::GetFrameHeight();
                    float btn_w = btn_h; // square
                    ImVec2 cursor = ImGui::GetCursorPos();
                    ImGui::SetCursorPosX(cursor.x + avail - btn_w);

                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_HeaderHovered));

                    // Draw a pin/thumbtack shape via the draw list
                    ImVec2 btn_pos = ImGui::GetCursorScreenPos();
                    bool already = sc.show_detached != 0;
                    if (ImGui::InvisibleButton("##pin", ImVec2(btn_w, btn_h)) && !already) {
                        sc.show_detached = 1;
                        ImGui::CloseCurrentPopup();
                    }
                    bool hovered = ImGui::IsItemHovered();

                    // Highlight on hover
                    if (hovered && !already) {
                        ImDrawList* dl = ImGui::GetWindowDrawList();
                        dl->AddRectFilled(btn_pos,
                            ImVec2(btn_pos.x + btn_w, btn_pos.y + btn_h),
                            ImGui::GetColorU32(ImGuiCol_HeaderHovered),
                            ImGui::GetStyle().FrameRounding);
                    }

                    // Draw pin icon
                    {
                        ImDrawList* dl = ImGui::GetWindowDrawList();
                        ImVec2 center(btn_pos.x + btn_w * 0.5f, btn_pos.y + btn_h * 0.5f);
                        float r = btn_h * 0.28f;
                        ImU32 col = already
                            ? ImGui::GetColorU32(ImGuiCol_TextDisabled)
                            : (hovered
                                ? ImGui::GetColorU32(ImGuiCol_Text)
                                : ImGui::GetColorU32(ImGuiCol_TextDisabled));

                        // Pin head (circle)
                        dl->AddCircleFilled(ImVec2(center.x, center.y - r * 0.3f), r, col);
                        // Pin needle (line down from head)
                        dl->AddLine(
                            ImVec2(center.x, center.y - r * 0.3f + r),
                            ImVec2(center.x, center.y + r * 1.4f),
                            col, 2.0f);
                    }

                    ImGui::PopStyleColor(2);
                    if (hovered) {
                        ImGui::SetTooltip(already ? "Already detached" : "Detach to window");
                    }
                    ImGui::SetCursorPos(cursor); // restore so content renders from top-left
                }

                // Blocking lock — the emu thread releases emu_mutex_
                // between frames so this typically acquires within
                // microseconds.
                {
                    std::lock_guard<std::mutex> chip_lock(emu_mutex_);
                    if (sc.chip->has_debug_content()) {
                        sc.chip->render_debug_content();
                    } else if (sc.chip->has_layout_content()) {
                        sc.chip->render_layout_content();
                    }

                    if (sc.chip->has_settings_content()) {
                        ImGui::Separator();
                        if (ImGui::CollapsingHeader("Settings")) {
                            sc.chip->render_settings_content();
                        }
                    }
                }

                // Capture the auto-sized width after first render
                if (sc.submenu_locked_w <= 0.0f) {
                    ImVec2 sz = ImGui::GetWindowSize();
                    if (sz.x > 0.0f) {
                        sc.submenu_locked_w = sz.x;
                    }
                }

                ImGui::EndMenu();
            }

            ImGui::PopID();
        };

        // Helper — build a category-prefixed label for a chip.
        // Returns pointer to a thread-local buffer (valid until next call).
        auto chip_label = [](const SystemChip& sc) -> const char* {
            static thread_local char buf[256];
            const char* cat = sc.category;
            if (cat && cat[0] != '\0') {
                snprintf(buf, sizeof(buf), "%s: %s", cat, sc.display_name);
            } else {
                snprintf(buf, sizeof(buf), "%s", sc.display_name);
            }
            return buf;
        };

        // Helper — render connector port info as a menu item.
        auto render_port_entry = [](const Port& port) {
            const auto& def = port.get_definition();
            auto* dev = port.get_attached_device();
            if (dev) {
                ImGui::MenuItem(def.name, dev->get_name(), false, false);
            } else {
                ImGui::TextDisabled("%s", def.name);
            }
        };

        // Helper — render peripheral device info as a menu item.
        auto render_peripheral_entry = [](const PeripheralDevice& dev) {
            ImGui::TextDisabled("%s", dev.get_name());
        };

        if (has_entities && ImGui::BeginMenu("Hardware")) {
            if (!needs_grouping) {
                // =========================================================
                // FLAT MODE — chips only, with category prefix
                // =========================================================
                for (size_t i = 0; i < chips.size(); i++) {
                    render_chip_entry(i, chip_label(chips[i]));
                }
            } else {
                // =========================================================
                // GROUPED MODE — Chips / Connectors / Peripherals
                // =========================================================

                // --- Chips ---
                if (chips.size() >= 2) {
                    if (ImGui::BeginMenu("Chips")) {
                        for (size_t i = 0; i < chips.size(); i++) {
                            render_chip_entry(i, chip_label(chips[i]));
                        }
                        ImGui::EndMenu();
                    }
                } else if (chips.size() == 1) {
                    char buf[280];
                    snprintf(buf, sizeof(buf), "Chip: %s", chip_label(chips[0]));
                    render_chip_entry(0, buf);
                }

                // --- Connectors ---
                if (ext_port_count >= 2) {
                    if (ImGui::BeginMenu("Connectors")) {
                        for (auto& p : ports) {
                            if (!p->get_definition().is_internal)
                                render_port_entry(*p);
                        }
                        ImGui::EndMenu();
                    }
                } else if (ext_port_count == 1) {
                    for (auto& p : ports) {
                        if (!p->get_definition().is_internal) {
                            const auto& def = p->get_definition();
                            auto* dev = p->get_attached_device();
                            if (dev) {
                                char buf[256];
                                snprintf(buf, sizeof(buf), "Connector: %s", def.name);
                                ImGui::MenuItem(buf, dev->get_name(), false, false);
                            } else {
                                char buf[256];
                                snprintf(buf, sizeof(buf), "Connector: %s", def.name);
                                ImGui::TextDisabled("%s", buf);
                            }
                            break;
                        }
                    }
                }

                // --- Peripherals ---
                if (!devices.empty()) {
                    if (devices.size() >= 2) {
                        if (ImGui::BeginMenu("Peripherals")) {
                            for (auto& dev : devices) {
                                render_peripheral_entry(*dev);
                            }
                            ImGui::EndMenu();
                        }
                    } else {
                        char buf[256];
                        snprintf(buf, sizeof(buf), "Peripheral: %s", devices[0]->get_name());
                        ImGui::TextDisabled("%s", buf);
                    }
                }
            }

            // Hide all panels shortcut (§11.5)
            ImGui::Separator();
            if (ImGui::MenuItem("Hide all panels")) {
                for (auto& sc : chips) {
                    sc.show_detached = 0;
                }
            }

            ImGui::EndMenu();
        }
    }
    
    // View menu
    if (ImGui::BeginMenu("View")) {
        render_view_menu_generic();
        ImGui::Separator();
        if (ImGui::MenuItem("Display Settings", nullptr, show_display_settings_)) {
            show_display_settings_ = !show_display_settings_;
        }
        ImGui::Separator();

        // EmulationHUD toggle and corner selection (§11.4)
        if (ImGui::MenuItem("Emulation HUD", nullptr, show_hud_)) {
            show_hud_ = !show_hud_;
        }
        if (ImGui::BeginMenu("HUD Corner")) {
            static const char* corners[] = {"Top-left", "Top-right", "Bottom-left", "Bottom-right"};
            for (int i = 0; i < 4; i++) {
                if (ImGui::MenuItem(corners[i], nullptr, hud_corner_ == i))
                    hud_corner_ = i;
            }
            ImGui::EndMenu();
        }
        ImGui::Separator();

        if (ImGui::BeginMenu("Performance Statistics")) {
            if (ImGui::MenuItem("Show Performance Graphs", nullptr, show_performance_)) {
                show_performance_ = !show_performance_;
            }
            ImGui::Separator();
            ImGui::BeginDisabled(!show_performance_);
            if (ImGui::MenuItem("Show Frame Times", nullptr, show_perf_frame_time_))
                show_perf_frame_time_ = !show_perf_frame_time_;
            if (ImGui::MenuItem("Show VBlank Times", nullptr, show_perf_vblank_))
                show_perf_vblank_ = !show_perf_vblank_;
            if (ImGui::MenuItem("Show Headroom Bar", nullptr, show_perf_headroom_))
                show_perf_headroom_ = !show_perf_headroom_;
            if (ImGui::MenuItem("Show VPS", nullptr, show_perf_vps_))
                show_perf_vps_ = !show_perf_vps_;
            if (ImGui::MenuItem("Show FPS", nullptr, show_perf_fps_))
                show_perf_fps_ = !show_perf_fps_;
            if (ImGui::MenuItem("Show % Speed", nullptr, show_perf_speed_))
                show_perf_speed_ = !show_perf_speed_;
            ImGui::BeginDisabled(!show_perf_speed_);
            if (ImGui::MenuItem("Show Speed Colors", nullptr, show_perf_colors_))
                show_perf_colors_ = !show_perf_colors_;
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            ImGui::EndMenu();
        }
        ImGui::EndMenu();
    }
    
    // Screen menu
    if (ImGui::BeginMenu("Screen")) {
        render_screen_menu_generic();

        // Display Source submenu — only for systems with multiple video outputs
        if (system_ && system_->get_video_port_count() > 1) {
            ImGui::Separator();
            if (ImGui::BeginMenu("Display Source")) {
                const auto& ports = system_->get_ports();
                int active_idx = system_->get_active_video_port_index();
                bool is_auto = (display_source_override_ == -1);

                // Auto-follow option
                if (ImGui::MenuItem("Auto (follow system)", nullptr, is_auto)) {
                    display_source_override_ = -1;
                }
                ImGui::Separator();

                // List each video port as a selectable source
                for (int i = 0; i < static_cast<int>(ports.size()); i++) {
                    auto* port = ports[i];
                    if (!port) continue;
                    auto pt = port->get_type();
                    // Only show video-type ports
                    if (pt != PortType::VIDEO_COMPOSITE && pt != PortType::VIDEO_SVIDEO &&
                        pt != PortType::VIDEO_RGB && pt != PortType::VIDEO_RGBI &&
                        pt != PortType::VIDEO_COMPONENT) continue;

                    bool selected = is_auto ? (i == active_idx)
                                            : (i == display_source_override_);
                    const char* name = port->get_name();
                    if (ImGui::MenuItem(name ? name : "Video", nullptr, selected)) {
                        display_source_override_ = i;
                    }
                }
                ImGui::EndMenu();
            }
        }

        ImGui::Separator();
        ImGui::BeginDisabled(!system_ || !framebuffer_);
        if (ImGui::MenuItem("Save Screenshot...")) {
            // Generate timestamped filename
            time_t now = time(nullptr);
            struct tm* tm_info = localtime(&now);
            char filename[128];
            strftime(filename, sizeof(filename),
                     "cermu_%Y%m%d_%H%M%S.png", tm_info);

            std::lock_guard<std::mutex> lock(emu_mutex_);
            if (system_->save_screenshot(filename)) {
                log_info("Screenshot saved: %s\n", filename);
            }
        }
        ImGui::EndDisabled();

        ImGui::EndMenu();
    }
    
    // Settings menu
    if (ImGui::BeginMenu("Settings")) {
        if (ImGui::MenuItem("System Configuration")) {
            show_settings_ = true;
        }
        ImGui::EndMenu();
    }
    
    // Help menu
    if (ImGui::BeginMenu("Help")) {
        render_help_menu_generic();
        ImGui::EndMenu();
    }
    
    // Status bar on the right — connector icons + text status
    if (system_) {
        // Position connector icons and status text right-aligned.
        // Layout:  [menus...]   [connector icons]  [status text]
        const float status_text_w = 450.0f;  // approx. width for status text
        const float bar_width = ImGui::GetWindowWidth();

        // Render connector icons first (they need to calculate their width)
        float icons_start = bar_width - status_text_w - 8.0f;

        // Count external ports to estimate icon area width
        int ext_port_count = 0;
        for (auto& p : system_->get_ports())
            if (!p->get_definition().is_internal) ext_port_count++;
        float icon_area_w = ext_port_count > 0
            ? (ext_port_count * 24.0f + (ext_port_count - 1) * 2.0f + 8.0f)
            : 0.0f;

        if (ext_port_count > 0) {
            ImGui::SameLine(icons_start - icon_area_w);
            system_->render_port_menu_bar_icons();
        }

        ImGui::SameLine(bar_width - status_text_w);
        ImGui::Text("%s", system_->get_descriptor().short_name);
        ImGui::SameLine();
        if (system_->is_system_ready()) {
            uint32_t emu_us = emu_frame_time_us_.load(std::memory_order_relaxed);
            ImGui::Text("Cycles: %llu", (unsigned long long)system_->get_total_cycles());
            ImGui::SameLine();
            ImGui::Text("FPS: %u", actual_fps_);
            ImGui::SameLine();
            ImGui::Text("Frame: %.2f ms", emu_us * 0.001);
            ImGui::SameLine();
            ImGui::Text("%s", emulation_paused_ ? "Paused" : 
                             emulation_running_ ? "Running" : "Stopped");
        } else {
            ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "No ROM loaded");
        }
    } else {
        ImGui::SameLine(ImGui::GetWindowWidth() - 200);
        ImGui::Text("No system loaded");
    }
    
    ImGui::EndMainMenuBar();
}

void SessionGUI::render_screen() {
    if (!system_) return;
    
    // Get viewport for fullscreen rendering
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    
    // Detect and update host DPI scale if needed
    ImGuiIO& io = ImGui::GetIO();
    if (host_dpi_scale_ <= 0.0f) {
        host_dpi_scale_ = io.DisplayFramebufferScale.x > 0.0f
                            ? io.DisplayFramebufferScale.x
                            : 1.0f;
    }
    
    // Fullscreen window flags
    // NoMouseInputs: the screen window is display-only; without this flag
    // ImGui sets WantCaptureMouse=true when the mouse hovers the display,
    // which blocks SDL mouse events from reaching peripheral devices
    // (e.g. lightpen needs mouse position and button state).
    ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoDecoration |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_NoMouseInputs;
    
    ImGui::Begin("##Screen", nullptr, flags);

    // ================================================================
    // Multi-display port switching — determine if the currently active
    // video output matches the port our display pipeline is connected to.
    // When they differ (e.g. C128 switched to 80-col VDC but pipeline
    // is wired to 40-col VIC-IIe), we suppress rendering and show a
    // "No Signal" overlay.  Pipeline frames are still drained to prevent
    // emu-thread stalls.
    //
    // Suppression only triggers when the user has manually selected a
    // different display source via the Display Source menu, OR when no
    // display device (monitor/CRT) is attached to the viewed port.
    // In "Auto" mode (display_source_override_ == -1) we always show
    // the pipeline's output — even if the hardware's active port differs —
    // because we may not have pixel output for the other port yet.
    // ================================================================
    bool display_suppressed = false;
    if (system_) {
        // Manual override: user explicitly selected a port that differs
        // from the one the pipeline is wired to.
        if (display_source_override_ >= 0 && connected_port_index_ >= 0 &&
            display_source_override_ != connected_port_index_) {
            display_suppressed = true;
        }

        // Check whether the viewed port has a display device attached.
        // For multi-output systems, check the specific viewed port.
        // For single-output systems, fall back to the global display_device_.
        if (!display_suppressed) {
            int viewed_port = (display_source_override_ >= 0)
                            ? display_source_override_ : connected_port_index_;
            if (viewed_port >= 0) {
                Port* p = system_->get_port(viewed_port);
                if (p && !p->get_attached_device())
                    display_suppressed = true;
            } else if (!display_device_) {
                display_suppressed = true;
            }
        }
    }

    // Read the latest framebuffer snapshot produced by the emulation thread.
    // Only re-upload the texture when a new frame is available; otherwise
    // the GPU keeps displaying the previously uploaded texture.
    bool have_new_frame = fb_new_frame_.exchange(false, std::memory_order_acquire);
    if (have_new_frame && signal_decoder_ && signal_decoder_->ready()) {
        // -----------------------------------------------------------
        // LOCKED SECTION — GPU texture upload.  Scanline decoders read
        // directly from claimed DisplayPipeline buffers (zero-copy);
        // release() frees the slot for reuse by the emu thread.
        // -----------------------------------------------------------
        {
            std::lock_guard<std::mutex> lock(fb_mutex_);
            bool uploaded = signal_decoder_->upload_snapshot();

            // Release the claimed DisplayPipeline buffer now that the
            // GL driver has consumed the data (glTexSubImage2D is sync).
            if (display_pipeline_)
                display_pipeline_->release();

            // Palette upload — signal decoders that need a palette
            // (Composite) get it here; indexed decoders already have it.
            if (uploaded && active_signal_type_ != VideoSignalType::Vector) {
                signal_decoder_->upload_palette(
                    system_->get_gpu_palette_data(), gpu_palette_size_);
            }
        }
    }

    // Dispatch by signal type: Vector → signal → indexed.
    // The active_signal_type_ determines the display path; the decoder
    // is always signal_decoder_.
    GLuint display_tex = 0;
    bool use_indexed_shader = false;
    bool use_signal = false;
    bool use_vector = false;

    if (signal_decoder_ && signal_decoder_->ready()) {
        switch (active_signal_type_) {
            case VideoSignalType::Vector:
                use_vector = true;
                break;
            case VideoSignalType::Composite:
            case VideoSignalType::RGBI:
            case VideoSignalType::SVideo:
            case VideoSignalType::RGB:
            case VideoSignalType::YPbPr:
            case VideoSignalType::Digital:
                if (signal_decoder_->display_height() > 0) {
                    display_tex = signal_decoder_->data_texture();
                    use_signal = true;
                }
                break;
            default:
                break;
        }
        // Fallback to indexed if no signal data yet
        if (!use_signal && !use_vector) {
            auto* idx = dynamic_cast<IndexedSignalDecoder*>(signal_decoder_.get());
            if (idx) {
                display_tex = idx->index_texture();
                use_indexed_shader = true;
            }
        }
    }

    // Calculate display dimensions (needed by all paths)
    // For rotated displays (CW90/CW270), swap guest dimensions so that
    // aspect ratio calculation reflects the on-screen orientation.
    bool is_portrait = (display_rotation_ == 1 || display_rotation_ == 3);
    const auto& hw_traits = system_->get_hardware_traits();
    bool is_pal = (hw_traits.timing.standard == VideoStandard::PAL);
    bool use_pixel_aspect = true;
    float guest_w = static_cast<float>(fb_width_);
    float guest_h = static_cast<float>(fb_height_);
    if (is_portrait)
        std::swap(guest_w, guest_h);
    float display_w = 0, display_h = 0, pos_x = 0, pos_y = 0;
    if (display_tex || use_vector) {
        // Portrait rotation: temporarily force ORIGINAL aspect ratio so the
        // swapped guest dimensions produce a portrait output.  Fixed ratios
        // like 4:3 are landscape assumptions that don't apply to rotated
        // arcade monitors.
        int saved_ar_mode = -1;
        if (is_portrait && aspect_ratio_mode_ != ASPECT_RATIO_ORIGINAL
                        && aspect_ratio_mode_ != ASPECT_RATIO_PIXEL_PERFECT) {
            saved_ar_mode = static_cast<int>(aspect_ratio_mode_);
            aspect_ratio_mode_ = ASPECT_RATIO_ORIGINAL;
        }
        calculate_display_dimensions(
            viewport->Size.x, viewport->Size.y,
            guest_w, guest_h,
            is_pal, use_pixel_aspect,
            &display_w, &display_h, &pos_x, &pos_y);
        if (saved_ar_mode >= 0)
            aspect_ratio_mode_ = static_cast<aspect_ratio_mode_t>(saved_ar_mode);
    }

    // ================================================================
    // Display suppressed — active port differs from connected port.
    // Show a centered "No Signal" message instead of the framebuffer.
    // The pipeline frames were already drained above to prevent stalls.
    // ================================================================
    if (display_suppressed) {
        const char* label = "No Signal";
        ImVec2 text_size = ImGui::CalcTextSize(label);
        ImVec2 center(viewport->Size.x * 0.5f - text_size.x * 0.5f,
                      viewport->Size.y * 0.5f - text_size.y * 0.5f);
        ImGui::SetCursorPos(center);
        ImGui::TextDisabled("%s", label);
        ImGui::End();
        return;
    }

    if (use_vector) {
        // ================================================================
        // Vector display — rendered via VectorSignalDecoder
        // ================================================================
        System::VectorDisplayConfig vdc;
        if (system_) vdc = system_->get_vector_display_config();

        auto* vdec = static_cast<VectorSignalDecoder*>(signal_decoder_.get());
        vdec->set_frame_params(io.DeltaTime,
                               vdc.phosphor_r, vdc.phosphor_g, vdc.phosphor_b,
                               vdc.color_palette);

        GLuint vec_tex = vdec->render_to_texture(
            static_cast<int>(display_w), static_cast<int>(display_h));

        // Apply post-processing (CRT or pass-through) to the persistence texture
        GLuint final_tex = vec_tex;
        if (display_panel_ && display_panel_->ready()) {
            final_tex = display_panel_->render(vec_tex,
                                               static_cast<float>(fb_width_),
                                               static_cast<float>(fb_height_),
                                               display_w, display_h,
                                               display_characteristics_,
                                               display_rotation_);
        }

        // Display the persistence FBO texture via ImGui
        ImGui::SetCursorPos(ImVec2(pos_x, pos_y));
        ImGui::Image((ImTextureID)(intptr_t)final_tex,
                     ImVec2(display_w, display_h));

        if (system_) {
            auto item_min = ImGui::GetItemRectMin();
            auto item_max = ImGui::GetItemRectMax();
            system_->set_display_screen_rect(
                item_min.x, item_min.y,
                item_max.x - item_min.x, item_max.y - item_min.y);
        }
    } else if (display_tex) {
        // ================================================================
        // Texture-based display (signal / indexed)
        // ================================================================

        // Determine rendering path:
        //   - Signal decoder with CRT → render_to_texture() (decoder owns FBO)
        //   - Signal decoder without CRT → bind_for_imgui() (inline in ImGui draw list)
        bool use_postprocess = use_crt_shader_ || use_lcd_shader_;
        bool decoder_fbo_path = use_postprocess && signal_decoder_ &&
                                (use_signal || use_indexed_shader);

        if (decoder_fbo_path && signal_decoder_->ready()) {
            // Decoder owns the FBO — render into its internal texture
            display_tex = signal_decoder_->render_to_texture(fb_width_, fb_height_);
        }

        // Apply post-processing (CRT or pass-through)
        GLuint output_tex = display_tex;
        if (display_panel_ && display_panel_->ready()) {
            output_tex = display_panel_->render(display_tex,
                                                static_cast<float>(fb_width_),
                                                static_cast<float>(fb_height_),
                                                display_w, display_h,
                                                display_characteristics_,
                                                display_rotation_);
        }

        // Non-FBO path: bind custom shader via ImGui draw callback
        bool inline_path = !decoder_fbo_path && !use_postprocess;
        if (inline_path && signal_decoder_ && (use_signal || use_indexed_shader)) {
            ImDrawList* draw_list = ImGui::GetWindowDrawList();
            signal_decoder_->bind_for_imgui(draw_list);
        }

        // Set cursor position and render
        ImGui::SetCursorPos(ImVec2(pos_x, pos_y));
        ImGui::Image((ImTextureID)(intptr_t)output_tex,
                    ImVec2(display_w, display_h));

        // Restore ImGui's default shader after our custom draw
        if (inline_path && (use_signal || use_indexed_shader)) {
            ImGui::GetWindowDrawList()->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
        }

        // Store display rect in SDL window coordinates for peripheral devices
        // (e.g. lightpen uses this to map mouse position to emulated screen)
        if (system_) {
            auto item_min = ImGui::GetItemRectMin();
            auto item_max = ImGui::GetItemRectMax();
            system_->set_display_screen_rect(
                item_min.x, item_min.y,
                item_max.x - item_min.x, item_max.y - item_min.y);
        }
    }
    
    ImGui::End();
}

void SessionGUI::render_memory_viewer() {
    if (!ImGui::Begin("Memory Viewer", &show_memory_viewer_)) {
        ImGui::End();
        return;
    }
    
    ImGui::Text("Memory viewer not yet implemented for generic systems");
    ImGui::Text("System-specific memory viewers can be added via system callbacks");
    
    ImGui::End();
}

void SessionGUI::render_settings() {
    if (!ImGui::Begin("Settings", &show_settings_, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        return;
    }
    
    if (system_) {
        // Blocking lock — the emu thread releases emu_mutex_ between frames
        // (and rapidly during its idle spin loop), so this typically acquires
        // within microseconds.  A try_to_lock here caused the window content
        // to flash on/off every frame.
        std::lock_guard<std::mutex> lock(emu_mutex_);

        ImGui::Text("System: %s", system_->get_descriptor().name);
        ImGui::Text("Description: %s", system_->get_descriptor().description);
        ImGui::Separator();
        
        // Hardware information
        const auto& traits = system_->get_hardware_traits();
        ImGui::Text("Display: %dx%d", 
                   traits.display.visible_width,
                   traits.display.visible_height);
        ImGui::Text("Format: %s",
                   traits.display.format == FramebufferFormat::MONOCHROME_1 ? "1-bit Monochrome" :
                   traits.display.format == FramebufferFormat::PALETTE_INDEXED_8 ? "8-bit Indexed" :
                   traits.display.format == FramebufferFormat::RGBA8888 ? "RGBA8888" : "Unknown");
        ImGui::Text("Palette Size: %d colors", (int)traits.display.palette_size);
        ImGui::Separator();
        
        // System-specific configuration UI
        ImGui::Text("System Configuration:");
        system_->render_configuration_ui();

        // Generic peripheral connector UI (available for all systems)
        system_->render_peripheral_port_ui();
    }
    
    ImGui::End();
}

void SessionGUI::render_about() {
    render_about_dialog_generic();
}

// ============================================================================
// Display Settings Panel
// ============================================================================

static const char* display_technology_name(device::display::DisplayTechnology t) {
    switch (t) {
        case device::display::DisplayTechnology::CRT_Shadow:     return "CRT (Shadow Mask)";
        case device::display::DisplayTechnology::CRT_Aperture:   return "CRT (Aperture Grille)";
        case device::display::DisplayTechnology::CRT_SlotMask:   return "CRT (Slot Mask)";
        case device::display::DisplayTechnology::CRT_Monochrome: return "CRT (Monochrome)";
        case device::display::DisplayTechnology::CRT_Vector:     return "CRT (Vector)";
        case device::display::DisplayTechnology::LCD:            return "LCD";
        case device::display::DisplayTechnology::LED:            return "LED";
        default: return "Unknown";
    }
}

static const char* phosphor_type_name(device::display::PhosphorType p) {
    switch (p) {
        case device::display::PhosphorType::P1:     return "P1 (Green, medium)";
        case device::display::PhosphorType::P4:     return "P4 (White, B&W TV)";
        case device::display::PhosphorType::P7:     return "P7 (Blue/Yellow, long)";
        case device::display::PhosphorType::P22:    return "P22 (Tricolor, standard)";
        case device::display::PhosphorType::P31:    return "P31 (Green, oscilloscope)";
        case device::display::PhosphorType::P39:    return "P39 (Green, long)";
        case device::display::PhosphorType::P43:    return "P43 (Green, military)";
        case device::display::PhosphorType::Custom: return "Custom";
        default: return "Unknown";
    }
}

static const char* lcd_panel_type_name(device::display::LCDPanelType t) {
    switch (t) {
        case device::display::LCDPanelType::STN:  return "STN";
        case device::display::LCDPanelType::DSTN: return "DSTN";
        case device::display::LCDPanelType::TN:   return "TN";
        case device::display::LCDPanelType::IPS:  return "IPS";
        default: return "Unknown";
    }
}

static const char* lcd_backlight_type_name(device::display::LCDBacklightType t) {
    switch (t) {
        case device::display::LCDBacklightType::None:               return "None (reflective)";
        case device::display::LCDBacklightType::Frontlight:         return "Frontlight";
        case device::display::LCDBacklightType::Electroluminescent: return "Electroluminescent";
        case device::display::LCDBacklightType::LED:                return "LED";
        case device::display::LCDBacklightType::CCFL:               return "CCFL";
        default: return "Unknown";
    }
}

static const char* lcd_subpixel_layout_name(device::display::LCDSubpixelLayout l) {
    switch (l) {
        case device::display::LCDSubpixelLayout::RGBStripe:  return "RGB Stripe";
        case device::display::LCDSubpixelLayout::BGRStripe:  return "BGR Stripe";
        case device::display::LCDSubpixelLayout::Monochrome: return "Monochrome";
        default: return "Unknown";
    }
}

// ============================================================================
// Emulation HUD (§11.4) — persistent semi-transparent corner overlay
// ============================================================================

void SessionGUI::render_emulation_hud() {
    const float pad = 10.0f;
    const ImGuiViewport* vp = ImGui::GetMainViewport();

    // Position in chosen corner
    ImVec2 pos;
    ImVec2 pivot;
    switch (hud_corner_) {
        case 0: // Top-left
            pos   = ImVec2(vp->WorkPos.x + pad, vp->WorkPos.y + pad);
            pivot = ImVec2(0.0f, 0.0f);
            break;
        default:
        case 1: // Top-right
            pos   = ImVec2(vp->WorkPos.x + vp->WorkSize.x - pad, vp->WorkPos.y + pad);
            pivot = ImVec2(1.0f, 0.0f);
            break;
        case 2: // Bottom-left
            pos   = ImVec2(vp->WorkPos.x + pad, vp->WorkPos.y + vp->WorkSize.y - pad);
            pivot = ImVec2(0.0f, 1.0f);
            break;
        case 3: // Bottom-right
            pos   = ImVec2(vp->WorkPos.x + vp->WorkSize.x - pad, vp->WorkPos.y + vp->WorkSize.y - pad);
            pivot = ImVec2(1.0f, 1.0f);
            break;
    }

    ImGui::SetNextWindowPos(pos, ImGuiCond_Always, pivot);
    ImGui::SetNextWindowBgAlpha(0.35f);

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration |
                             ImGuiWindowFlags_AlwaysAutoResize |
                             ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoFocusOnAppearing |
                             ImGuiWindowFlags_NoNav |
                             ImGuiWindowFlags_NoMove;

    if (ImGui::Begin("##EmulationHUD", nullptr, flags)) {
        // System name + status
        ImGui::TextColored(ImVec4(0.4f, 0.8f, 1.0f, 1.0f), "%s",
                           system_->get_descriptor().short_name);
        ImGui::SameLine();
        if (emulation_paused_) {
            ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.2f, 1.0f), "PAUSED");
        } else if (emulation_running_) {
            // Speed indicator — green if near 100%, yellow if throttled, red if too slow
            float speed = static_cast<float>(perf_metrics_.speed_percent);
            ImVec4 speed_col = (speed >= 98.0f)  ? ImVec4(0.3f, 0.9f, 0.3f, 1.0f) :
                               (speed >= 80.0f)  ? ImVec4(0.9f, 0.8f, 0.2f, 1.0f) :
                                                   ImVec4(0.9f, 0.3f, 0.3f, 1.0f);
            ImGui::TextColored(speed_col, "%.0f%%", speed);
        }

        // FPS and frame time
        {
            uint32_t emu_us = emu_frame_time_us_.load(std::memory_order_relaxed);
            ImGui::Text("FPS %u  %.2fms", actual_fps_, emu_us * 0.001f);
        }

        // Port status — show external ports with attached device names
        auto& ports = system_->get_ports();
        bool has_ext_ports = false;
        for (auto& p : ports) {
            if (p->get_definition().is_internal) continue;
            has_ext_ports = true;
        }
        if (has_ext_ports) {
            ImGui::Separator();
            for (auto& p : ports) {
                const auto& def = p->get_definition();
                if (def.is_internal) continue;
                auto* dev = p->get_attached_device();
                if (dev) {
                    ImGui::TextColored(ImVec4(0.5f, 0.7f, 0.5f, 1.0f), "\xe2\x97\x8f");  // ●
                    ImGui::SameLine();
                    ImGui::Text("%s", def.name);
                } else {
                    ImGui::TextColored(ImVec4(0.4f, 0.4f, 0.4f, 1.0f), "\xe2\x97\x8b");  // ○
                    ImGui::SameLine();
                    ImGui::TextDisabled("%s", def.name);
                }
            }
        }
    }
    ImGui::End();
}

void SessionGUI::render_display_settings() {
    if (!ImGui::Begin("Display Settings", &show_display_settings_,
                      ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        return;
    }

    if (!display_device_) {
        ImGui::TextDisabled("No display device attached.");
        ImGui::End();
        return;
    }

    // --- Display device selector ---
    ImGui::Text("Monitor: %s", display_device_->get_name());

    // Determine the signal type the system's video port outputs
    device::display::video_signal_mask_t port_signal_mask = 0;
    if (system_) {
        const auto& ports = system_->get_ports();
        for (const auto& port : ports) {
            if (port->get_attached_device() == display_device_) {
                // Map port type to the signal mask it carries
                switch (port->get_type()) {
                    case PortType::VIDEO_COMPOSITE: port_signal_mask = device::display::VideoSignalMask::Composite; break;
                    case PortType::VIDEO_SVIDEO:    port_signal_mask = device::display::VideoSignalMask::SVideo; break;
                    case PortType::VIDEO_RGB:       port_signal_mask = device::display::VideoSignalMask::RGB; break;
                    case PortType::VIDEO_RGBI:      port_signal_mask = device::display::VideoSignalMask::RGBI; break;
                    default: break;
                }
                break;
            }
        }
    }
    // If no port found (passive device), use the active signal type
    if (port_signal_mask == 0) {
        port_signal_mask = device::display::video_signal_bit(active_signal_type_);
    }

    // Combo to switch between available display presets — filtered by signal compatibility
    static const char* preset_ids[]   = {"direct_output", "crt_tv", "crt_1702", "crt_1902", "crt_rgb", "crt_green", "crt_amber"};
    static const char* preset_names[] = {"Direct Output", "Color TV", "Commodore 1702", "Commodore 1902A", "RGB Monitor", "Green Monitor", "Amber Monitor"};
    static constexpr int preset_count = 7;

    // Build filtered list of compatible presets
    int filtered_indices[preset_count];
    int filtered_count = 0;
    for (int i = 0; i < preset_count; i++) {
        device::display::GenericCRT probe(static_cast<device::display::CRTPreset>(i));
        if (probe.get_accepted_video_signals() & port_signal_mask) {
            filtered_indices[filtered_count++] = i;
        }
    }

    int current_preset = -1;
    int current_filtered = -1;
    for (int i = 0; i < preset_count; i++) {
        if (std::strcmp(display_device_->get_id(), preset_ids[i]) == 0) {
            current_preset = i;
            break;
        }
    }
    for (int fi = 0; fi < filtered_count; fi++) {
        if (filtered_indices[fi] == current_preset) {
            current_filtered = fi;
            break;
        }
    }

    // Build combined label string for combo
    char combo_labels[512] = {};
    int offset = 0;
    for (int fi = 0; fi < filtered_count; fi++) {
        int len = snprintf(combo_labels + offset, sizeof(combo_labels) - offset,
                           "%s", preset_names[filtered_indices[fi]]);
        offset += len + 1;
    }

    if (ImGui::Combo("Preset", &current_filtered, combo_labels)) {
        if (current_filtered >= 0 && current_filtered < filtered_count && system_) {
            int sel = filtered_indices[current_filtered];

            // Save current device's settings before switching
            if (display_device_ && display_device_->get_id()) {
                device_settings_cache_[display_device_->get_id()] = display_characteristics_;
            }

            // Find the port that has the current display attached (if any)
            int display_port_idx = -1;
            const auto& ports = system_->get_ports();
            for (int i = 0; i < static_cast<int>(ports.size()); i++) {
                if (ports[i]->get_attached_device() == display_device_) {
                    display_port_idx = i;
                    break;
                }
            }

            if (display_port_idx >= 0) {
                // Port-attached display: proper detach-old / create-new / attach cycle
                system_->attach_device_to_port(display_port_idx, preset_ids[sel]);
            } else {
                // Passive owned device (not port-attached): swap in owned_devices_
                auto new_dev = DeviceRegistry::instance().create_device(preset_ids[sel]);
                if (new_dev) {
                    auto& devices = system_->get_owned_devices_mutable();
                    devices.erase(
                        std::remove_if(devices.begin(), devices.end(),
                                       [this](const std::unique_ptr<PeripheralDevice>& p) {
                                           return p.get() == display_device_;
                                       }),
                        devices.end());
                    devices.push_back(std::move(new_dev));
                }
            }
            // Re-scan ports/owned devices to update cached pointers.
            // refresh_display_device() also auto-toggles CRT post-processing.
            refresh_display_device();
        }
    }

    ImGui::Separator();

    // --- Display characteristics (read-only info) ---
    auto& dc = display_characteristics_;
    ImGui::Text("Technology: %s", display_technology_name(dc.technology));
    if (dc.technology == device::display::DisplayTechnology::LCD) {
        ImGui::Text("Panel: %s, %s", lcd_panel_type_name(dc.lcd.panel_type),
                     lcd_backlight_type_name(dc.lcd.backlight_type));
    } else {
        ImGui::Text("Phosphor: %s", phosphor_type_name(dc.phosphor.type));
    }
    ImGui::Text("Screen: %.0f\" diagonal, %.0f:%.0f",
                dc.diagonal,
                dc.aspect > 1.0f ? dc.aspect : 1.0f,
                dc.aspect > 1.0f ? 1.0f : 1.0f / dc.aspect);

    ImGui::Separator();

    // --- Adjustable parameters ---
    bool is_crt = (dc.technology != device::display::DisplayTechnology::LCD
                && dc.technology != device::display::DisplayTechnology::LED);
    bool is_lcd = (dc.technology == device::display::DisplayTechnology::LCD);

    // CRT post-processing toggle — swap display panel when changed (CRT only)
    if (is_crt) {
        bool prev_crt = use_crt_shader_;
        ImGui::Checkbox("CRT Post-Processing", &use_crt_shader_);
        if (use_crt_shader_ != prev_crt) {
            if (use_crt_shader_) {
                auto panel = std::make_unique<CRTPanel>();
                if (panel->create(fb_width_, fb_height_)) {
                    display_panel_ = std::move(panel);
                } else {
                    use_crt_shader_ = false;  // fallback
                }
            }
            if (!use_crt_shader_) {
                auto panel = std::make_unique<DirectPanel>();
                panel->create(fb_width_, fb_height_);
                display_panel_ = std::move(panel);
            }
        }
    }

    // LCD post-processing toggle (LCD only)
    if (is_lcd) {
        bool prev_lcd = use_lcd_shader_;
        ImGui::Checkbox("LCD Post-Processing", &use_lcd_shader_);
        if (use_lcd_shader_ != prev_lcd) {
            if (use_lcd_shader_) {
                auto panel = std::make_unique<LCDPanel>();
                if (panel->create(fb_width_, fb_height_)) {
                    display_panel_ = std::move(panel);
                } else {
                    use_lcd_shader_ = false;
                }
            }
            if (!use_lcd_shader_) {
                auto panel = std::make_unique<DirectPanel>();
                panel->create(fb_width_, fb_height_);
                display_panel_ = std::move(panel);
            }
        }
    }

    // Reset buttons
    if (ImGui::Button("Reset Zoom/Pan")) {
        display_zoom_ = 1.0f;
        display_pan_x_ = 0.0f;
        display_pan_y_ = 0.0f;
    }
    ImGui::SameLine();
    if (ImGui::Button("Reset to Preset Defaults")) {
        auto* crt = dynamic_cast<device::display::GenericCRT*>(display_device_);
        auto* lcd = dynamic_cast<device::display::GenericLCD*>(display_device_);
        if (crt) {
            device::display::GenericCRT fresh(crt->get_preset());
            crt->mutable_characteristics() = fresh.get_display_characteristics();
            dc = crt->get_display_characteristics();
            device_settings_cache_.erase(crt->get_id());
        } else if (lcd) {
            device::display::GenericLCD fresh(lcd->get_preset());
            lcd->mutable_characteristics() = fresh.get_display_characteristics();
            dc = lcd->get_display_characteristics();
            device_settings_cache_.erase(lcd->get_id());
        }
    }

    bool changed = false;

    // --- View controls ---
    changed |= ImGui::SliderFloat("Zoom##disp", &display_zoom_, 0.25f, 4.0f, "%.2fx");
    changed |= ImGui::SliderFloat("Pan X##disp", &display_pan_x_, -1.0f, 1.0f, "%.2f");
    changed |= ImGui::SliderFloat("Pan Y##disp", &display_pan_y_, -1.0f, 1.0f, "%.2f");

    ImGui::Separator();

    // --- Display (top-level scalars) ---
    if (ImGui::TreeNodeEx("Display", ImGuiTreeNodeFlags_DefaultOpen)) {
        changed |= ImGui::SliderFloat("Brightness", &dc.brightness, 0.5f, 2.0f, "%.2f");
        changed |= ImGui::SliderFloat("Contrast",   &dc.contrast,   0.5f, 2.0f, "%.2f");
        changed |= ImGui::SliderFloat("Gamma",      &dc.gamma,      1.0f, 3.0f, "%.2f");
        changed |= ImGui::SliderFloat("Color Temp (K)", &dc.color_temp, 3000.0f, 12000.0f, "%.0f");
        changed |= ImGui::SliderFloat("Dot Pitch (mm)", &dc.dot_pitch, 0.1f, 1.0f, "%.2f");
        ImGui::TreePop();
    }

    // CRT-only groups
    if (is_crt) {
        // --- Phosphor ---
        if (ImGui::TreeNode("Phosphor")) {
            const char* phosphor_names[] = {
                "P1 (Green)", "P4 (White)", "P7 (Blue/Yellow)", "P22 (Tricolor)",
                "P31 (Green)", "P39 (Green LP)", "P43 (Green Mil)", "Custom"
            };
            int ptype = static_cast<int>(dc.phosphor.type);
            if (ImGui::Combo("Type##phos", &ptype, phosphor_names, IM_ARRAYSIZE(phosphor_names))) {
                dc.phosphor.type = static_cast<device::display::PhosphorType>(ptype);
                // Auto-set glow color from phosphor type
                phosphor_tint_rgb(dc.phosphor.type,
                    dc.phosphor.glow_color[0],
                    dc.phosphor.glow_color[1],
                    dc.phosphor.glow_color[2]);
                changed = true;
            }
            changed |= ImGui::ColorEdit3("Glow Color", dc.phosphor.glow_color);
            changed |= ImGui::SliderFloat("Persistence (ms)", &dc.phosphor.persistence, 0.0f, 100.0f, "%.1f");
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
                ImGui::SetTooltip("Phosphor decay time — higher values blend consecutive frames\n"
                                  "(useful for demos with intentional sprite flicker)");
            ImGui::BeginDisabled();
            ImGui::SliderFloat("Bloom Radius", &dc.phosphor.bloom_radius, 0.0f, 5.0f, "%.2f");
            ImGui::SliderFloat("Bloom Threshold", &dc.phosphor.bloom_threshold, 0.0f, 1.0f, "%.2f");
            const char* decay_names[] = { "Exponential", "Linear" };
            int dcurve = static_cast<int>(dc.phosphor.decay_curve);
            ImGui::Combo("Decay Curve", &dcurve, decay_names, IM_ARRAYSIZE(decay_names));
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
                ImGui::SetTooltip("Not yet implemented in shader");
            ImGui::TreePop();
        }

        // --- Beam ---
        if (ImGui::TreeNode("Beam")) {
            ImGui::BeginDisabled();
            ImGui::SliderFloat("Width",    &dc.beam.width,    0.1f, 2.0f, "%.2f");
            ImGui::SliderFloat("Softness", &dc.beam.softness, 0.0f, 1.0f, "%.2f");
            ImGui::SliderFloat("Pincushion", &dc.beam.pincushion, 0.0f, 0.2f, "%.3f");
            ImGui::SliderFloat("H Linearity", &dc.beam.h_linearity, 0.9f, 1.0f, "%.3f");
            ImGui::SliderFloat("V Linearity", &dc.beam.v_linearity, 0.9f, 1.0f, "%.3f");
            ImGui::EndDisabled();
            changed |= ImGui::SliderFloat2("Convergence (edge, center)", dc.beam.convergence_error, 0.0f, 2.0f, "%.2f");
            ImGui::BeginDisabled();
            if (ImGui::TreeNode("Corner Pin")) {
                ImGui::SliderFloat4("TL/TR/BL/BR", dc.beam.corner_pin, -0.05f, 0.05f, "%.3f");
                ImGui::TreePop();
            }
            ImGui::EndDisabled();
            ImGui::TreePop();
        }

        // --- Mask ---
        if (ImGui::TreeNode("Shadow Mask")) {
            const char* mask_names[] = { "Shadow", "Aperture", "Slot Mask" };
            int mpat = static_cast<int>(dc.mask.pattern);
            if (ImGui::Combo("Pattern", &mpat, mask_names, IM_ARRAYSIZE(mask_names))) {
                dc.mask.pattern = static_cast<device::display::MaskPattern>(mpat);
                changed = true;
            }
            changed |= ImGui::SliderFloat("Opacity",    &dc.mask.opacity,         0.0f, 1.0f, "%.2f");
            changed |= ImGui::SliderFloat("Triad Size", &dc.mask.triad_size,      0.5f, 3.0f, "%.2f");
            changed |= ImGui::SliderFloat("Slot Width", &dc.mask.slot_mask_width,  0.0f, 1.0f, "%.2f");
            ImGui::TreePop();
        }

        // --- Scanlines ---
        if (ImGui::TreeNode("Scanlines")) {
            changed |= ImGui::SliderFloat("Gap",      &dc.scanlines.gap,      0.0f, 1.0f, "%.2f");
            changed |= ImGui::SliderFloat("Strength", &dc.scanlines.strength, 0.0f, 1.0f, "%.2f");
            changed |= ImGui::SliderFloat("Phase",    &dc.scanlines.phase,    -1.0f, 1.0f, "%.2f");
            changed |= ImGui::Checkbox("Interlace",   &dc.scanlines.interlace);
            ImGui::TreePop();
        }

        // --- Optics ---
        if (ImGui::TreeNode("Optics")) {
            changed |= ImGui::SliderFloat("Curvature",    &dc.optics.curvature,           0.0f, 1.0f, "%.2f");
            changed |= ImGui::SliderFloat("Vignette",     &dc.optics.vignette_strength,   0.0f, 1.0f, "%.2f");
            ImGui::BeginDisabled();
            ImGui::SliderFloat("Reflection",   &dc.optics.reflection_strength, 0.0f, 0.5f, "%.2f");
            ImGui::SliderFloat("Edge Glow",    &dc.optics.edge_glow,           0.0f, 0.3f, "%.2f");
            ImGui::EndDisabled();
            changed |= ImGui::ColorEdit3("Glass Tint",    dc.optics.glass_tint);
            ImGui::TreePop();
        }

        // --- Signal ---
        if (ImGui::TreeNode("Signal")) {
            ImGui::BeginDisabled();
            ImGui::SliderFloat("Bandwidth (MHz)",   &dc.signal.bandwidth,          1.0f, 10.0f, "%.1f");
            ImGui::EndDisabled();
            changed |= ImGui::SliderFloat("Noise",             &dc.signal.noise_level,        0.0f, 0.2f,  "%.3f");
            changed |= ImGui::SliderFloat("Hum Bar",           &dc.signal.hum_bar_strength,   0.0f, 0.2f,  "%.3f");
            changed |= ImGui::SliderFloat("Ghosting",          &dc.signal.ghosting_strength,  0.0f, 0.3f,  "%.3f");
            changed |= ImGui::SliderFloat("Chroma Phase (\xC2\xB0)", &dc.signal.chroma_phase_error, -10.0f, 10.0f, "%.1f");
            changed |= ImGui::SliderFloat("Sync Stability",    &dc.signal.sync_stability,     0.5f, 1.0f,  "%.3f");
            ImGui::TreePop();
        }
    }

    // LCD-only groups
    if (is_lcd) {
        // --- Pixel Grid ---
        if (ImGui::TreeNode("Pixel Grid")) {
            changed |= ImGui::SliderFloat("Grid Opacity",    &dc.lcd.pixel_grid_opacity, 0.0f, 1.0f, "%.2f");
            changed |= ImGui::SliderFloat("Grid Line Width", &dc.lcd.pixel_grid_width,   0.01f, 0.5f, "%.2f");
            changed |= ImGui::SliderFloat("Subpixel Opacity", &dc.lcd.subpixel_opacity,  0.0f, 1.0f, "%.2f");
            ImGui::Text("Layout: %s", lcd_subpixel_layout_name(dc.lcd.subpixel_layout));
            if (dc.lcd.pixel_pitch_mm > 0.0f)
                ImGui::Text("Pixel Pitch: %.2f mm", dc.lcd.pixel_pitch_mm);
            ImGui::TreePop();
        }

        // --- Backlight ---
        if (dc.lcd.backlight_type != device::display::LCDBacklightType::None) {
            if (ImGui::TreeNode("Backlight")) {
                changed |= ImGui::SliderFloat("Brightness",  &dc.lcd.backlight_brightness, 0.0f, 1.0f, "%.2f");
                changed |= ImGui::SliderFloat("Bleed",       &dc.lcd.backlight_bleed,      0.0f, 1.0f, "%.2f");
                changed |= ImGui::SliderFloat("Uniformity",  &dc.lcd.backlight_uniformity, 0.0f, 1.0f, "%.2f");
                ImGui::TreePop();
            }
        }

        // --- Response / Ghosting ---
        if (ImGui::TreeNode("Response")) {
            ImGui::Text("Response Time: %.1f ms (GtG)", dc.lcd.response_time_ms);
            changed |= ImGui::SliderFloat("Ghosting", &dc.lcd.ghosting_strength, 0.0f, 1.0f, "%.2f");
            ImGui::TreePop();
        }

        // --- Color ---
        if (ImGui::TreeNode("Color")) {
            changed |= ImGui::ColorEdit3("Panel Tint", dc.lcd.color_tint);
            changed |= ImGui::SliderFloat("Saturation", &dc.lcd.color_saturation, 0.0f, 2.0f, "%.2f");
            ImGui::TreePop();
        }

        // --- Optical Properties ---
        if (ImGui::TreeNode("Optics##lcd")) {
            changed |= ImGui::SliderFloat("Viewing Angle Falloff", &dc.lcd.viewing_angle_falloff, 0.0f, 1.0f, "%.2f");
            changed |= ImGui::SliderFloat("Black Level",           &dc.lcd.black_level,           0.0f, 0.1f, "%.3f");
            changed |= ImGui::SliderFloat("Reflection",            &dc.lcd.reflection_strength,   0.0f, 1.0f, "%.2f");
            ImGui::TreePop();
        }
    }

    if (changed) {
        // Push adjustments back to the device
        auto* crt = dynamic_cast<device::display::GenericCRT*>(display_device_);
        auto* lcd = dynamic_cast<device::display::GenericLCD*>(display_device_);
        if (crt) {
            crt->mutable_characteristics() = dc;
        } else if (lcd) {
            lcd->mutable_characteristics() = dc;
        }
    }

    ImGui::Separator();
    ImGui::Text("Accepted signals:");
    device::display::video_signal_mask_t mask = display_device_->get_accepted_video_signals();
    if (mask & device::display::VideoSignalMask::Composite) ImGui::BulletText("Composite");
    if (mask & device::display::VideoSignalMask::SVideo)    ImGui::BulletText("S-Video");
    if (mask & device::display::VideoSignalMask::RGB)       ImGui::BulletText("RGB");
    if (mask & device::display::VideoSignalMask::RGBI)      ImGui::BulletText("RGBI");
    if (mask & device::display::VideoSignalMask::YPbPr)     ImGui::BulletText("Component (YPbPr)");
    if (mask & device::display::VideoSignalMask::Digital)   ImGui::BulletText("Digital");
    if (mask & device::display::VideoSignalMask::Vector)    ImGui::BulletText("Vector");
    if (display_device_->has_builtin_speakers()) {
        ImGui::BulletText("Built-in speaker");
        ImGui::Separator();
        bool speaker_sim = use_speaker_sim_.load(std::memory_order_relaxed);
        if (ImGui::Checkbox("Speaker Simulation", &speaker_sim))
            use_speaker_sim_.store(speaker_sim, std::memory_order_relaxed);
        if (speaker_sim) {
            ImGui::TextDisabled("  LP 5 kHz / HP 150 Hz / resonance 1 kHz");
        }
    }

    ImGui::End();
}

void SessionGUI::refresh_display_device() {
    if (!system_) return;

    // Scan ports first (port-attached displays take priority)
    device::display::DisplayDevice* found = nullptr;
    for (const auto& port : system_->get_ports()) {
        auto* dev = port->get_attached_device();
        if (dev) {
            auto* dd = dynamic_cast<device::display::DisplayDevice*>(dev);
            if (dd) { found = dd; break; }
        }
    }
    // Fall back to passive owned devices
    if (!found) {
        for (const auto& dev : system_->get_owned_devices()) {
            auto* dd = dynamic_cast<device::display::DisplayDevice*>(dev.get());
            if (dd) { found = dd; break; }
        }
    }

    const char* found_id = found ? found->get_id() : "";
    if (found_id == cached_display_id_) return;  // same device type — no change

    // Save current device's adjusted settings before switching away
    if (!cached_display_id_.empty()) {
        device_settings_cache_[cached_display_id_] = display_characteristics_;
    }

    cached_display_id_ = found_id;
    display_device_ = found;

    // Restore cached settings for the new device, or use factory defaults
    auto it = device_settings_cache_.find(cached_display_id_);
    if (it != device_settings_cache_.end()) {
        display_characteristics_ = it->second;
        // Push cached settings back to the device
        auto* crt = dynamic_cast<device::display::GenericCRT*>(found);
        auto* lcd = dynamic_cast<device::display::GenericLCD*>(found);
        if (crt) crt->mutable_characteristics() = display_characteristics_;
        else if (lcd) lcd->mutable_characteristics() = display_characteristics_;
    } else {
        display_characteristics_ = found
            ? found->get_display_characteristics()
            : device::display::DisplayCharacteristics{};
    }

    display_has_speakers_.store(
        found ? found->has_builtin_speakers() : false,
        std::memory_order_relaxed);

    // Auto-toggle post-processing based on display technology
    auto tech = display_characteristics_.technology;
    bool want_crt = (tech != device::display::DisplayTechnology::LCD
                  && tech != device::display::DisplayTechnology::LED);
    bool want_lcd = (tech == device::display::DisplayTechnology::LCD);

    // Re-create display panel if mode changed
    if (want_crt != use_crt_shader_ || want_lcd != use_lcd_shader_) {
        use_crt_shader_ = want_crt;
        use_lcd_shader_ = want_lcd;
        if (use_crt_shader_) {
            auto panel = std::make_unique<CRTPanel>();
            if (panel->create(fb_width_, fb_height_)) {
                display_panel_ = std::move(panel);
            } else {
                use_crt_shader_ = false;
            }
        } else if (use_lcd_shader_) {
            auto panel = std::make_unique<LCDPanel>();
            if (panel->create(fb_width_, fb_height_)) {
                display_panel_ = std::move(panel);
            } else {
                use_lcd_shader_ = false;
            }
        }
        if (!use_crt_shader_ && !use_lcd_shader_) {
            auto panel = std::make_unique<DirectPanel>();
            panel->create(fb_width_, fb_height_);
            display_panel_ = std::move(panel);
        }
    }
}

// ----------------------------------------------------------------------------
// rebuild_signal_pipeline — hot-swap signal decoder + display pipeline
//
// Called from render_frame() when the system's active video signal type
// changes at runtime (e.g. C128 40/80 toggle switches between VIC-IIe
// Composite and VDC RGBI).  Pauses emulation briefly to safely disconnect
// the old pipeline and reconnect to the new video port.
// ----------------------------------------------------------------------------

void SessionGUI::rebuild_signal_pipeline() {
    if (!system_) return;

    VideoSignalType new_type = system_->get_video_signal_type();
    if (new_type == active_signal_type_) return;  // no change

    log_info("Signal type changed: %s → %s\n",
             signal_type_name(active_signal_type_),
             signal_type_name(new_type));

    // Pause emulation to safely disconnect the pipeline.
    // The emu thread holds emu_mutex_ during run_frame(); pausing +
    // locking ensures no concurrent writes to the pipeline buffers.
    bool was_running = emulation_running_.load();
    if (was_running)
        emulation_paused_.store(true);

    // Lock emu_mutex_ for the entire rebuild — if the emu thread is
    // mid-frame, this blocks until it finishes.  With paused=true the
    // emu thread won't start another frame.
    //
    // Also lock fb_mutex_ to prevent the emu thread's snapshot code
    // (which runs AFTER releasing emu_mutex_) from accessing
    // signal_decoder_ / display_pipeline_ while we swap them.
    std::lock_guard<std::mutex> lock(emu_mutex_);
    std::lock_guard<std::mutex> fb_lock(fb_mutex_);

    // 1. Disconnect old display pipeline
    if (display_pipeline_) {
        display_pipeline_->disconnect();
        display_pipeline_.reset();
    }

    // 2. Update cached signal type
    active_signal_type_ = new_type;
    connected_port_index_ = system_->get_primary_video_port_index();

    // Determine which port index we should actually show.
    // In auto-follow mode, get_active_video_port_index() reflects hardware state.
    int target_port = (display_source_override_ >= 0)
                    ? display_source_override_
                    : system_->get_active_video_port_index();
    if (target_port >= 0)
        connected_port_index_ = target_port;

    // 3. Recreate signal decoder for the new signal type
    switch (new_type) {
        case VideoSignalType::Composite:
        case VideoSignalType::SVideo: {
            CompositeShaderVariant variant = (new_type == VideoSignalType::SVideo)
                ? CompositeShaderVariant::SVideo
                : CompositeShaderVariant::Standard;
            auto decoder = std::make_unique<CompositeSignalDecoder>(variant);
            if (decoder->create()) {
                signal_decoder_ = std::move(decoder);
                system_->set_video_bridge_suppressed(true);
            }
            break;
        }
        case VideoSignalType::RGBI: {
            auto decoder = std::make_unique<CompositeSignalDecoder>(CompositeShaderVariant::Standard);
            if (decoder->create()) {
                signal_decoder_ = std::move(decoder);
                system_->set_video_bridge_suppressed(true);
            }
            break;
        }
        case VideoSignalType::RGB:
        case VideoSignalType::YPbPr:
        case VideoSignalType::Digital: {
            RGBShaderVariant variant = (new_type == VideoSignalType::YPbPr)
                ? RGBShaderVariant::YPbPr : RGBShaderVariant::Standard;
            auto decoder = std::make_unique<RGBSignalDecoder>(variant);
            if (decoder->create()) {
                signal_decoder_ = std::move(decoder);
                system_->set_video_bridge_suppressed(true);
            }
            break;
        }
        default:
            break;
    }

    // 4. Create and connect new display pipeline to the appropriate port
    if (void* port_ptr = system_->get_video_port_ptr()) {
        switch (new_type) {
            case VideoSignalType::Composite:
            case VideoSignalType::SVideo: {
                auto* port = static_cast<CompositeVideoPort*>(port_ptr);
                auto pipeline = std::make_unique<CompositeDisplayPipeline>();
                pipeline->connect(*port);
                display_pipeline_ = std::move(pipeline);
                break;
            }
            case VideoSignalType::RGBI: {
                auto* port = static_cast<RGBIVideoPort*>(port_ptr);
                auto pipeline = std::make_unique<RGBIDisplayPipeline>();
                pipeline->connect(*port);
                display_pipeline_ = std::move(pipeline);
                break;
            }
            case VideoSignalType::RGB:
            case VideoSignalType::YPbPr:
            case VideoSignalType::Digital: {
                auto* port = static_cast<RGBVideoPort*>(port_ptr);
                auto pipeline = std::make_unique<RGBDisplayPipeline>();
                pipeline->connect(*port);
                display_pipeline_ = std::move(pipeline);
                break;
            }
            default:
                break;
        }
    }

    // 5. Rebind so the active port writes to last_frame_data_
    system_->rebind_active_video_output();

    // 6. Clear stale frame notification — the old pipeline's data is gone.
    //    The emu thread will produce a fresh frame after resume.
    fb_new_frame_.store(false, std::memory_order_release);

    // 7. Resume emulation
    if (was_running) {
        emulation_paused_.store(false);
    }

    // Refresh display device — the new port may have a different monitor
    refresh_display_device();

    log_info("Signal pipeline rebuilt for %s\n", signal_type_name(new_type));
}

// ============================================================================
// System Control
// ============================================================================

void SessionGUI::reset_emulation() {
    if (system_) {
        // Stop the emu thread so we have exclusive access to system_
        stop_emu_thread();

        system_->reset();
        total_frames_.store(0);
        reset_frame_pacing();

        // Restart thread and ensure emulation is running
        emulation_running_.store(true);
        emulation_paused_.store(false);
        start_emu_thread();
        log_info("System reset\n");
    }
}

void SessionGUI::step_emulation() {
    if (system_ && emulation_paused_.load()) {
        std::lock_guard<std::mutex> lock(emu_mutex_);
        system_->tick();
        // Snapshot the index framebuffer so the GUI sees the result
        {
            std::lock_guard<std::mutex> flock(fb_mutex_);
            if (signal_decoder_) {
                auto* idx = dynamic_cast<IndexedSignalDecoder*>(signal_decoder_.get());
                if (idx && idx->index_framebuffer()) {
                    idx->snapshot_index(idx->index_framebuffer(),
                                        fb_width_, fb_height_);
                    fb_new_frame_.store(true, std::memory_order_release);
                }
            }
        }
        log_info("Single step executed\n");
    }
}

// ============================================================================
// Helper Functions
// ============================================================================

void SessionGUI::update_window_title() {
    if (!system_) {
        if (last_window_title_ != "cermu") {
            last_window_title_ = "cermu";
            SDL_SetWindowTitle(get_window(), "cermu");
        }
        return;
    }

    // Build: cermu - {system} [{mode}] - {title} {subtitle}
    std::string buf = "cermu - ";
    buf += system_->get_descriptor().short_name;

    const char* mode = system_->get_mode_label();
    if (mode) {
        buf += " [";
        buf += mode;
        buf += "]";
    }

    const auto& title = system_->get_program_title();
    if (!title.empty()) {
        buf += " - ";
        buf += title;
    }

    std::string subtitle = system_->get_subtitle_info();
    if (!subtitle.empty()) {
        buf += " ";
        buf += subtitle;
    }

    // Only call SDL if the title actually changed
    if (buf != last_window_title_) {
        last_window_title_ = buf;
        SDL_SetWindowTitle(get_window(), buf.c_str());
    }
}

void SessionGUI::allocate_framebuffer() {
    if (!system_) return;
    
    // Get display dimensions from system
    const auto& traits = system_->get_hardware_traits();
    fb_width_ = traits.display.visible_width;
    fb_height_ = traits.display.visible_height;
    display_rotation_ = static_cast<int>(traits.display.rotation);
    
    size_t fb_bytes = static_cast<size_t>(fb_width_) * fb_height_ * sizeof(uint32_t);

    // Allocate framebuffer (written by emulation thread via run_frame)
    framebuffer_ = new uint32_t[fb_width_ * fb_height_];
    memset(framebuffer_, 0, fb_bytes);
    
    // Give the live buffer to the system
    system_->set_framebuffer(framebuffer_, fb_width_, fb_height_);

    // Resize the temporary audio buffer for the emu thread
    // Enough for ~2 frames at 44100 Hz / 50 fps = 1764 samples, rounded up
    emu_audio_tmp_.resize(2048);

    // Cache the system's signal type for emu thread dispatch
    active_signal_type_ = system_->get_video_signal_type();

    // Cache which port the display pipeline is connected to.
    // For multi-display systems (C128: VIC-IIe + VDC), this identifies
    // the port that actually produces pixels into our framebuffer.
    connected_port_index_ = system_->get_primary_video_port_index();

    // Look up the active display device from ports and owned peripherals.
    // Port-attached displays take priority over passive owned devices.
    display_device_ = nullptr;
    for (const auto& port : system_->get_ports()) {
        auto* dev = port->get_attached_device();
        if (dev) {
            auto* dd = dynamic_cast<device::display::DisplayDevice*>(dev);
            if (dd) {
                display_device_ = dd;
                display_characteristics_ = dd->get_display_characteristics();
                break;
            }
        }
    }
    if (!display_device_) {
        for (const auto& dev : system_->get_owned_devices()) {
            auto* dd = dynamic_cast<device::display::DisplayDevice*>(dev.get());
            if (dd) {
                display_device_ = dd;
                display_characteristics_ = dd->get_display_characteristics();
                break;
            }
        }
    }
    if (!display_device_) {
        display_characteristics_ = device::display::DisplayCharacteristics{};  // defaults
    }
    display_has_speakers_.store(
        display_device_ ? display_device_->has_builtin_speakers() : false,
        std::memory_order_relaxed);
    cached_display_id_ = display_device_ ? display_device_->get_id() : "";

    // Auto-set post-processing mode based on initial display technology
    {
        auto tech = display_characteristics_.technology;
        use_crt_shader_ = (tech != device::display::DisplayTechnology::LCD
                        && tech != device::display::DisplayTechnology::LED);
        use_lcd_shader_ = (tech == device::display::DisplayTechnology::LCD);
    }

    if (window_) {
        // GPU indexed palette rendering — always available (every system has
        // a palette).  IndexedSignalDecoder owns the R8 index buffers,
        // shader, and palette texture.  If a signal decoder is created below
        // (Composite/RGB), it takes over signal_decoder_ and the indexed
        // path becomes inactive.
        {
            gpu_palette_size_ = system_->get_gpu_palette_size();

            auto idx_dec = std::make_unique<IndexedSignalDecoder>(fb_width_, fb_height_);
            if (idx_dec->create()) {
                uint8_t* live_buf = idx_dec->allocate_index_buffers();
                system_->set_index_buffer(live_buf);
                idx_dec->upload_palette(
                    system_->get_gpu_palette_data(), gpu_palette_size_);
                signal_decoder_ = std::move(idx_dec);
                log_info("GPU indexed palette rendering enabled (%d colors)\n",
                       gpu_palette_size_);
            } else {
                log_info("GPU indexed palette rendering FAILED\n");
            }
        }

        // ================================================================
        // Signal-type-specific GPU pipeline setup
        // ================================================================

        switch (active_signal_type_) {
            case VideoSignalType::Composite:
            case VideoSignalType::RGBI:
            case VideoSignalType::SVideo: {
                // Select shader variant
                CompositeShaderVariant variant = CompositeShaderVariant::Standard;
                if (active_signal_type_ == VideoSignalType::SVideo)
                    variant = CompositeShaderVariant::SVideo;

                auto decoder = std::make_unique<CompositeSignalDecoder>(variant);
                if (decoder->create()) {
                    signal_decoder_ = std::move(decoder);
                    system_->set_video_bridge_suppressed(true);
                    log_info("GPU signal reconstruction enabled (signal: %s)\n",
                           signal_type_name(active_signal_type_));
                }
                break;
            }

            case VideoSignalType::RGB:
            case VideoSignalType::YPbPr:
            case VideoSignalType::Digital: {
                RGBShaderVariant variant = (active_signal_type_ == VideoSignalType::YPbPr)
                    ? RGBShaderVariant::YPbPr
                    : RGBShaderVariant::Standard;

                auto decoder = std::make_unique<RGBSignalDecoder>(variant);
                if (decoder->create()) {
                    signal_decoder_ = std::move(decoder);
                    system_->set_video_bridge_suppressed(true);
                    log_info("GPU signal reconstruction enabled (signal: %s)\n",
                           signal_type_name(active_signal_type_));
                }
                break;
            }

            case VideoSignalType::Vector: {
                auto decoder = std::make_unique<VectorSignalDecoder>(fb_width_, fb_height_);
                if (decoder->create()) {
                    signal_decoder_ = std::move(decoder);
                }
                break;
            }

            default:
                break;
        }

        // Create display panel based on initial display technology.
        // CRTPanel owns CRT post-processing (FBO, shader).
        // LCDPanel owns LCD post-processing (pixel grid, ghosting, backlight).
        // DirectPanel is a pass-through for LED/Direct Output.
        // The panel can be swapped at runtime when the user changes
        // monitor presets.
        int panel_w = fb_width_  > 0 ? fb_width_  : 1024;
        int panel_h = fb_height_ > 0 ? fb_height_ : 1024;
        if (use_crt_shader_) {
            auto panel = std::make_unique<CRTPanel>();
            if (panel->create(panel_w, panel_h)) {
                display_panel_ = std::move(panel);
                log_info("Display panel: CRT (shader compiled)\n");
            } else {
                use_crt_shader_ = false;
                log_info("CRT post-processing shader failed — disabled\n");
            }
        } else if (use_lcd_shader_) {
            auto panel = std::make_unique<LCDPanel>();
            if (panel->create(panel_w, panel_h)) {
                display_panel_ = std::move(panel);
                log_info("Display panel: LCD (shader compiled)\n");
            } else {
                use_lcd_shader_ = false;
                log_info("LCD post-processing shader failed — disabled\n");
            }
        }
        if (!use_crt_shader_ && !use_lcd_shader_) {
            display_panel_ = std::make_unique<DirectPanel>();
            display_panel_->create(fb_width_, fb_height_);
            log_info("Display panel: Direct\n");
        }
    } else {
        log_info("Allocated %dx%d framebuffer (texture creation deferred until init)\n", fb_width_, fb_height_);
    }

    // ================================================================
    // Display pipeline — connect double-buffered frame sample buffers
    // to the system's VideoPort.  The pipeline owns the buffers and
    // swaps them at FrameEnd via the on_frame_end callback.
    // Falls back to VideoPort's internal buffer if the system doesn't
    // expose its port (get_video_port_ptr returns nullptr).
    // ================================================================
    display_pipeline_.reset();
    if (void* port_ptr = system_->get_video_port_ptr()) {
        switch (active_signal_type_) {
            case VideoSignalType::Composite:
            case VideoSignalType::SVideo: {
                auto* port = static_cast<CompositeVideoPort*>(port_ptr);
                auto pipeline = std::make_unique<CompositeDisplayPipeline>();
                pipeline->connect(*port);
                display_pipeline_ = std::move(pipeline);
                log_info("Display pipeline connected (Composite double-buffer)\n");
                break;
            }
            case VideoSignalType::RGB:
            case VideoSignalType::YPbPr:
            case VideoSignalType::Digital: {
                auto* port = static_cast<RGBVideoPort*>(port_ptr);
                auto pipeline = std::make_unique<RGBDisplayPipeline>();
                pipeline->connect(*port);
                display_pipeline_ = std::move(pipeline);
                log_info("Display pipeline connected (RGB double-buffer)\n");
                break;
            }
            case VideoSignalType::RGBI: {
                auto* port = static_cast<RGBIVideoPort*>(port_ptr);
                auto pipeline = std::make_unique<RGBIDisplayPipeline>();
                pipeline->connect(*port);
                display_pipeline_ = std::move(pipeline);
                log_info("Display pipeline connected (RGBI double-buffer)\n");
                break;
            }
            case VideoSignalType::Vector: {
                auto* port = static_cast<VectorVideoPort*>(port_ptr);
                auto pipeline = std::make_unique<VectorDisplayPipeline>();
                pipeline->connect(*port);
                display_pipeline_ = std::move(pipeline);
                log_info("Display pipeline connected (Vector double-buffer)\n");
                break;
            }
            default:
                break;
        }
    }
}

// ============================================================================
// System Switching
// ============================================================================

void SessionGUI::teardown_current_system() {
    // Stop emulation thread before touching system_
    stop_emu_thread();

    // Stop audio before destroying the system (callback references system_)
    close_audio_device();

    // Disconnect display pipeline before destroying the system's VideoPort
    if (display_pipeline_) {
        display_pipeline_->disconnect();
        display_pipeline_.reset();
    }

    if (system_) {
        log_info("Tearing down current system: %s\n", system_->get_descriptor().name);
        system_->shutdown();
        system_ = nullptr;
        session_ = Session{};  // destroy the old session (and the system it owns)
    }

    // Release cached archive data (no point keeping it across system switches)
    vfs_cache_flush();
    
    // Free framebuffer
    free_framebuffer();
    
    // Reset display source override (auto-follow for new system)
    display_source_override_ = -1;
    connected_port_index_ = -1;

    // Reset emulation state
    emulation_running_.store(false);
    emulation_paused_.store(false);
    total_frames_.store(0);
    actual_fps_ = 0;
    reset_frame_pacing();
}
void SessionGUI::switch_system(const char* system_name, int memory_option, int region_option, const std::map<std::string, bool>* peripherals, const char* pending_file, const std::map<std::string, std::string>* custom_settings) {
    if (!system_name) {
        log_info("ERROR: switch_system called with null system name\n");
        return;
    }
    
    log_info("Switching to system: %s (memory=%d, region=%d)\n", system_name, memory_option, region_option);
    
    // Reset remembered dialog directory so it defaults to the new system's data folder
    last_file_path_.clear();
    
    // Teardown current system
    teardown_current_system();
    
    // Create new system
    auto new_system = SystemRegistry::instance().create_system_by_name(system_name);
    
    if (!new_system) {
        log_info("ERROR: Failed to create system: %s\n", system_name);
        return;
    }

    system_ = session_.add_system(system_name, std::move(new_system));
    
    log_info("Created system: %s (%s)\n",
           system_->get_descriptor().name,
           system_->get_descriptor().short_name);
    
    // Apply configuration if provided
    if (memory_option >= 0 || region_option >= 0 || peripherals) {
        SystemConfiguration config;
        config.memory_option_index = memory_option >= 0 ? memory_option : 0;
        config.region_option_index = region_option >= 0 ? region_option : 0;
        
        // Apply peripheral selections if provided
        if (peripherals) {
            config.enabled_peripherals = *peripherals;
            log_info("Applied %zu peripheral selections\n", peripherals->size());
        }
        
        // Apply custom settings if provided
        if (custom_settings) {
            config.custom_settings = *custom_settings;
            for (const auto& [key, value] : *custom_settings) {
                log_info("Custom setting: %s = %s\n", key.c_str(), value.c_str());
            }
        }
        
        if (!system_->set_configuration(config)) {
            log_info("WARNING: Failed to set configuration\n");
        } else {
            log_info("Applied configuration: memory option %d, region option %d\n",
                   config.memory_option_index, config.region_option_index);
        }
        
        if (!system_->apply_configuration()) {
            log_info("WARNING: Failed to apply configuration\n");
        }
    }
    
    // If a pending file was provided, apply its configuration BEFORE init
    // so memory expansion / region are set up correctly.
    // Resolve archive paths early so the resolved VFS path
    // is used for both configuration and loading.
    std::string resolved_pending;
    if (pending_file) {
        resolved_pending = pending_file;
        std::string pext = vfs_extension(pending_file);
        if (vfs_is_archive_extension(pext.c_str())) {
            // Check if the system has ROM set descriptors — if so, let it
            // handle ROM set matching on the raw archive path directly.
            bool has_rom_sets = !system_->get_rom_set_descriptors().empty();
            if (!has_rom_sets) {
                auto scan = scan_archive(pending_file);
                if (!scan.loadable_files.empty()) {
                    resolved_pending = scan.loadable_files[0].full_path;
                    log_info("Archive resolved to: %s\n", resolved_pending.c_str());
                }
            }
        }
        system_->apply_file_configuration(resolved_pending.c_str());
    }
    
    // Initialize the system
    if (!system_->initialize()) {
        log_info("ERROR: Failed to initialize %s system\n",
               system_->get_descriptor().name);
        system_ = nullptr;
        session_ = Session{};
        return;
    }

    // Attach default peripheral devices declared by the system
    system_->attach_default_peripherals();

    // Auto-bind available host input devices (gamepads, mouse) to peripherals
    system_->auto_bind_host_inputs();

    // Allocate framebuffer for new system
    allocate_framebuffer();

    // Open audio for the new system
    open_audio_device();

    // Load pending file after system is fully initialized
    if (pending_file) {
        log_info("Loading pending file into %s: %s\n",
               system_->get_descriptor().short_name, resolved_pending.c_str());
        if (system_->load_file(resolved_pending.c_str())) {
            log_info("Pending file loaded successfully\n");
        } else {
            log_info("Failed to load pending file: %s\n", resolved_pending.c_str());
        }
    }

    // Start emulation
    emulation_running_.store(true);
    emulation_paused_.store(false);

    // Start the emulation thread for the new system
    start_emu_thread();

    // Update window title with system name and loaded program
    update_window_title();

    log_info("Successfully switched to %s\n", system_->get_descriptor().name);
}

// ============================================================================
// File Loading
// ============================================================================

void SessionGUI::load_file_dialog() {
    open_file_dialog("ChooseFileDlgKey", "Choose File");
}

// ============================================================================
// handle_dropped_file — process a file path received via drag-and-drop
//
// 1. Identify the file’s system and format.
// 2. If no system is running, or the file belongs to a different system:
//    → full switch_system() with the file as pending (same as CLI launch).
// 3. If the same system is already running:
//    a) Container/streamable (D64, TAP) → swap-attach to storage device.
//    b) Everything else (PRG, CRT, NES, NSF, …) → load_selected_file().
// ============================================================================

void SessionGUI::handle_dropped_file(const std::string& filepath) {
    log_info("Drop received: %s\n", filepath.c_str());

    // Resolve archives: if the dropped file is a .zip/.7z/etc., find the
    // first loadable file inside it — same logic as switch_system().
    std::string resolved = filepath;
    std::string ext = vfs_extension(filepath.c_str());
    bool is_archive = vfs_is_archive_extension(ext.c_str());

    if (is_archive) {
        // Archives may contain multi-file ROM sets (arcade ROM zips) or a
        // single loadable file (e.g. a .prg inside a .zip).  Try ROM set
        // identification first — it's higher-fidelity for multi-chip dumps
        // and avoids false positives from single-file probes.
        auto probe = rom_set_probe(filepath.c_str());
        if (probe.confidence >= 0.5f) {
            log_info("ROM set identified: %s (confidence: %.2f)\n",
                   probe.system_name.c_str(), probe.confidence);
            switch_system(probe.system_name.c_str());
            if (system_) {
                stop_emu_thread();
                if (system_->load_rom_set(probe.rom_match)) {
                    log_info("ROM set loaded successfully\n");
                    emulation_running_.store(true);
                    emulation_paused_.store(false);
                }
                start_emu_thread();
                update_window_title();
            }
            return;
        }

        // ROM set probe didn't match — fall back to single-file resolution.
        auto scan = scan_archive(filepath.c_str());
        if (!scan.loadable_files.empty()) {
            resolved = scan.loadable_files[0].full_path;
            log_info("Archive resolved to: %s\n", resolved.c_str());
        } else {
            log_info("WARNING: Archive contains no loadable files: %s\n",
                   filepath.c_str());
            return;
        }
    }

    // Read file content for system identification
    size_t file_size = 0;
    uint8_t* data = format_read_entire_file(resolved.c_str(), &file_size);
    if (!data) {
        log_info("WARNING: Failed to read dropped file: %s\n", resolved.c_str());
        return;
    }

    auto match = SystemRegistry::instance().identify_system(
        resolved.c_str(), data, file_size);
    free(data);

    if (match.confidence < 0.5f) {
        // Single-file identification failed — try ROM set probing on the
        // containing folder or archive.  The dropped file might be one ROM
        // chip within a multi-file ROM set.
        std::string parent = is_archive ? filepath : vfs_parent_path(resolved.c_str());
        if (!parent.empty()) {
            auto probe = rom_set_probe(parent.c_str());
            if (probe.confidence >= 0.5f) {
                log_info("ROM set identified via parent: %s (confidence: %.2f)\n",
                       probe.system_name.c_str(), probe.confidence);
                switch_system(probe.system_name.c_str());
                if (system_) {
                    stop_emu_thread();
                    if (system_->load_rom_set(probe.rom_match)) {
                        log_info("ROM set loaded successfully\n");
                        emulation_running_.store(true);
                        emulation_paused_.store(false);
                    }
                    start_emu_thread();
                    update_window_title();
                }
                return;
            }
        }
        log_info("WARNING: Could not identify system for dropped file: %s\n",
               resolved.c_str());
        return;
    }

    log_info("Identified system: %s (confidence: %.2f)\n",
           match.system_name.c_str(), match.confidence);

    // --- No system running, or different system: full switch ---
    if (!system_ ||
        match.system_name != system_->get_descriptor().short_name) {
        if (system_) {
            log_info("Switching from %s to %s for dropped file\n",
                   system_->get_descriptor().short_name,
                   match.system_name.c_str());
        }
        switch_system(match.system_name.c_str(),
                      match.configuration.memory_option_index,
                      match.configuration.region_option_index,
                      nullptr, resolved.c_str());
        return;
    }

    // --- Same system, already running ---

    // Log configuration mismatches (region, memory) as warnings but
    // do NOT reset — the user explicitly dropped onto the running system.
    const auto& cur_cfg = system_->get_configuration();
    if (match.configuration.memory_option_index != cur_cfg.memory_option_index) {
        const auto& traits = system_->get_hardware_traits();
        const char* cur_mem = (cur_cfg.memory_option_index < (int)traits.memory_options.size())
            ? traits.memory_options[cur_cfg.memory_option_index].name : "?";
        const char* req_mem = (match.configuration.memory_option_index < (int)traits.memory_options.size())
            ? traits.memory_options[match.configuration.memory_option_index].name : "?";
        log_info("WARNING: Dropped file expects memory config '%s' but system is "
               "configured as '%s' — continuing with current config\n",
               req_mem, cur_mem);
    }
    if (match.configuration.region_option_index != cur_cfg.region_option_index) {
        const auto& traits = system_->get_hardware_traits();
        const char* cur_rgn = (cur_cfg.region_option_index < (int)traits.video_standard_configs.size())
            ? traits.video_standard_configs[cur_cfg.region_option_index].name : "?";
        const char* req_rgn = (match.configuration.region_option_index < (int)traits.video_standard_configs.size())
            ? traits.video_standard_configs[match.configuration.region_option_index].name : "?";
        log_info("WARNING: Dropped file expects region '%s' but system is "
               "configured as '%s' — continuing with current config\n",
               req_rgn, cur_rgn);
    }

    // Route to load_selected_file which handles both containers and
    // non-container formats.
    load_selected_file(resolved);
}

void SessionGUI::open_file_dialog(const char* dialog_key, const char* title) {
    if (!system_) return;
    
#ifdef HAS_IMGUIFILEDIALOG
    // For the main "choose file" dialog, D64/T64 containers are navigable
    // virtual folders.  For the drive-insert dialog, they are selectable files.
    bool is_drive_dialog = (strcmp(dialog_key, "DriveInsertDiskKey") == 0);
    VfsFileSystem::set_browse_containers(!is_drive_dialog);

    // Build filter from system descriptor using ImGuiFileDialog collection syntax
    // Collection format: "Title{.ext1,.ext2,...}" shows ALL matching files at once
    // Individual filters separated by commas create separate dropdown entries
    const auto& desc = system_->get_descriptor();
    std::string filter_str;
    if (desc.supported_formats && desc.supported_formats[0]) {
        // Build filter from format descriptors using format_list_dialog_filter()
        filter_str = format_list_dialog_filter(desc.supported_formats,
                                               desc.short_name ? desc.short_name : "System");

        // Inject archive extensions (.zip, .7z, .rar, .tar, etc.) into
        // the collection filter so users can select archive files containing
        // ROMs directly.
        // The filter format is "Label{.ext1,.ext2,...},.*"
        // We insert all supported archive extensions before the closing "}"
        size_t brace_pos = filter_str.find('}');
        if (brace_pos != std::string::npos) {
            std::string archive_exts;
            for (const char* const* p = vfs_archive_extensions(); *p; ++p) {
                archive_exts += ',';
                archive_exts += *p;
            }
            filter_str.insert(brace_pos, archive_exts);
        }
    } else {
        filter_str = ".*"; // All files if no formats specified
    }
    
    // Extract directory and filename from last selected path
    std::string default_path = ".";
    std::string default_filename;
    
    if (!last_file_path_.empty()) {
        // last_file_path_ stores the dialog's current directory from the
        // previous session — use it directly as the starting path.
        default_path = last_file_path_;
    } else if (system_) {
        // Default to the system-specific data folder (where ROMs live).
        // Try the canonical data_folder name first, then each alias so
        // that user-created folders named after common system names
        // (e.g. "Atari 2600", "VCS") are also discovered.
        const auto& desc = system_->get_descriptor();
        std::vector<const char*> candidates;
        if (desc.data_folder)
            candidates.push_back(desc.data_folder);
        for (const char* alias : desc.aliases)
            candidates.push_back(alias);
        candidates.push_back(nullptr);  // sentinel

        char data_root[1024];
        if (system_config_discover_data_root(candidates.data(), data_root, sizeof(data_root))) {
            default_path = data_root;
            log_info("File dialog defaulting to data folder: %s\n", data_root);
        }
    }
    
    // Open the dialog with case-insensitive extension filtering.
    // NoDialog flag lets us wrap Display() in our own ImGui::Begin/End
    // so we can pass p_open for the close (X) button.
    IGFD::FileDialogConfig config;
    config.path = default_path;
    config.fileName = default_filename;
    config.flags = ImGuiFileDialogFlags_CaseInsensitiveExtentionFiltering
                 | ImGuiFileDialogFlags_NoDialog;
    cermu::FileDialogInstance()->OpenDialog(dialog_key, title, filter_str.c_str(), config);
#else
    (void)dialog_key;
    (void)title;
    log_info("ImGuiFileDialog not available - file loading disabled\n");
#endif
}

// ============================================================================
// Load a Selected File
// ============================================================================

void SessionGUI::load_selected_file(const std::string& resolved_path,
                                   const char* display_path) {
    if (!system_) return;
    (void)display_path;  // TODO: use for window title when loading from containers

    log_info("Loading file: %s\n", resolved_path.c_str());

    // Check if this is a container/streamable format that should be
    // swap-attached to a storage device rather than loaded into RAM.
    // This handles both drag-and-drop of whole containers and (if the
    // file dialog ever allows selecting a container as a file) menu
    // selection of containers.
    std::string ext = vfs_extension(resolved_path.c_str());
    const auto* fmt = FormatRegistry::instance().find_by_extension(ext.c_str());
    if (fmt && (fmt->capabilities & (FORMAT_CAP_VOLUME | FORMAT_CAP_STREAMABLE))) {
        std::lock_guard<std::mutex> lock(emu_mutex_);
        if (system_->attach_media(resolved_path.c_str())) {
            log_info("Media swap-attached: %s\n", resolved_path.c_str());
            update_window_title();
            return;
        }
        // attach_media returned false — fall through to full load path
        // (e.g. system has no matching storage device)
        log_info("No storage device accepted the media — falling through to full load\n");
    }

    // Stop emulation thread while loading for exclusive system access
    bool was_running = emulation_running_.load() && !emulation_paused_.load();
    stop_emu_thread();

    // Auto-detect optimal configuration (e.g. memory expansion) from file.
    // Never downgrades from the user's current selection.
    system_->apply_file_configuration(resolved_path.c_str());

    // Reset system before loading file for clean state
    system_->reset();

    // Load the file (VFS-aware — handles archive paths transparently)
    if (system_->load_file(resolved_path.c_str())) {
        log_info("File loaded successfully: %s\n", resolved_path.c_str());
        update_window_title();
        emulation_running_.store(true);
        emulation_paused_.store(false);
    } else {
        log_info("Failed to load file: %s\n", resolved_path.c_str());
        if (was_running) {
            emulation_running_.store(true);
            emulation_paused_.store(false);
        }
    }

    // Restart emulation thread
    start_emu_thread();
}

// ============================================================================
// Emulation Thread
// ============================================================================

void SessionGUI::emu_thread_func() {
    uint64_t pace_counter = 0;
    double accumulator = 0.0;
    bool was_running = false;
    uint64_t last_frame_counter = 0;  // For frame-interval measurement
    std::vector<SDL_Event> events;  // Reuse allocation across loop iterations

    while (emu_thread_running_.load()) {
        bool running = emulation_running_.load() && !emulation_paused_.load();

        if (!running || !system_) {
            // Reset pacing so we start fresh when unpaused
            pace_counter = 0;
            accumulator = 0.0;
            was_running = false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        // Detect transition to running — reset pacing
        if (!was_running) {
            pace_counter = SDL_GetPerformanceCounter();
            accumulator = 0.0;
            was_running = true;
            last_frame_counter = pace_counter;
            perf_metrics_.reset();
            perf_metrics_.start_timestamp_s = static_cast<double>(pace_counter) /
                static_cast<double>(SDL_GetPerformanceFrequency());
        }

        // ----- Drain input queue (brief input_mutex_ only) -----
        events.clear();
        {
            std::lock_guard<std::mutex> lock(input_mutex_);
            events.swap(input_queue_);
        }

        // ----- Time accumulator (no lock needed) -----
        uint64_t now = SDL_GetPerformanceCounter();
        double freq = static_cast<double>(SDL_GetPerformanceFrequency());
        double elapsed = static_cast<double>(now - pace_counter) / freq;
        pace_counter = now;
        accumulator += elapsed;

        // ----- Frame pacing (no lock needed) -----
        // Use the precise frame time derived from cycles_per_frame / cpu_freq
        // to avoid integer-FPS rounding error.  PAL ≈ 19.95 ms (not 20.00),
        // NTSC ≈ 16.72 ms (not 16.67).  Configuration changes only happen
        // with the emu thread stopped.
        const double target_fps = system_->get_target_fps();
        const double target_frame_time = system_->get_target_frame_time();

        // Cap accumulator (death-spiral prevention: max 3 frames catch-up)
        if (accumulator > target_frame_time * 3.0)
            accumulator = target_frame_time * 3.0;

        const bool warping = system_->is_warping();
        int frames_ran = 0;
        uint32_t samples_needed = 0;
        {
            // ----- emu_mutex_ scope: input + frame simulation only -----
            // Audio sample generation moved OUTSIDE the lock: the SID's
            // sample_buffer is an SPSC ring buffer with atomic indices,
            // only read by this thread.  This reduces lock hold time and
            // gives the GUI thread's try_lock more windows to succeed.
            std::lock_guard<std::mutex> lock(emu_mutex_);

            // Process queued input events
            for (auto& evt : events) {
                // Focus loss → release all keys
                if (evt.type == SDL_WINDOWEVENT &&
                    evt.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                    system_->release_all_keys();
                    continue;
                }
                // Keyboard events → system keyboard handler + device routing.
                // Normalize function-key keysyms from scancode so media-key
                // keyboards still deliver SDLK_F1–F12 to all systems.
                if (evt.type == SDL_KEYDOWN) {
                    SDL_Keycode key = normalize_fkey_keysym(
                        evt.key.keysym.sym, evt.key.keysym.scancode);
                    system_->handle_keyboard_event_ex(
                        key, evt.key.keysym.scancode,
                        evt.key.keysym.mod, true, evt.key.repeat != 0);
                } else if (evt.type == SDL_KEYUP) {
                    SDL_Keycode key = normalize_fkey_keysym(
                        evt.key.keysym.sym, evt.key.keysym.scancode);
                    system_->handle_keyboard_event_ex(
                        key, evt.key.keysym.scancode,
                        evt.key.keysym.mod, false, false);
                } else if (evt.type == SDL_TEXTINPUT) {
                    system_->handle_text_input(evt.text.text);
                }
                // All events also go through the peripheral device router
                system_->process_sdl_event_for_devices(evt);
            }

            // ----- Run emulation frames -----
            //
            // Normal mode: consume accumulated time, max 3 frames (death-spiral
            // prevention).
            //
            // Warp mode: run as many frames as possible within a wall-clock time
            // budget (16 ms).  This allows 50–200× speedup on typical hardware.
            // The accumulator is ignored during warp — we just run flat-out.
            if (warping) {
                // Time-budgeted warp loop.  200 ms budget gives the GUI
                // thread enough opportunities to process events and redraw
                // (at least 5 Hz) while allowing maximum emulation throughput.
                // The emulation run on a separate thread, so this only
                // needs to yield often enough for snapshot+audio collection.
                constexpr double WARP_BUDGET_S = 0.200;
                constexpr int    WARP_CHECK_INTERVAL = 16;
                uint64_t warp_start = SDL_GetPerformanceCounter();
                double warp_elapsed = 0.0;
                int warp_check = 0;

                while (warp_elapsed < WARP_BUDGET_S) {
                    system_->run_frame();
                    total_frames_.fetch_add(1, std::memory_order_relaxed);
                    frames_ran++;

                    if (++warp_check >= WARP_CHECK_INTERVAL) {
                        warp_check = 0;
                        uint64_t warp_now = SDL_GetPerformanceCounter();
                        warp_elapsed = static_cast<double>(warp_now - warp_start) / freq;
                    }
                }

                // Update performance metrics with the last frame's timing.
                // During warp we care about throughput, not per-frame EMA.
                if (frames_ran > 0) {
                    double frame_us = (warp_elapsed / frames_ran) * 1e6;
                    emu_frame_time_us_.store(static_cast<uint32_t>(frame_us),
                                             std::memory_order_relaxed);
                    double now_s = static_cast<double>(SDL_GetPerformanceCounter()) / freq;
                    double frame_ms = frame_us * 0.001;
                    perf_metrics_.frame_time.push(now_s, frame_ms);
                    perf_metrics_.frame_time_long.push(now_s, frame_ms);

                    // Warp speed = frames_ran * target_frame_time / warp_elapsed
                    double target_ms = target_frame_time * 1000.0;
                    if (frame_ms > 0.0)
                        perf_metrics_.max_speed_percent = (target_ms / frame_ms) * 100.0;
                    perf_metrics_.speed_percent = perf_metrics_.max_speed_percent;
                    perf_metrics_.target_fps = target_fps;
                    perf_metrics_.total_frames += frames_ran;
                    perf_metrics_.uptime_s = now_s - perf_metrics_.start_timestamp_s;

                    last_frame_counter = SDL_GetPerformanceCounter();
                }

                // Drain the accumulator so we don't burst extra frames
                // when warp ends.
                accumulator = 0.0;
            } else {
                while (accumulator >= target_frame_time) {
                    uint64_t t0 = SDL_GetPerformanceCounter();
                    system_->run_frame();
                    uint64_t t1 = SDL_GetPerformanceCounter();
                    total_frames_.fetch_add(1, std::memory_order_relaxed);
                    accumulator -= target_frame_time;
                    frames_ran++;

                    // Exponential moving average of frame emulation time (µs).
                    // Alpha ≈ 0.05 gives a ~20-frame smoothing window.
                    double frame_us = static_cast<double>(t1 - t0) / freq * 1e6;
                    uint32_t prev = emu_frame_time_us_.load(std::memory_order_relaxed);
                    uint32_t smoothed = prev == 0
                        ? static_cast<uint32_t>(frame_us)
                        : static_cast<uint32_t>(prev * 0.95 + frame_us * 0.05);
                    emu_frame_time_us_.store(smoothed, std::memory_order_relaxed);

                    // ---- Performance metrics ----
                    double now_s = static_cast<double>(t1) / freq;
                    double frame_ms = frame_us * 0.001;
                    perf_metrics_.frame_time.push(now_s, frame_ms);
                    perf_metrics_.frame_time_long.push(now_s, frame_ms);
                    // Actual wall-clock interval since the previous frame
                    double interval_since_last = static_cast<double>(t1 - last_frame_counter) / freq * 1000.0;
                    last_frame_counter = t1;
                    perf_metrics_.frame_interval.push(now_s, interval_since_last);
                    perf_metrics_.total_frames++;
                    perf_metrics_.uptime_s = now_s - perf_metrics_.start_timestamp_s;

                    // Speed: target / actual interval.  >100% means faster than real-time.
                    double interval_ms = perf_metrics_.frame_interval.ema();
                    double target_ms = target_frame_time * 1000.0;
                    if (interval_ms > 0.0)
                        perf_metrics_.speed_percent = (target_ms / interval_ms) * 100.0;
                    // Max speed: target / emu time (headroom without throttle sleep)
                    if (frame_ms > 0.0)
                        perf_metrics_.max_speed_percent = (target_ms / frame_ms) * 100.0;
                    perf_metrics_.target_fps = target_fps;
                }
            }

            // Compute how many audio samples to generate (under lock for
            // consistent frames_ran, but the actual generation is outside).
            // Skip audio during warp — samples would overflow the ring and
            // the output is muted anyway.
            if (!warping && frames_ran > 0 && audio_ring_ && audio_sample_rate_ > 0) {
                uint32_t samples_per_frame = static_cast<uint32_t>(
                    audio_sample_rate_ / target_fps + 0.5);
                samples_needed = samples_per_frame * static_cast<uint32_t>(frames_ran);
            }
        }

        // ----- Audio sample generation (outside emu_mutex_) -----
        // SID sample_buffer is SPSC with atomic read/write positions.
        // Only the emu thread reads (here) and writes (during run_frame).
        // No concurrent access possible: run_frame completed above, and
        // the GUI thread never touches the sample buffer.
        uint32_t audio_got = 0;
        if (samples_needed > 0) {
            if (samples_needed > static_cast<uint32_t>(emu_audio_tmp_.size()))
                emu_audio_tmp_.resize(samples_needed);
            uint64_t audio_t0 = SDL_GetPerformanceCounter();
            audio_got = system_->get_audio_samples(emu_audio_tmp_.data(), samples_needed);
            uint64_t audio_t1 = SDL_GetPerformanceCounter();
            double audio_us = static_cast<double>(audio_t1 - audio_t0) / freq * 1e6;
            double now_s = static_cast<double>(audio_t1) / freq;
            perf_metrics_.audio_gen_time.push(now_s, audio_us);
            perf_metrics_.audio_samples_total.fetch_add(audio_got, std::memory_order_relaxed);
        }

        // ----- Snapshot framebuffer (separate fb_mutex_) -----
        // During warp, snapshot only once per ~100ms for visual feedback
        // (otherwise the mutex + memcpy every iteration wastes throughput).
        bool should_snapshot = (frames_ran > 0);
        if (warping) {
            static uint64_t last_warp_snapshot = 0;
            uint64_t snap_now = SDL_GetPerformanceCounter();
            double since_last = static_cast<double>(snap_now - last_warp_snapshot) / freq;
            if (since_last < 0.1) {
                should_snapshot = false;
            } else {
                last_warp_snapshot = snap_now;
            }
        }

        if (should_snapshot) {
            std::lock_guard<std::mutex> lock(fb_mutex_);

            // Stream snapshot — delegate to the active signal decoder.
            // Scanline decoders (Composite/RGB) store FrameData pointers
            // (zero-copy) — claim() prevents the DisplayPipeline from
            // overwriting the completed buffer until release().  Vector
            // and indexed decoders still memcpy (data consumed later).
            bool have_stream_snapshot = false;
            if (signal_decoder_ && system_) {
                const auto& fd = system_->get_last_frame_data();
                if (fd.signal_output && fd.signal_output_len > 0) {
                    if (display_pipeline_)
                        display_pipeline_->claim();
                    signal_decoder_->snapshot(fd, fb_width_);
                    have_stream_snapshot = signal_decoder_->has_snapshot();
                }
            }

            // Indexed fallback — snapshot the CPU-side index buffer when no
            // signal data was captured this frame.
            if (!have_stream_snapshot && signal_decoder_) {
                auto* idx = dynamic_cast<IndexedSignalDecoder*>(signal_decoder_.get());
                if (idx && idx->index_framebuffer()) {
                    idx->snapshot_index(idx->index_framebuffer(),
                                        fb_width_, fb_height_);
                }
            }

            if (signal_decoder_ && signal_decoder_->has_snapshot()) {
                fb_new_frame_.store(true, std::memory_order_release);
            }
        }

        // Write audio to ring buffer (lock-free SPSC, outside any mutex)
        if (audio_got > 0) {
            size_t written = audio_ring_->write(emu_audio_tmp_.data(), audio_got);
            // Track overruns (samples dropped because ring was full)
            if (written < audio_got)
                perf_metrics_.audio_overruns.fetch_add(1, std::memory_order_relaxed);
        }

        // Track audio buffer fullness (% of ring capacity)
        if (audio_ring_ && audio_ring_->capacity() > 0) {
            double fill_pct = static_cast<double>(audio_ring_->available()) /
                              static_cast<double>(audio_ring_->capacity()) * 100.0;
            double now_s = static_cast<double>(SDL_GetPerformanceCounter()) / freq;
            perf_metrics_.audio_buffer_fill.push(now_s, fill_pct);
        }

        // ----- Yield CPU if we're ahead of schedule -----
        // Skip sleep during warp — we want maximum throughput.
        if (!warping && accumulator < target_frame_time * 0.5) {
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    }
}

// ============================================================================
// Drive File Dialog Polling
// ============================================================================

void SessionGUI::poll_drive_file_dialog_requests() {
#ifdef HAS_IMGUIFILEDIALOG
    if (!system_ || pending_drive_insert_) return;  // Already have a pending request

    // Scan IEC bus devices for any 1541 drive that wants a file dialog.
    // Use try_lock because the emulation thread may be running.
    std::unique_lock<std::mutex> lock(emu_mutex_, std::try_to_lock);
    if (!lock.owns_lock()) return;

    for (auto& port : system_->get_ports()) {
        if (!port->get_definition().is_bus) continue;
        for (auto* dev : port->get_attached_devices()) {
            auto* drive = dynamic_cast<device::storage::Drive1541Device*>(dev);
            if (drive && drive->wants_file_dialog()) {
                drive->clear_file_dialog_request();
                pending_drive_insert_ = drive;
                open_file_dialog("DriveInsertDiskKey", "Insert Disk");
                return;
            }
        }
    }
#endif
}

// ============================================================================
// Audio Output
// ============================================================================

void SessionGUI::open_audio_device() {
    close_audio_device();

    if (!system_) return;

    const AudioTraits& traits = system_->get_audio_traits();
    if (traits.format == AudioFormat::NONE || traits.sample_rate_hz == 0) {
        log_info("Audio: system reports no audio\n");
        return;
    }

    SDL_AudioSpec want = {};
    want.freq = traits.sample_rate_hz;
    want.format = AUDIO_F32SYS;   // always request float; conversion happens in get_audio_samples
    want.channels = 1;            // mono — systems mix down to mono
    want.samples = 1024;          // ~23 ms at 44100 Hz
    want.callback = sdl_audio_callback;
    want.userdata = this;

    SDL_AudioSpec have = {};
    audio_device_ = SDL_OpenAudioDevice(nullptr, 0, &want, &have,
                                         SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
    if (audio_device_ == 0) {
        log_info("Audio: SDL_OpenAudioDevice failed: %s\n", SDL_GetError());
        return;
    }

    audio_sample_rate_ = have.freq;
    log_info("Audio: opened device — requested %d Hz, got %d Hz (buffer %d samples)\n",
           want.freq, have.freq, have.samples);

    // Initialize speaker simulation filter chain at the negotiated sample rate
    speaker_sim_.init(static_cast<float>(have.freq));

    // If SDL negotiated a different sample rate (common on Linux with
    // PipeWire/PulseAudio), update the system's audio generator to match.
    if (have.freq != want.freq && system_) {
        system_->set_audio_sample_rate(have.freq);
    }

    // Unpause — SDL audio devices start paused
    SDL_PauseAudioDevice(audio_device_, 0);
}

