/*
 * vtech_vz_system.cpp — VTech VZ200 / VZ300 system implementation
 *
 * Stub implementation — system skeleton with descriptor, hardware traits,
 * and registration.  Emulation logic to be filled in.
 */

#include "core/cermu.hpp"
#include "systems/vtech_vz/vtech_vz_system.hpp"
#include "core/system_registry.hpp"
#include "core/storage/rom_loader.hpp"
#include "core/config/path_discovery.hpp"
#include "core/formats/format_registry.hpp"
#include "core/formats/format_load_helpers.hpp"
#include "utils/keyboard_matrix.hpp"
#include "utils/guest_key_chars.hpp"
#include <cstring>
#include <cstdio>



// ============================================================================
// HARDWARE TRAITS
// ============================================================================

namespace systems::inline vtech::vtech_vz {
template<VZVariant V>
static HardwareTraits create_vz_hardware_traits() {
    using Traits = VZVariantTraits<V>;
    HardwareTraits traits = {};

    traits.display.native_width    = vtech_vz_constants::FB_WIDTH;
    traits.display.native_height   = vtech_vz_constants::FB_HEIGHT;
    traits.display.visible_width   = vtech_vz_constants::FB_WIDTH;
    traits.display.visible_height  = vtech_vz_constants::FB_HEIGHT;
    traits.display.format          = FramebufferFormat::RGBA8888;
    traits.display.palette_size    = vtech_vz_constants::COLOR_COUNT;

    // No sound chip — 1-bit speaker via Z80 port
    traits.audio.format            = AudioFormat::CUSTOM;
    traits.audio.sample_rate_hz    = vtech_vz_constants::DEFAULT_SAMPLE_RATE;
    traits.audio.channels          = 1;
    traits.audio.chip_name         = "1-bit Speaker";

    traits.timing.cpu_frequency_hz = vtech_vz_constants::CPU_FREQ_HZ;
    traits.timing.target_fps       = 50;
    traits.timing.cycles_per_frame = vtech_vz_constants::TSTATES_PER_FRAME_PAL;
    traits.timing.standard         = VideoStandard::PAL;

    // Memory options
    traits.memory_options.push_back({
        V == VZVariant::VZ200 ? "8KB RAM (VZ200)" : "16KB RAM (VZ300)",
        Traits::ram_size, 0, true
    });

    return traits;
}

// ============================================================================
// SYSTEM DESCRIPTORS
// ============================================================================

static SystemDescriptor vz200_descriptor = {
    "VTech VZ200", "VZ200",
    "VTech VZ200 / Laser 200 (1983) — Z80A @ 3.58MHz, MC6847, 8KB RAM",
    "vtech_vz", {"VZ200", "Laser200", "Laser 200"},
    nullptr,
    create_vz_hardware_traits<VZVariant::VZ200>(),
    nullptr,
    "VTech", 1983, chip::z80::ZilogZ80ATraits.display_name, SystemType::Home
};

static SystemDescriptor vz300_descriptor = {
    "VTech VZ300", "VZ300",
    "VTech VZ300 / Laser 310 (1985) — Z80A @ 3.58MHz, MC6847, 16KB RAM",
    "vtech_vz", {"VZ300", "Laser310", "Laser 310"},
    nullptr,
    create_vz_hardware_traits<VZVariant::VZ300>(),
    nullptr,
    "VTech", 1985, chip::z80::ZilogZ80ATraits.display_name, SystemType::Home
};

// ============================================================================
// CONSTRUCTOR / DESTRUCTOR
// ============================================================================

template<VZVariant V>
VTechVZSystem<V>::VTechVZSystem()
    : System()
    , pins_(VZ_BUS_DEFAULT_STATE)
{
    hardware_traits_ = create_vz_hardware_traits<V>();
}

template<VZVariant V>
VTechVZSystem<V>::~VTechVZSystem() = default;

// ============================================================================
// SYSTEM IDENTIFICATION
// ============================================================================

template<VZVariant V>
const SystemDescriptor& VTechVZSystem<V>::get_descriptor() const {
    if constexpr (V == VZVariant::VZ200) return vz200_descriptor;
    else return vz300_descriptor;
}

// ============================================================================
// CONFIGURATION
// ============================================================================

template<VZVariant V>
bool VTechVZSystem<V>::set_configuration(const SystemConfiguration& config) {
    config_ = config;
    return true;
}

template<VZVariant V>
bool VTechVZSystem<V>::apply_configuration() {
    return true;
}

// ============================================================================
// LIFECYCLE
// ============================================================================

template<VZVariant V>
bool VTechVZSystem<V>::initialize() {
    log_info("%s: Initializing system\n", Traits::name);
    register_board(&board_);
    bind_all(board_, board_.components_, BTraits::kManifest);

    // Set port manifest for default peripheral attachment.
    port_manifest_       = BTraits::kManifest.port_slots;
    port_manifest_count_ = BTraits::kManifest.port_count;
    video_ram_ptr_ = board_.vram.data();

    pins_ = board_.z80.init();
    board_.vdg.init();

    std::memset(keyboard_matrix_, 0xFF, sizeof(keyboard_matrix_));

    configure_bus_memory_map();
    if (!load_roms()) {
        log_info("%s: Warning — ROMs not loaded\n", Traits::name);
    }

    register_bus_chips(board_);

    // Video output — composite video from MC6847 VDG
    video_port_ = std::make_unique<CompositeVideoPort>();
    board_.vdg.set_video_out(&video_port_->output());
    video_port_->bind_frame_output(&last_frame_data_);

    system_ready_ = true;
    log_info("%s: System initialized (RAM: %dKB)\n", Traits::name,
           Traits::ram_size / 1024);
    return true;
}

template<VZVariant V>
void VTechVZSystem<V>::shutdown() { system_ready_ = false; }

template<VZVariant V>
void VTechVZSystem<V>::reset() {
    if (!system_ready_) return;
    pins_ = board_.z80.reset(pins_);
    board_.reset_chips();
    std::memset(keyboard_matrix_, 0xFF, sizeof(keyboard_matrix_));
}

// ============================================================================
// EXECUTION (stub — to be filled in)
// ============================================================================

template<VZVariant V>
void VTechVZSystem<V>::tick() {
    bus_state_t s = pins_;

    // ---- Z80 CPU tick ----
    s = board_.z80.tick(s);

    // ---- Bus dispatch: MREQ → memory, IORQ → port I/O ----
    bool mreq = !BUS_GET_BIT(s, Z80_MREQ_BIT);
    bool iorq = !BUS_GET_BIT(s, Z80_IORQ_BIT);

    if (mreq) {
        uint16_t addr = BUS_GET_ADDR(s);

        // Memory-mapped I/O at $6800-$6FFF
        if (addr >= vtech_vz_constants::IO_BASE &&
            addr <= vtech_vz_constants::IO_END) {
            if (BUS_GET_BIT(s, BUS_RW_BIT)) {
                // Read: return keyboard matrix row selected by address bits
                uint8_t row = addr & 0x07;
                BUS_SET_DATA(s, (row < vtech_vz_constants::KEYBOARD_ROWS)
                                ? keyboard_matrix_[row] : 0xFF);
            } else {
                // Write: display mode / cassette / speaker control
                uint8_t data = BUS_GET_DATA(s);
                // Bit 3: speaker toggle
                spkr_state_ = (data >> 0) & 1;
                // Bits 3-4 control MC6847 mode pins
                board_.vdg.set_ag((data >> 3) & 1);   // text/graphics
                board_.vdg.set_css((data >> 5) & 1);  // color set
            }
        } else {
            // Normal memory access via page table
            s = bus_.tick(s);
        }
    } else if (iorq) {
        io_tick(s);
    }

    // ---- MC6847 VDG tick (pixel clock) ----
    board_.vdg.tick();

    pins_ = s;
    total_cycles_++;
}

template<VZVariant V>
void VTechVZSystem<V>::run_frame() {
    if (!system_ready_) return;
    for (uint32_t i = 0; i < static_cast<uint32_t>(vtech_vz_constants::TSTATES_PER_FRAME_PAL); ++i)
        tick();

    // Render current frame from video RAM
    board_.vdg.render_frame(video_ram_ptr_);

    if (video_port_) video_port_->swap_frame();
}

// ============================================================================
// FILE LOADING
// ============================================================================

template<VZVariant V>
bool VTechVZSystem<V>::load_file(const char* filepath) {
    if (!filepath) return false;

    format_apply_config_t cfg{};
    cfg.ram         = board_.ram.data();
    cfg.ram_size    = Traits::ram_size;
    cfg.ram_base    = vtech_vz_constants::USER_RAM_START;  // $7800
    cfg.cpu         = &board_.z80;
    cfg.system_name = Traits::name;

    return format_load_and_apply(filepath, cfg);
}

// ============================================================================
// DISPLAY
// ============================================================================


// ============================================================================
// AUDIO
// ============================================================================

template<VZVariant V>
uint32_t VTechVZSystem<V>::get_audio_samples(float* /*buffer*/, uint32_t /*max_samples*/) {
    // TODO: 1-bit speaker synthesis
    return 0;
}

template<VZVariant V>
void VTechVZSystem<V>::set_audio_sample_rate(int rate) {
    audio_sample_rate_ = rate;
}

// ============================================================================
// INPUT
// ============================================================================

template<VZVariant V>
void VTechVZSystem<V>::handle_keyboard_event(SDL_Keycode key, bool pressed) {
    // VZ-200/300 keyboard matrix: 8 rows × 6 columns, active-low
    // I/O ports 0–7 return one row each (bits 0–5 = columns)
    //
    // Row 0: T  Q  E  W  R  (bit5..bit0 in T Q E W R order)
    // Row 1: G  A  S  D  F
    // Row 2: B  CTRL  C  X  Z
    // Row 3: SPACE  SHIFT  M  N  V
    // Row 4: 5  1  3  2  4
    // Row 5: H  Y  U  I  O
    // Row 6: P  @  ↑  [  RETURN
    // Row 7: 0  6  8  7  9
    static const KeyMatrixEntry entries[] = {
        // Row 0: T Q E W R
        { 0, 4, 't', 0 }, { 0, 3, 'q', 0 }, { 0, 2, 'e', 0 },
        { 0, 1, 'w', 0 }, { 0, 0, 'r', 0 },
        // Row 1: G A S D F
        { 1, 4, 'g', 0 }, { 1, 3, 'a', 0 }, { 1, 2, 's', 0 },
        { 1, 1, 'd', 0 }, { 1, 0, 'f', 0 },
        // Row 2: B CTRL C X Z
        { 2, 4, 'b', 0 }, { 2, 3, UKEY_CTRL_L, 0 },
        { 2, 2, 'c', 0 }, { 2, 1, 'x', 0 }, { 2, 0, 'z', 0 },
        // Row 3: SPACE SHIFT M N V
        { 3, 4, ' ', 0 }, { 3, 3, UKEY_SHIFT_L, 0 },
        { 3, 2, 'm', 0 }, { 3, 1, 'n', 0 }, { 3, 0, 'v', 0 },
        // Row 4: 5 1 3 2 4
        { 4, 4, '5', 0 }, { 4, 3, '1', 0 }, { 4, 2, '3', 0 },
        { 4, 1, '2', 0 }, { 4, 0, '4', 0 },
        // Row 5: H Y U I O
        { 5, 4, 'h', 0 }, { 5, 3, 'y', 0 }, { 5, 2, 'u', 0 },
        { 5, 1, 'i', 0 }, { 5, 0, 'o', 0 },
        // Row 6: P @ ↑ [ RETURN
        { 6, 4, 'p', 0 }, { 6, 3, '@', 0 },
        { 6, 2, UKEY_CURSOR_UP, 0 }, { 6, 1, '[', 0 },
        { 6, 0, '\r', 0 },
        // Row 7: 0 6 8 7 9
        { 7, 4, '0', 0 }, { 7, 3, '6', 0 }, { 7, 2, '8', 0 },
        { 7, 1, '7', 0 }, { 7, 0, '9', 0 },
    };

    static const HostKeyBinding bindings[] = {
        { SDLK_LCTRL,     UKEY_CTRL_L      },
        { SDLK_RCTRL,     UKEY_CTRL_L      },
        { SDLK_LSHIFT,    UKEY_SHIFT_L     },
        { SDLK_RSHIFT,    UKEY_SHIFT_L     },
        { SDLK_UP,        UKEY_CURSOR_UP   },
        // Convenience mappings
        { SDLK_BACKSPACE, UKEY_CURSOR_UP   },  // Use UP arrow for backspace
        { SDLK_DOWN,      UKEY_CURSOR_UP   },  // DOWN not separate — map to UP (SHIFT+UP = DOWN in BASIC)
        { SDLK_LEFT,      '['              },  // LEFT → [ key
        { SDLK_RIGHT,     '\r'             },  // RIGHT → RETURN area (convenience)
        { SDLK_SEMICOLON, '@'              },  // ; → @
        { SDLK_MINUS,     '@'              },  // - → @
    };

    keyboard_matrix_apply(entries, bindings, keyboard_matrix_, key, pressed);
}


// ============================================================================
// INTERNAL HELPERS (stubs)
// ============================================================================

template<VZVariant V>
void VTechVZSystem<V>::configure_bus_memory_map() {
    // apply() establishes the default linear map from the manifest:
    //   $00-$3F: ROM (read)
    //   $70-$77: Video RAM (read+write)
    //   $78-$B7: User RAM (read+write)
    // The gap at $4000-$6FFF and $B800+ is unmapped (open bus).
    board_.apply(bus_);
}

template<VZVariant V>
bool VTechVZSystem<V>::load_roms() {
    return board_.load_roms("vtech_vz");
}

template<VZVariant V>
void VTechVZSystem<V>::io_tick(bus_state_t& bus) {
    uint8_t port = BUS_GET_ADDR(bus) & 0xFF;
    bool is_read = BUS_GET_BIT(bus, BUS_RW_BIT);

    if (is_read) {
        // Port reads — keyboard rows
        if (port < vtech_vz_constants::KEYBOARD_ROWS) {
            BUS_SET_DATA(bus, keyboard_matrix_[port]);
        } else {
            BUS_SET_DATA(bus, 0xFF);
        }
    } else {
        // Port writes — speaker control
        if ((port & 0xF0) == vtech_vz_constants::PORT_SPEAKER) {
            spkr_state_ = BUS_GET_DATA(bus) & 1;
        }
    }
}

// ============================================================================
// EXPLICIT TEMPLATE INSTANTIATIONS
// ============================================================================

template class VTechVZSystem<VZVariant::VZ200>;
template class VTechVZSystem<VZVariant::VZ300>;

REGISTER_SYSTEM(vz200_descriptor, [] {
    return std::make_unique<VTechVZSystem<VZVariant::VZ200>>();
});

REGISTER_SYSTEM(vz300_descriptor, [] {
    return std::make_unique<VTechVZSystem<VZVariant::VZ300>>();
});
} // namespace systems::vtech_vz
