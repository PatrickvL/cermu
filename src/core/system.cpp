#include "core/cermu.hpp"
#include "core/system.hpp"
#include "core/chip.hpp"
#include "core/formats/format_handler.hpp"
#include "core/vfs/vfs.hpp"
#include "devices/display/display_device.hpp"
#include <cstring>
#include <cctype>
#include <cmath>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <vector>
#include <SDL_events.h>
#include <SDL_gamecontroller.h>
#include <SDL_joystick.h>

// stb_image_write header (implementation lives in stb_impl.cpp)
#include <stb_image_write.h>

#ifdef CERMU_HAS_GUI
#include <imgui.h>
#include "gui/port_icons.hpp"
#endif

// ============================================================================
// System Base Class Implementation
// ============================================================================

System::System()
    : rgba_framebuffer_(nullptr)
    , rgba_width_(0)
    , rgba_height_(0)
    , total_cycles_(0)
    , speed_multiplier_(1.0f)
    , quit_requested_(false)
{
}

// Final implementations (identical for all systems)
const SystemConfiguration& System::get_configuration() const {
    return config_;
}

const HardwareTraits& System::get_hardware_traits() const {
    return hardware_traits_;
}

const SystemTiming& System::get_current_timing() const {
    int idx = config_.region_option_index;
    if (idx >= 0 && idx < static_cast<int>(hardware_traits_.video_standard_configs.size())) {
        return hardware_traits_.video_standard_configs[idx].timing;
    }
    return hardware_traits_.timing;
}

const DisplayTraits& System::get_display_traits() const {
    return hardware_traits_.display;
}

const AudioTraits& System::get_audio_traits() const {
    return hardware_traits_.audio;
}

uint64_t System::get_total_cycles() const {
    return total_cycles_;
}

float System::get_speed_multiplier() const {
    return speed_multiplier_;
}

// Default implementations (can be overridden)
void System::set_framebuffer(uint32_t* buffer, int width, int height) {
    rgba_framebuffer_ = buffer;
    rgba_width_ = width;
    rgba_height_ = height;
    // Forward to the registered IndexedFrameBuffer so it tracks the
    // external RGBA destination (or reverts to its own internal buffer).
    if (display_) {
        display_->set_framebuffer(buffer, width, height);
    }
}

// ============================================================================
// Screenshot
// ============================================================================

bool System::save_screenshot(const char* filename) const {
    if (!rgba_framebuffer_ || rgba_width_ <= 0 || rgba_height_ <= 0 || !filename) {
        log_error("ERROR: Cannot save screenshot — framebuffer not initialized\n");
        return false;
    }

    int ok = stbi_write_png(filename, rgba_width_, rgba_height_, 4,
                            rgba_framebuffer_, rgba_width_ * 4);
    if (!ok) {
        log_error("ERROR: Failed to write PNG: %s\n", filename);
        return false;
    }
    return true;
}

bool System::save_screenshot_cropped(const char* filename,
                                             int crop_x, int crop_y,
                                             int crop_w, int crop_h) const {
    if (!rgba_framebuffer_ || rgba_width_ <= 0 || rgba_height_ <= 0 || !filename) {
        log_error("ERROR: Cannot save screenshot — framebuffer not initialized\n");
        return false;
    }

    if (crop_x < 0 || crop_y < 0 || crop_w <= 0 || crop_h <= 0 ||
        crop_x + crop_w > rgba_width_ || crop_y + crop_h > rgba_height_) {
        log_error("ERROR: Invalid crop parameters (%d,%d %dx%d) for %dx%d framebuffer\n",
                crop_x, crop_y, crop_w, crop_h, rgba_width_, rgba_height_);
        return false;
    }

    // Extract cropped region
    auto* cropped = new uint32_t[crop_w * crop_h];
    for (int y = 0; y < crop_h; y++) {
        std::memcpy(cropped + y * crop_w,
                    rgba_framebuffer_ + (y + crop_y) * rgba_width_ + crop_x,
                    crop_w * sizeof(uint32_t));
    }

    int ok = stbi_write_png(filename, crop_w, crop_h, 4,
                            cropped, crop_w * 4);
    delete[] cropped;

    if (!ok) {
        log_error("ERROR: Failed to write PNG: %s\n", filename);
        return false;
    }
    return true;
}

bool System::initialize() {
    reset();
    return true;
}

void System::shutdown() {
    // Detach all devices from ports before clearing (clean teardown)
    if (!boards_.empty()) {
        for (const auto& port : get_ports()) {
            port->detach_device();
        }
    }
    owned_devices_.clear();
    if (!boards_.empty())
        main_board().clear_ports();
    registered_chips_.clear();
    owned_chip_adapters_.clear();
}

void System::handle_controller_event(int controller, int button, bool pressed) {
    // Default: no controller support
    (void)controller;
    (void)button;
    (void)pressed;
}

void System::render_debug_windows(void* gui_state, std::mutex& emu_mutex) {
    // Render detached combined windows for chips that were "detached" from
    // the Hardware menu preview.  Each detached window shows layout + debug
    // + settings content in a standalone ImGui window.
    (void)gui_state;
#ifdef CERMU_HAS_GUI
    for (auto& sc : registered_chips_) {
        if (!sc.show_detached || !sc.chip) continue;
        bool show = true;
        ImGui::SetNextWindowSize(ImVec2(700, 500), ImGuiCond_FirstUseEver);
        if (ImGui::Begin(sc.display_name, &show)) {
            // Blocking lock — same rationale as the Hardware submenu:
            // the emu thread releases the mutex between frames, so this
            // acquires quickly.  try_to_lock caused content to flash.
            std::lock_guard<std::mutex> lock(emu_mutex);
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
        ImGui::End();
        sc.show_detached = show;
    }
#endif
}

void System::register_chip(std::unique_ptr<ChipBase> chip) {
    ChipBase* raw = chip.get();
    owned_chip_adapters_.push_back(std::move(chip));

    SystemChip sc;
    sc.chip = raw;
    sc.display_name = raw->display_name();
    sc.short_name = raw->short_name();
    sc.category = raw->category();
    sc.base_address = raw->base_address();
    sc.show_detached = 0;
    registered_chips_.push_back(std::move(sc));
}

void System::register_chip(std::unique_ptr<ChipBase> chip,
                                   const char* display_name, const char* short_name,
                                   const char* category, uint16_t base_address) {
    ChipBase* raw = chip.get();
    owned_chip_adapters_.push_back(std::move(chip));
    register_chip(raw, display_name, short_name, category, base_address);
}

void System::register_chip(ChipBase* chip,
                                   const char* display_name, const char* short_name,
                                   const char* category, uint16_t base_address) {
    SystemChip sc;
    sc.chip = chip;
    sc.display_name = display_name;
    sc.short_name = short_name;
    sc.category = category;
    sc.base_address = base_address;
    sc.show_detached = 0;
    registered_chips_.push_back(std::move(sc));
}

void System::handle_keyboard_event_ex(SDL_Keycode key, SDL_Scancode scancode, uint16_t mod, bool pressed, bool repeat) {
    // Default: fall back to the simple handle_keyboard_event (ignoring extra info)
    (void)scancode;
    (void)mod;
    (void)repeat;
    if (!repeat) {
        handle_keyboard_event(key, pressed);
    }
}

void System::handle_text_input(const char* text) {
    // Default: no text input handling (systems using KeyboardMapper override this)
    (void)text;
}

void System::release_all_keys() {
    // Default: nothing to release
}

SystemConfiguration System::default_configuration() const {
    // Walk hardware traits and select the default option for each axis
    SystemConfiguration config;

    // Memory: find the default option
    for (size_t i = 0; i < hardware_traits_.memory_options.size(); i++) {
        if (hardware_traits_.memory_options[i].is_default) {
            config.memory_option_index = static_cast<int>(i);
            break;
        }
    }

    // Region: find the default option
    for (size_t i = 0; i < hardware_traits_.video_standard_configs.size(); i++) {
        if (hardware_traits_.video_standard_configs[i].is_default) {
            config.region_option_index = static_cast<int>(i);
            break;
        }
    }

    // Peripherals: apply defaults
    for (const auto& p : hardware_traits_.peripheral_options) {
        config.enabled_peripherals[p.id] = p.enabled_by_default;
    }

    return config;
}

void System::apply_file_configuration(const char* filepath) {
    if (!filepath) return;

    const SystemDescriptor& desc = get_descriptor();

    // Read file via VFS (supports both filesystem and archive paths)
    size_t file_size = 0;
    uint8_t* data = vfs_read_file(filepath, &file_size);
    if (!data) return;

    SystemConfiguration detected;

    if (desc.probe_file) {
        // Find the best-matching format from supported_formats, if any
        const format_descriptor_t* matched_format = nullptr;

        if (desc.supported_formats) {
            std::string ext_str = vfs_extension(filepath);
            const char* ext = ext_str.empty() ? nullptr : ext_str.c_str();
            float best_score = 0.0f;
            for (const format_descriptor_t* const* fp = desc.supported_formats; *fp; ++fp) {
                if (!(*fp)->identify) continue;
                float score = (*fp)->identify(data, file_size, ext);
                if (score > best_score) {
                    best_score     = score;
                    matched_format = *fp;
                }
            }
        }

        SystemProbeResult probe = desc.probe_file(matched_format, filepath, data, file_size);
        detected = probe.configuration;
    } else {
        detected = default_configuration();
    }

    free(data);

    // Merge: never downgrade memory, keep detected region
    SystemConfiguration merged = config_;
    if (detected.memory_option_index > merged.memory_option_index) {
        merged.memory_option_index = detected.memory_option_index;
    }
    if (detected.region_option_index >= 0) {
        merged.region_option_index = detected.region_option_index;
    }
    // Propagate file-detected custom settings (e.g. SID revision from header)
    for (const auto& [key, value] : detected.custom_settings) {
        merged.custom_settings[key] = value;
    }

    set_configuration(merged);
    apply_configuration();
}

uint32_t System::get_audio_samples(float* /*buffer*/, uint32_t /*max_samples*/) {
    return 0; // No audio by default
}

void System::set_audio_sample_rate(int /*sample_rate_hz*/) {
    // No-op by default; systems with audio override this.
}

// ============================================================================
// CONNECTOR PORT & PERIPHERAL DEVICE MANAGEMENT (generic)
// ============================================================================

int System::add_port(const PortDefinition& def, int port_number) {
    return main_board().add_port(def, port_number);
}

void System::tick_peripherals() {
    for (auto& device : owned_devices_) {
        device->tick();
    }
}

void System::create_ports_from_manifest(const PortSlot* slots, size_t count) {
    port_manifest_       = slots;
    port_manifest_count_ = count;
    for (size_t i = 0; i < count; i++) {
        add_port(make_port_definition(slots[i]), slots[i].port_number);
    }
}

void System::attach_default_peripherals() {
    // Register connector ports before attaching devices to them.
    // Guard: skip if ports were already registered (e.g. reinit path).
    if (get_ports().empty()) {
        // Legacy path: systems override setup_ports() to call add_port().
        setup_ports();
        // Modern path: if setup_ports() is a no-op but port_manifest_ was
        // populated in initialize(), create the ports from the manifest now.
        if (get_ports().empty() && port_manifest_) {
            create_ports_from_manifest(port_manifest_, port_manifest_count_);
        }
    }

    // Explicit defaults from get_default_peripherals() take priority.
    // If none are declared, fall back to manifest default_device fields.
    auto defaults = get_default_peripherals();
    if (defaults.empty() && port_manifest_) {
        for (size_t i = 0; i < port_manifest_count_; i++) {
            // Built-in devices are always attached (physically integrated).
            if (port_manifest_[i].built_in_device) {
                defaults.push_back({static_cast<int>(i), port_manifest_[i].built_in_device});
            }
            if (port_manifest_[i].default_device) {
                // Skip if identical to the built-in device (already queued).
                if (port_manifest_[i].built_in_device &&
                    strcmp(port_manifest_[i].default_device,
                           port_manifest_[i].built_in_device) == 0)
                    continue;
                defaults.push_back({static_cast<int>(i), port_manifest_[i].default_device});
            }
        }
    }
    for (auto& dp : defaults) {
        attach_device_to_port(dp.port_index, dp.device_id);
    }

    // Check if a DisplayDevice was already attached to a port via defaults.
    // If not, auto-create one as a passive owned device.
    bool has_port_display = false;
    for (const auto& port : get_ports()) {
        auto* dev = port->get_attached_device();
        if (dev && dynamic_cast<device::display::DisplayDevice*>(dev)) {
            has_port_display = true;
            break;
        }
    }

    if (!has_port_display) {
        // Auto-create default display device (passive — not attached to a port).
        // This makes DisplayCharacteristics available to the rendering pipeline.
        const char* display_id = get_default_display_id();
        if (display_id) {
            auto display_dev = DeviceRegistry::instance().create_device(display_id);
            if (display_dev) {
                log_info("System: Auto-attached display '%s'\n", display_dev->get_name());
                owned_devices_.push_back(std::move(display_dev));
            }
        }
    }

    // After all devices are attached and auto_bind_host_inputs() has assigned
    // bindings, pick collision-minimised keyboard presets for each controller.
    auto_assign_controller_keymaps();
}

void System::auto_assign_controller_keymaps() {
    const SDL_Scancode* guest_keys = nullptr;
    int guest_count = get_guest_keyboard_scancodes(&guest_keys);

    // Build a bitset of "claimed" scancodes — starts with guest keyboard,
    // accumulates each chosen preset.  O(1) per collision check.
    ScancodeBitset claimed;
    ScancodeBitset guest_bitset;   // guest-only, for per-device context
    if (guest_keys && guest_count > 0) {
        claimed.add_from_array(guest_keys, guest_count);
        guest_bitset = claimed;    // snapshot before controller keys added
    }

    for (auto& dev : owned_devices_) {
        auto* input = dev->as_input_device();
        if (!input) continue;

        int preset_count = input->get_keymap_preset_count();
        if (preset_count == 0) continue;

        // Provide guest keyboard context for collision display in the UI
        input->set_guest_keyboard_context(guest_keys, guest_count);

        // Score each preset: collision_count * 2 + requires_numpad.
        // This prefers fewer collisions, breaking ties by preferring
        // non-numpad presets (which work on laptops without a numpad).
        int best = 0;
        int best_score = INT_MAX;

        for (int i = 0; i < preset_count; i++) {
            const auto& preset = input->get_keymap_preset(i);
            int collisions = count_keymap_collisions(preset, claimed);
            int score = collisions * 2 + (preset.requires_numpad ? 1 : 0);
            if (score < best_score) {
                best = i;
                best_score = score;
            }
        }

        input->apply_keymap_preset(best);

        // Add the chosen preset's keys to "claimed" so the next device
        // avoids overlapping this one.
        const auto& chosen = input->get_keymap_preset(best);
        chosen.add_to_bitset(claimed);

        log_info("Auto-keymap: %s -> '%s' (%d guest-keyboard collisions)\n",
               dev->get_name(), chosen.name,
               guest_count > 0 ? count_keymap_collisions(chosen, guest_bitset) : 0);
    }
}

bool System::attach_device_to_port(int port_index, const char* device_id) {
    Port* port = get_port(port_index);
    if (!port) {
        log_info("System: Invalid port index %d\n", port_index);
        return false;
    }

    // Create device from registry
    auto device = DeviceRegistry::instance().create_device(device_id);
    if (!device) {
        log_info("System: Unknown device '%s'\n", device_id);
        return false;
    }

    // For point-to-point ports: detach existing device first
    if (!port->is_bus()) {
        detach_device_from_port(port_index);
    }

    // Attach and take ownership
    auto* raw_ptr = device.get();
    if (!port->attach_device(raw_ptr)) {
        return false;
    }

    raw_ptr->reset();
    owned_devices_.push_back(std::move(device));
    log_info("System: Attached '%s' to %s\n", raw_ptr->get_name(), port->get_name());
    on_port_device_changed(port_index);

    // Auto-bind host input to newly attached device (gamepad if available, etc.)
    auto_bind_host_inputs();
    return true;
}

void System::detach_device_from_port(int port_index) {
    Port* port = get_port(port_index);
    if (!port) return;

    auto devices_copy = port->get_attached_devices();  // Copy — detach modifies the vector
    if (devices_copy.empty()) return;

    for (auto* device : devices_copy) {
        log_info("System: Detached '%s' from %s\n", device->get_name(), port->get_name());
    }
    port->detach_device(nullptr);  // Detach all

    // Remove all detached devices from owned_devices_
    for (auto* device : devices_copy) {
        owned_devices_.erase(
            std::remove_if(owned_devices_.begin(), owned_devices_.end(),
                            [device](const std::unique_ptr<PeripheralDevice>& p) {
                                return p.get() == device;
                            }),
            owned_devices_.end()
        );
    }
    on_port_device_changed(port_index);
}

void System::detach_device_from_port(int port_index, PeripheralDevice* device) {
    Port* port = get_port(port_index);
    if (!port || !device) return;

    log_info("System: Detached '%s' from %s\n", device->get_name(), port->get_name());
    port->detach_device(device);

    // Remove from owned_devices_
    owned_devices_.erase(
        std::remove_if(owned_devices_.begin(), owned_devices_.end(),
                        [device](const std::unique_ptr<PeripheralDevice>& p) {
                            return p.get() == device;
                        }),
        owned_devices_.end()
    );
    on_port_device_changed(port_index);
}

void System::swap_port_devices(int port_a, int port_b) {
    Port* pa = get_port(port_a);
    Port* pb = get_port(port_b);
    if (!pa || !pb) return;
    if (pa->is_bus() || pb->is_bus()) return;  // Only point-to-point

    PeripheralDevice* dev_a = pa->get_attached_device();
    PeripheralDevice* dev_b = pb->get_attached_device();
    if (!dev_a && !dev_b) return;  // Nothing to swap

    // Detach both (without destroying — we still hold ownership in owned_devices_)
    if (dev_a) pa->detach_device(dev_a);
    if (dev_b) pb->detach_device(dev_b);

    // Re-attach to the opposite port
    if (dev_b) pa->attach_device(dev_b);
    if (dev_a) pb->attach_device(dev_a);

    log_info("System: Swapped devices between %s and %s\n",
             pa->get_name(), pb->get_name());

    on_port_device_changed(port_a);
    on_port_device_changed(port_b);
    auto_bind_host_inputs();
}

bool System::process_sdl_event_for_devices(const SDL_Event& event) {
    bool consumed = false;
    for (auto& device : owned_devices_) {
        if (auto* input = device->as_input_device()) {
            if (input->process_sdl_event(event)) {
                consumed = true;
            }
        }
    }
    return consumed;
}

void System::render_peripheral_port_ui() {
#ifdef CERMU_HAS_GUI
    const auto& ports = get_ports();
    if (ports.empty()) return;

    auto& registry = DeviceRegistry::instance();

    // Check if there's anything worth showing (external ports with devices,
    // or internal ports with attached devices that have UI)
    bool any_visible = false;
    for (const auto& port : ports) {
        const auto& def = port->get_definition();
        if (def.is_internal) {
            if (port->get_attached_device()) any_visible = true;
        } else {
            if (!registry.get_compatible_devices(port->get_type()).empty())
                any_visible = true;
        }
    }
    if (!any_visible) return;

    ImGui::Separator();
    ImGui::Text("Peripheral Connectors");
    ImGui::Spacing();

    for (int i = 0; i < static_cast<int>(ports.size()); i++) {
        const auto& port = ports[i];
        const auto& def = port->get_definition();
        auto* attached = port->get_attached_device();

        ImGui::PushID(i);

        if (def.is_internal) {
            // Internal connector: show as fixed label, no attach/detach combo
            if (attached) {
                ImGui::TextColored(ImVec4(0.6f, 0.8f, 1.0f, 1.0f),
                                   "%s: %s", def.name, attached->get_name());
                ImGui::Indent();
                attached->render_device_ui();
                ImGui::Unindent();
            }
        } else if (def.is_bus) {
            // =================================================================
            // BUS PORT — Multiple devices can be attached simultaneously
            // =================================================================
            auto compatible = registry.get_compatible_devices(port->get_type());
            if (compatible.empty()) {
                ImGui::PopID();
                continue;
            }

            const auto& devices = port->get_attached_devices();
            int dev_count = static_cast<int>(devices.size());

            // Header: "IEC Serial Bus (2 devices)"
            bool open = ImGui::TreeNodeEx(def.name, ImGuiTreeNodeFlags_DefaultOpen,
                                          "%s (%d device%s)", def.name,
                                          dev_count, dev_count == 1 ? "" : "s");
            if (open) {
                // List each attached device with a [x] remove button
                for (int d = 0; d < dev_count; d++) {
                    auto* dev = devices[d];
                    ImGui::PushID(d);

                    // Remove button — hidden for built-in devices
                    bool is_built_in = def.built_in_device &&
                                       strcmp(dev->get_id(), def.built_in_device) == 0;
                    if (!is_built_in) {
                        if (ImGui::SmallButton("x")) {
                            detach_device_from_port(i, dev);
                            ImGui::PopID();
                            break;  // Vector invalidated — exit loop, will redraw next frame
                        }
                        ImGui::SameLine();
                    }
                    ImGui::Text("%s", dev->get_name());

                    // Device-specific UI
                    ImGui::Indent();
                    dev->render_device_ui();
                    if (auto* input_dev = dev->as_input_device()) {
                        render_host_input_binding_ui(input_dev);
                    }
                    ImGui::Unindent();

                    ImGui::PopID();
                }

                // "Add device" combo
                if (ImGui::BeginCombo("Add Device...", nullptr, ImGuiComboFlags_NoPreview)) {
                    for (const auto* desc : compatible) {
                        if (ImGui::Selectable(desc->name)) {
                            attach_device_to_port(i, desc->id);
                        }
                        if (ImGui::IsItemHovered() && desc->description) {
                            ImGui::SetTooltip("%s", desc->description);
                        }
                    }
                    ImGui::EndCombo();
                }

                ImGui::TreePop();
            }
        } else {
            // =================================================================
            // POINT-TO-POINT PORT — Single device, combo selector
            // =================================================================
            auto compatible = registry.get_compatible_devices(port->get_type());
            if (compatible.empty()) {
                ImGui::PopID();
                continue;
            }

            if (def.built_in_device && attached) {
                // Built-in device — show as fixed label (cannot be changed)
                ImGui::TextColored(ImVec4(0.6f, 0.8f, 1.0f, 1.0f),
                                   "%s: %s", def.name, attached->get_name());
            } else {
                const char* current_name = attached ? attached->get_name() : "<none>";

                if (ImGui::BeginCombo(def.name, current_name)) {
                    // "<none>" option — detach
                    if (ImGui::Selectable("<none>", attached == nullptr)) {
                        detach_device_from_port(i);
                        attached = nullptr;  // Device destroyed — clear dangling pointer
                    }

                    for (const auto* desc : compatible) {
                        bool is_selected = (attached && strcmp(attached->get_id(), desc->id) == 0);
                        if (ImGui::Selectable(desc->name, is_selected)) {
                            if (!is_selected) {
                                attach_device_to_port(i, desc->id);
                                attached = port->get_attached_device();  // Refresh pointer
                            }
                        }
                        if (ImGui::IsItemHovered() && desc->description) {
                            ImGui::SetTooltip("%s", desc->description);
                        }
                    }
                    ImGui::EndCombo();
                }
            }

            // Show device-specific UI if attached
            if (attached) {
                ImGui::Indent();
                attached->render_device_ui();

                // Host input binding selector for input-accepting devices
                if (auto* input_attached = attached->as_input_device()) {
                    render_host_input_binding_ui(input_attached);
                }

                ImGui::Unindent();
            }
        }

        ImGui::PopID();
    }
#endif
}

void System::render_host_input_binding_ui(InputPeripheralDevice* device) {
#ifdef CERMU_HAS_GUI
    if (!device) return;

    const auto& binding = device->get_host_input_binding();
    int type_count = device->get_supported_input_type_count();
    if (type_count <= 0) return;

    // Build combo label from current binding
    ImGui::PushID("host_input");

    if (ImGui::BeginCombo("Input Source", binding.label.c_str())) {
        // "None" option
        bool is_none = (binding.type == HostInputType::NONE);
        if (ImGui::Selectable("None", is_none)) {
            HostInputBinding none;
            none.type = HostInputType::NONE;
            none.label = "None";
            device->set_host_input_binding(none);
        }

        for (int t = 0; t < type_count; t++) {
            HostInputType supported = device->get_supported_input_type(t);
            if (supported == HostInputType::NONE) continue;

            if (supported == HostInputType::SDL_GAMEPAD) {
                // List available SDL game controllers
                int num_joysticks = SDL_NumJoysticks();
                for (int j = 0; j < num_joysticks; j++) {
                    if (SDL_IsGameController(j)) {
                        const char* name = SDL_GameControllerNameForIndex(j);
                        if (!name) name = "Unknown Controller";

                        char label[128];
                        snprintf(label, sizeof(label), "Gamepad #%d: %s", j, name);

                        SDL_JoystickID jid = -1;
                        SDL_GameController* gc = SDL_GameControllerOpen(j);
                        if (gc) {
                            SDL_Joystick* js = SDL_GameControllerGetJoystick(gc);
                            if (js) jid = SDL_JoystickInstanceID(js);
                        }

                        bool is_sel = (binding.type == HostInputType::SDL_GAMEPAD &&
                                       binding.gamepad_instance_id == jid);
                        if (ImGui::Selectable(label, is_sel)) {
                            HostInputBinding b;
                            b.type = HostInputType::SDL_GAMEPAD;
                            b.gamepad_instance_id = jid;
                            b.label = label;
                            device->set_host_input_binding(b);
                        }
                    }
                }
            } else {
                // Keyboard, Host Mouse — single selectable entry
                const char* name = host_input_type_name(supported);
                bool is_sel = (binding.type == supported);
                if (ImGui::Selectable(name, is_sel)) {
                    HostInputBinding b;
                    b.type = supported;
                    b.label = name;
                    device->set_host_input_binding(b);
                }
            }
        }
        ImGui::EndCombo();
    }

    // Input-source-dependent settings (e.g. keyboard key map) render
    // below the Input Source combo so they disappear when source changes.
    device->render_input_source_settings_ui();

    ImGui::PopID();
#else
    (void)device;
#endif
}

/// Return a context-appropriate noun for devices on this connector type.
static const char* port_device_noun(PortType type) {
    switch (type) {
        case PortType::CONTROLLER_NES:
        case PortType::CONTROLLER_SNES:
        case PortType::CONTROLLER_ATARI:
            return "Controller";
        case PortType::CONTROL_PORT_DB9:
            return "Peripheral";
        default:
            return "Device";
    }
}

// ============================================================================
// CONNECTOR MENU BAR ICONS — Right-aligned icon buttons with popup menus
// ============================================================================

float System::render_port_menu_bar_icons() {
#ifdef CERMU_HAS_GUI
    const auto& ports = get_ports();
    if (ports.empty()) return 0.0f;

    auto& registry = DeviceRegistry::instance();

    // --- 1. Collect visible (external) ports --------------------------------
    struct VisiblePort {
        int            index;
        Port* port;
    };
    std::vector<VisiblePort> visible;
    for (int i = 0; i < static_cast<int>(ports.size()); i++) {
        const auto& def = ports[i]->get_definition();
        if (def.is_internal) continue;  // Skip keyboard etc.
        visible.push_back({ i, ports[i] });
    }
    if (visible.empty()) return 0.0f;

    // --- 2. Calculate total width -------------------------------------------
    const float icon_sz  = static_cast<float>(PortIcons::ICON_SIZE);
    const float btn_pad  = 4.0f;   // padding inside ImageButton
    const float spacing  = 2.0f;   // gap between buttons
    const float btn_w    = icon_sz + btn_pad * 2.0f;
    const float total_w  = visible.size() * btn_w +
                           (visible.size() - 1) * spacing + 8.0f;

    // --- 3. Right-align: position cursor so icons hug the right edge -------
    float window_w = ImGui::GetWindowWidth();
    float start_x  = window_w - total_w;
    ImGui::SetCursorPosX(start_x);

    // --- 4. Render buttons --------------------------------------------------
    for (size_t vi = 0; vi < visible.size(); vi++) {
        auto& vp = visible[vi];
        auto* port = vp.port;
        const auto& def  = port->get_definition();
        GLuint tex = PortIcons::get_icon(def.type);
        if (!tex) tex = PortIcons::get_icon(PortType::CUSTOM);
        if (!tex) continue;

        ImGui::PushID(vp.index);

        // Tint: full brightness if device attached, dim gray if empty
        bool has_device = (port->get_device_count() > 0);

        // Check if any attached device is actively transferring data
        bool any_activity = false;
        if (has_device) {
            for (auto* dev : port->get_attached_devices()) {
                if (dev->has_activity()) { any_activity = true; break; }
            }
        }

        ImVec4 tint;
        if (any_activity) {
            // Blink: pulse between bright green and dim green
            float t = static_cast<float>(ImGui::GetTime());
            float pulse = 0.55f + 0.45f * sinf(t * 8.0f);  // ~1.3 Hz blink
            tint = ImVec4(pulse * 0.3f, pulse, pulse * 0.3f, 1.0f);
        } else if (has_device) {
            tint = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
        } else {
            tint = ImVec4(0.5f, 0.5f, 0.5f, 0.7f);
        }

        // Use plain Image + hover detection so it blends with menu bar
        ImGui::SameLine(0, spacing);
        ImVec2 cursor = ImGui::GetCursorScreenPos();

        // Draw the icon image (ImageWithBg supports tint)
        ImGui::ImageWithBg((ImTextureID)(intptr_t)tex,
                     ImVec2(icon_sz, icon_sz), ImVec2(0, 0), ImVec2(1, 1),
                     ImVec4(0, 0, 0, 0), tint);

        // Hover highlight
        if (ImGui::IsItemHovered()) {
            ImGui::GetWindowDrawList()->AddRect(
                ImVec2(cursor.x - 1, cursor.y - 1),
                ImVec2(cursor.x + icon_sz + 1, cursor.y + icon_sz + 1),
                IM_COL32(255, 255, 255, 120), 2.0f);
        }

        // Tooltip showing port name and attached device(s)
        if (ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            ImGui::Text("%s", def.name);
            if (def.is_bus) {
                int n = port->get_device_count();
                if (n == 0) {
                    ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f), "(empty)");
                } else {
                    for (auto* d : port->get_attached_devices()) {
                        ImGui::BulletText("%s", d->get_name());
                    }
                }
            } else {
                auto* dev = port->get_attached_device();
                if (dev)
                    ImGui::Text("  %s", dev->get_name());
                else
                    ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f), "(empty)");
            }
            ImGui::EndTooltip();
        }

        // Click opens popup
        char popup_id[64];
        snprintf(popup_id, sizeof(popup_id), "##ConnPopup_%d", vp.index);
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
            ImGui::OpenPopup(popup_id);
        }

        // --- 4. Popup menu --------------------------------------------------
        if (ImGui::BeginPopup(popup_id)) {
            // Header
            ImGui::TextColored(ImVec4(1.0f, 0.9f, 0.6f, 1.0f), "%s", def.name);
            ImGui::Separator();

            auto compatible = registry.get_compatible_devices(port->get_type());

            if (def.is_bus) {
                // ============ BUS PORT (IEC) ============
                const auto& devices = port->get_attached_devices();
                if (devices.empty()) {
                    ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.5f, 1.0f),
                                       "No devices attached");
                } else {
                    for (int d = 0; d < static_cast<int>(devices.size()); d++) {
                        auto* dev = devices[d];
                        ImGui::PushID(d);

                        // Device name as a collapsible header
                        bool dev_open = ImGui::TreeNodeEx(
                            dev->get_name(), ImGuiTreeNodeFlags_DefaultOpen);

                        if (dev_open) {
                            // Detach button — hidden for built-in devices
                            bool is_built_in = def.built_in_device &&
                                               strcmp(dev->get_id(), def.built_in_device) == 0;
                            if (!is_built_in && ImGui::MenuItem("Detach")) {
                                detach_device_from_port(vp.index, dev);
                                ImGui::TreePop();
                                ImGui::PopID();
                                ImGui::EndPopup();
                                ImGui::PopID();
                                return total_w;  // vector invalidated
                            }

                            // Device-specific UI
                            dev->render_device_ui();

                            // Host input binding
                            if (auto* input_dev = dev->as_input_device()) {
                                render_host_input_binding_ui(input_dev);
                            }

                            ImGui::TreePop();
                        }
                        ImGui::PopID();
                    }
                }

                ImGui::Separator();

                // "Add Device" submenu (bus ports allow multiple attached devices)
                if (!compatible.empty() && ImGui::BeginMenu("Add Device...")) {
                    for (const auto* desc : compatible) {
                        if (ImGui::MenuItem(desc->name)) {
                            attach_device_to_port(vp.index, desc->id);
                        }
                        if (ImGui::IsItemHovered() && desc->description) {
                            ImGui::SetTooltip("%s", desc->description);
                        }
                    }
                    ImGui::EndMenu();
                }
            } else {
                // ============ POINT-TO-POINT PORT ============
                auto* attached = port->get_attached_device();

                if (attached) {
                    ImGui::Text("Current: %s", attached->get_name());
                    ImGui::Separator();

                    // Detach — hidden for built-in devices
                    if (!def.built_in_device) {
                        if (ImGui::MenuItem("Detach")) {
                            detach_device_from_port(vp.index);
                            attached = nullptr;
                        }
                    }

                    // Device UI (inline in popup)
                    if (attached) {
                        ImGui::Separator();
                        attached->render_device_ui();

                        if (auto* input_attached = attached->as_input_device()) {
                            ImGui::Separator();
                            render_host_input_binding_ui(input_attached);
                        }
                    }
                } else {
                    const char* noun = port_device_noun(def.type);
                    char no_msg[64];
                    snprintf(no_msg, sizeof(no_msg), "No %s attached", noun);
                    no_msg[3] = static_cast<char>(tolower(no_msg[3]));
                    ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.5f, 1.0f), "%s", no_msg);
                }

                // Switch / attach device submenu — hidden for built-in devices
                if (!compatible.empty() && !def.built_in_device) {
                    ImGui::Separator();
                    const char* noun = port_device_noun(def.type);
                    char submenu_label[64];
                    snprintf(submenu_label, sizeof(submenu_label),
                             attached ? "Swap %s..." : "Attach %s...", noun);
                    if (ImGui::BeginMenu(submenu_label)) {
                        for (const auto* desc : compatible) {
                            bool is_current = (attached &&
                                               strcmp(attached->get_id(), desc->id) == 0);
                            if (ImGui::MenuItem(desc->name, nullptr, is_current)) {
                                if (!is_current) {
                                    attach_device_to_port(vp.index, desc->id);
                                    // Old 'attached' pointer is now dangling (device destroyed).
                                    // Bail out immediately to avoid use-after-free.
                                    ImGui::EndMenu();
                                    ImGui::EndPopup();
                                    ImGui::PopID();
                                    return total_w;
                                }
                            }
                            if (ImGui::IsItemHovered() && desc->description) {
                                ImGui::SetTooltip("%s", desc->description);
                            }
                        }
                        ImGui::EndMenu();
                    }
                }

                // "Swap Ports" — offer to swap devices with sibling ports of the same type
                {
                    bool has_sibling = false;
                    for (size_t si = 0; si < visible.size(); si++) {
                        if (si == vi) continue;
                        auto* sibling = visible[si].port;
                        if (sibling->get_type() == def.type && !sibling->is_bus()) {
                            has_sibling = true;
                            break;
                        }
                    }
                    if (has_sibling && !def.built_in_device) {
                        ImGui::Separator();
                        for (size_t si = 0; si < visible.size(); si++) {
                            if (si == vi) continue;
                            auto* sibling = visible[si].port;
                            if (sibling->get_type() != def.type || sibling->is_bus()) continue;

                            char swap_label[128];
                            auto* sib_dev = sibling->get_attached_device();
                            snprintf(swap_label, sizeof(swap_label),
                                     "Swap with %s%s%s%s",
                                     sibling->get_name(),
                                     sib_dev ? " (" : "",
                                     sib_dev ? sib_dev->get_name() : "",
                                     sib_dev ? ")" : "");
                            if (ImGui::MenuItem(swap_label)) {
                                swap_port_devices(vp.index, visible[si].index);
                                ImGui::EndPopup();
                                ImGui::PopID();
                                return total_w;
                            }
                        }
                    }
                }
            }

            ImGui::EndPopup();
        }

        ImGui::PopID();
    }

    return total_w;
#else
    return 0.0f;
#endif
}

// ============================================================================
// AUTO-BIND HOST INPUTS — assign available controllers to peripherals
// ============================================================================

void System::auto_bind_host_inputs() {
    // Collect owned devices that accept host input
    std::vector<InputPeripheralDevice*> gamepad_devices;   // devices that support SDL_GAMEPAD
    std::vector<InputPeripheralDevice*> keyboard_devices;  // devices that support KEYBOARD (but not gamepad-assigned)
    std::vector<InputPeripheralDevice*> mouse_devices;     // devices that support HOST_MOUSE

    for (auto& dev : owned_devices_) {
        auto* input = dev ? dev->as_input_device() : nullptr;
        if (!input) continue;

        bool supports_gamepad  = false;
        bool supports_keyboard = false;
        bool supports_mouse    = false;

        int type_count = input->get_supported_input_type_count();
        for (int t = 0; t < type_count; t++) {
            HostInputType ht = input->get_supported_input_type(t);
            if (ht == HostInputType::SDL_GAMEPAD) supports_gamepad = true;
            if (ht == HostInputType::KEYBOARD)    supports_keyboard = true;
            if (ht == HostInputType::HOST_MOUSE)  supports_mouse = true;
        }

        if (supports_gamepad)       gamepad_devices.push_back(input);
        else if (supports_keyboard) keyboard_devices.push_back(input);

        if (supports_mouse)         mouse_devices.push_back(input);
    }

    // --- Enumerate available SDL gamepads ---
    struct GamepadInfo {
        int             device_index;   // SDL device index
        SDL_JoystickID  instance_id;    // SDL joystick instance ID
        const char*     name;
    };
    std::vector<GamepadInfo> gamepads;

    int num_joysticks = SDL_NumJoysticks();
    for (int j = 0; j < num_joysticks; j++) {
        if (!SDL_IsGameController(j)) continue;
        SDL_GameController* gc = SDL_GameControllerOpen(j);
        if (!gc) continue;
        SDL_Joystick* js = SDL_GameControllerGetJoystick(gc);
        if (!js) continue;
        SDL_JoystickID jid = SDL_JoystickInstanceID(js);
        const char* name = SDL_GameControllerNameForIndex(j);
        if (!name) name = "Game Controller";
        gamepads.push_back({ j, jid, name });
    }

    // --- Assign gamepads to gamepad-compatible devices (round-robin) ---
    int gp_idx = 0;
    for (auto* input : gamepad_devices) {
        if (gp_idx < static_cast<int>(gamepads.size())) {
            // Assign a specific gamepad
            auto& gp = gamepads[gp_idx];
            HostInputBinding b;
            b.type = HostInputType::SDL_GAMEPAD;
            b.gamepad_instance_id = gp.instance_id;
            char label[128];
            snprintf(label, sizeof(label), "Gamepad #%d: %s", gp.device_index, gp.name);
            b.label = label;
            input->set_host_input_binding(b);
            log_info("Auto-bind: %s -> %s\n", input->get_name(), label);
            gp_idx++;
        } else {
            // No more gamepads available; fall back to keyboard if supported
            bool supports_keyboard = false;
            int type_count = input->get_supported_input_type_count();
            for (int t = 0; t < type_count; t++) {
                if (input->get_supported_input_type(t) == HostInputType::KEYBOARD) {
                    supports_keyboard = true;
                    break;
                }
            }
            if (supports_keyboard) {
                HostInputBinding b;
                b.type = HostInputType::KEYBOARD;
                b.label = "Keyboard";
                input->set_host_input_binding(b);
                log_info("Auto-bind: %s -> Keyboard (no gamepad available)\n", input->get_name());
            }
        }
    }

    // --- Keyboard-only devices (no gamepad support, e.g. paddles on KEYBOARD) ---
    for (auto* input : keyboard_devices) {
        HostInputBinding b;
        b.type = HostInputType::KEYBOARD;
        b.label = "Keyboard";
        input->set_host_input_binding(b);
        log_info("Auto-bind: %s -> Keyboard\n", input->get_name());
    }

    // --- Mouse devices ---
    for (auto* input : mouse_devices) {
        // Only bind mouse if the device isn't already bound to a gamepad
        const auto& current = input->get_host_input_binding();
        if (current.type == HostInputType::SDL_GAMEPAD) continue;

        HostInputBinding b;
        b.type = HostInputType::HOST_MOUSE;
        b.label = "Host Mouse";
        input->set_host_input_binding(b);
        log_info("Auto-bind: %s -> Host Mouse\n", input->get_name());
    }

    if (gamepads.empty() && gamepad_devices.empty() && mouse_devices.empty()
        && keyboard_devices.empty()) {
        log_info("Auto-bind: no input-accepting devices on this system\n");
    }
}