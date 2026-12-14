/*
 * nes_system.cpp - Complete NES System Implementation
 *
 * This file implements the complete Nintendo Entertainment System with
 * hardware-accurate components and precise timing.
 */

#include "core/cermu.hpp"
#include "systems/nes/nes_system.hpp"
#include "chip/sound/nes_apu_synth_engine.hpp"
#include "chip/video/nes_ppu/nes_palette.hpp"
#include "systems/nes/nsf/nes_nsf_player.hpp"
#include "systems/nes/cartridge/mappers/mapper_nsf.hpp"
#include "systems/nes/cartridge/mappers/mapper_020_fds.hpp"
#include "core/formats/nsf_format.hpp"
#include "core/formats/ines_format.hpp"
#include "core/formats/fds_format.hpp"
#include "core/config/path_discovery.hpp"
#include "core/vfs/vfs.hpp"
// CPU is now a native ChipBase (via fam65xx_t<Traits> inheritance)
#include "core/chip.hpp"
#include "chip/input/cd4021.hpp"
#include "chip/memory/memory_chip.hpp"
#include "devices/input/nes_standard_controller.hpp"
#include <fstream>
#include <iostream>
#include <cmath>
#include <algorithm>
#include <cstring>

#include "systems/nes/nes_profiling.hpp"

namespace systems::inline nintendo::nes {
#ifdef NES_PROFILING
NesProfileCounters g_nes_profile;
#endif
} // namespace systems::nes

#ifdef CERMU_HAS_GUI
#include <imgui.h>
#include <SDL.h>
#include "gui/palette_selector.hpp"
#endif
using namespace chip::cpu::reg;
using namespace chip::nes_ppu::reg;


// PPU implementation is now in ppu/nes_ppu.cpp
// Palette LUT is in chip/video/nes_ppu/nes_palette.h (shared header)
// Cartridge implementation is now in cartridge/nes_cartridge.cpp
// Mapper implementations are now in cartridge/mappers/ headers
// MemoryBus removed in Phase 2 — dispatch is now inline in NintendoSystem::tick()

// ============================================================================
// MAIN NES SYSTEM IMPLEMENTATION
// ============================================================================

namespace systems::inline nintendo::nes {
// Hardware traits definition
static HardwareTraits create_nes_hardware_traits() {
    HardwareTraits traits = {};
    
    // Display traits - NES PPU
    traits.display.native_width = 256;
    traits.display.native_height = 240;
    traits.display.visible_width = 256;   // Full PPU output (PPUMASK handles left-column hiding)
    traits.display.visible_height = 240;
    traits.display.format = FramebufferFormat::RGBA8888;
    traits.display.palette_size = 64;       // 64 colors
    traits.display.pixel_aspect_ratio = 8.0f / 7.0f;  // NTSC pixel aspect
    traits.display.has_overscan = true;
    
    // Full 64-color NES palette from NES_COLOR_TABLE (ABGR: 0xAABBGGRR)
    for (int i = 0; i < 64; i++) {
        uint32_t c = chip::NES_COLOR_TABLE[i];
        traits.display.default_palette.push_back(
            PaletteColor(c & 0xFF, (c >> 8) & 0xFF, (c >> 16) & 0xFF, (c >> 24) & 0xFF)
        );
    }
    
    // Audio traits - NES APU (2A03)
    traits.audio.format = AudioFormat::MONO_16BIT;
    traits.audio.sample_rate_hz = nes_constants::AUDIO_SAMPLE_RATE;
    traits.audio.channels = 1;
    traits.audio.chip_name = "RP2A03 APU";
    
    // Timing - NTSC version
    traits.timing.cpu_frequency_hz = nes_constants::CPU_FREQ_NTSC;
    traits.timing.video_frequency_hz = 5369318;
    traits.timing.audio_sample_rate_hz = nes_constants::AUDIO_SAMPLE_RATE;
    traits.timing.target_fps = 60;
    traits.timing.cycles_per_frame = nes_constants::CYCLES_PER_FRAME_NTSC;
    traits.timing.standard = VideoStandard::NTSC;
    
    // Memory options (NES has fixed 2KB RAM)
    traits.memory_options.push_back({
        "2KB RAM (Standard)",
        nes_constants::CPU_RAM_SIZE,
        0,
        true
    });
    
    // Region options
    traits.video_standard_configs.push_back({
        "NTSC",
        VideoStandard::NTSC,
        traits.timing,
        true
    });
    
    SystemTiming pal_timing = traits.timing;
    pal_timing.cpu_frequency_hz = nes_constants::CPU_FREQ_PAL;
    pal_timing.video_frequency_hz = 4987821;
    pal_timing.target_fps = 50;
    pal_timing.cycles_per_frame = 33252;
    pal_timing.standard = VideoStandard::PAL;
    
    traits.video_standard_configs.push_back({
        "PAL",
        VideoStandard::PAL,
        pal_timing,
        false
    });
    
    return traits;
}

// ============================================================================
// NES file probe — unified confidence + configuration detection
// ============================================================================

static SystemProbeResult nes_probe_file(
    const format_descriptor_t* matched_format,
    const char* filepath,
    const uint8_t* data, size_t size)
{
    SystemProbeResult result;

    if (!matched_format) return result;

    if (matched_format == &INES_FORMAT_DESCRIPTOR) {
        // iNES ROM
        if (size >= 16 && data[0] == 'N' && data[1] == 'E' &&
            data[2] == 'S' && data[3] == 0x1A) {
            result.confidence = 1.0f;

            // Detect PAL/NTSC from iNES header
            bool is_ines2 = ((data[7] & 0x0C) == 0x08);
            if (is_ines2) {
                // iNES 2.0: byte 12, bits 0-1
                uint8_t timing = data[12] & 0x03;
                if (timing == 1)
                    result.configuration.region_option_index = 1;  // PAL
            } else {
                // iNES 1.0: byte 9, bit 0
                if (data[9] & 0x01)
                    result.configuration.region_option_index = 1;  // PAL
            }

            // Path-based fallback: many PAL ROMs don't set the header
            // flag.  Check directory names ("pal/", "pal_") and common
            // GoodNES/No-Intro naming conventions ("(Europe)", "(PAL)").
            if (result.configuration.region_option_index == 0 && filepath) {
                std::string lp(filepath);
                std::transform(lp.begin(), lp.end(), lp.begin(), ::tolower);
                if (lp.find("pal_") != std::string::npos ||
                    lp.find("pal/") != std::string::npos ||
                    lp.find("pal\\") != std::string::npos ||
                    lp.find("(europe)") != std::string::npos ||
                    lp.find("(pal)") != std::string::npos ||
                    lp.find("(australia)") != std::string::npos ||
                    lp.find("(germany)") != std::string::npos ||
                    lp.find("(france)") != std::string::npos ||
                    lp.find("(italy)") != std::string::npos ||
                    lp.find("(spain)") != std::string::npos ||
                    lp.find("(sweden)") != std::string::npos ||
                    lp.find("(scandinavia)") != std::string::npos) {
                    result.configuration.region_option_index = 1;  // PAL
                }
            }
        } else {
            result.confidence = 0.9f;  // Extension match, no header
        }

    } else if (matched_format == &NSF_FORMAT_DESCRIPTOR) {
        // NSF music file
        if (size >= 128 && data[0] == 'N' && data[1] == 'E' &&
            data[2] == 'S' && data[3] == 'M' && data[4] == 0x1A) {
            result.confidence = 1.0f;
            // NSF byte 0x7A: PAL/NTSC flags
            // bit 0: 0=NTSC, 1=PAL; bit 1: dual-compatible
            if (size > 0x7A && (data[0x7A] & 0x01) && !(data[0x7A] & 0x02))
                result.configuration.region_option_index = 1;  // PAL-only
        } else {
            result.confidence = 0.9f;
        }
    }

    return result;
}

// ============================================================================
// NintendoSystem static descriptor (function-local static, same pattern as TED)
// ============================================================================

template<NintendoVariant V>
const SystemDescriptor& NintendoSystem<V>::static_descriptor() {
    static const format_descriptor_t* const formats[] = {
        &INES_FORMAT_DESCRIPTOR, &NSF_FORMAT_DESCRIPTOR, nullptr
    };
    static const SystemDescriptor desc = {
        Traits::full_name,
        Traits::short_id,
        Traits::description,
        Traits::data_folder,
        Traits::get_aliases(),
        formats,
        create_nes_hardware_traits(),
        nes_probe_file,
        "Nintendo", 1983, chip::fam65xx::RICOH_2A03Traits.display_name, SystemType::Console
    };
    return desc;
}

template<NintendoVariant V>
NintendoSystem<V>::NintendoSystem()
    : System()
    , pins_(0)
    , is_pal_(false)
    , cycles_per_frame_(nes_constants::CYCLES_PER_FRAME_NTSC)
    , initialized_(false)
    , audio_sample_rate_(nes_constants::AUDIO_SAMPLE_RATE)
    , audio_sample_counter_(37)  // NTSC default; reset() will recalculate
    , audio_sample_period_(37)   // NTSC default
    , residual_time_(0.0)
{
    system_ready_ = false;
    hardware_traits_ = create_nes_hardware_traits();
    current_palette_ = hardware_traits_.display.default_palette;
}

template<NintendoVariant V>
NintendoSystem<V>::~NintendoSystem() {
    shutdown();
}

template<NintendoVariant V>
const SystemDescriptor& NintendoSystem<V>::get_descriptor() const {
    return static_descriptor();
}

template<NintendoVariant V>
bool NintendoSystem<V>::set_configuration(const SystemConfiguration& config) {
    config_ = config;
    
    // Check if region changed and update cached target FPS
    if (config_.region_option_index >= 0 &&
        config_.region_option_index < static_cast<int>(hardware_traits_.video_standard_configs.size())) {
        cached_target_fps_ = hardware_traits_.video_standard_configs[config_.region_option_index].timing.target_fps;
        bool new_is_pal = (hardware_traits_.video_standard_configs[config_.region_option_index].standard == VideoStandard::PAL);
        if (new_is_pal != is_pal_) {
            is_pal_ = new_is_pal;
            // Need to recreate system with new region
            if (initialized_) {
                // Save current peripheral assignments before shutdown
                // destroys owned_devices_ and ports.
                std::vector<std::pair<int, std::string>> saved_devices;
                {
                    const auto& ports = get_ports();
                    for (int i = 0; i < static_cast<int>(ports.size()); ++i) {
                        if (auto* dev = ports[i]->get_attached_device()) {
                            saved_devices.emplace_back(i, dev->get_id());
                        }
                    }
                }

                shutdown();
                initialize();

                // Re-attach peripherals that were present before the reinit
                if (!saved_devices.empty()) {
                    for (auto& [port_idx, dev_id] : saved_devices) {
                        attach_device_to_port(port_idx, dev_id.c_str());
                    }
                    auto_assign_controller_keymaps();
                } else {
                    attach_default_peripherals();
                }
            }
        }
    }
    
    return true;
}

template<NintendoVariant V>
bool NintendoSystem<V>::apply_configuration() {
    // Apply region settings
    if (config_.region_option_index >= 0 &&
        config_.region_option_index < static_cast<int>(hardware_traits_.video_standard_configs.size())) {
        const VideoStandardConfig& std_cfg = hardware_traits_.video_standard_configs[config_.region_option_index];
        cycles_per_frame_ = std_cfg.timing.cycles_per_frame;
    }

    // Apply display palette selection
    apply_display_palette_();

    return true;
}

template<NintendoVariant V>
bool NintendoSystem<V>::initialize() {
    if (initialized_) {
        return true;
    }
    
    log_info("%s: Initializing system (%s)\n", Traits::name,
           is_pal_ ? "PAL" : "NTSC");

    // Register main board (owns connector ports)
    register_board(&board_);

    // Bind value-typed Chips (CPU + PPU) to manifest slots
    bind_all(board_, board_.components_, kNESManifest);

    // Initialize CPU with integrated APU
    board_.cpu.init();
    
    // Set APU region
    board_.cpu.set_apu_region(is_pal_);

    // Wire audio thread for off-emu-thread synthesis
    apu_synth_engine_ = std::make_unique<chip::NesApuSynthEngine>(
        is_pal_, nes_constants::AUDIO_SAMPLE_RATE);
    audio_thread_.register_engine(apu_synth_engine_.get());
    audio_thread_.start();
    board_.cpu.set_audio_cmd_queue(&apu_synth_engine_->cmd_queue());

    // Reconfigure PPU for current region
    board_.ppu.reconfigure(is_pal_);
    
    // Initialize page-pointer bus
    bus_.init();

    // Connect bus to PPU for page-pointer VRAM access
    board_.ppu.connect_bus(&bus_);

    // Register chips for the Hardware menu and debug windows
    register_nes_chips();

    // Auto-discover palette from typed Board video chip (PPU)
    register_bus_chips(board_);

    // Wire PPU to composite video output port
    video_port_ = std::make_unique<CompositeVideoPort>();
    board_.ppu.set_video_out(&video_port_->output());
    video_port_->bind_frame_output(&last_frame_data_);

    // Wire APU to audio signal port
    audio_port_ = std::make_unique<AudioPort>();
    if (apu_synth_engine_) {
        apu_synth_engine_->set_audio_port(audio_port_.get());
    }

    // Register connector port manifest — attach_default_peripherals()
    // will create the actual Port objects and attach default devices.
    if constexpr (Traits::is_famicom) {
        port_manifest_       = kFCManifest.port_slots;
        port_manifest_count_ = kFCManifest.port_count;
    } else {
        port_manifest_       = kNESManifest.port_slots;
        port_manifest_count_ = kNESManifest.port_count;
    }

    initialized_ = true;
    
    return true;
}

template<NintendoVariant V>
void NintendoSystem<V>::shutdown() {
    // Save battery-backed SRAM before shutdown
    if (cartridge_ && cartridge_->battery_backed) {
        // Sync PRG-RAM from flat mem back to cartridge vector for save
        if (bus_.prg_ram && bus_.prg_ram_size > 0 && !cartridge_->prg_ram.empty()) {
            std::memcpy(cartridge_->prg_ram.data(), bus_.prg_ram,
                        std::min(static_cast<size_t>(bus_.prg_ram_size),
                                 cartridge_->prg_ram.size()));
        }
        cartridge_->save_sram(cartridge_->sram_path_for_rom(cartridge_->get_rom_filepath()));
    }
    // Tear down audio thread before destroying CPU (which owns the emu-thread APU)
    audio_thread_.stop();
    audio_thread_.clear_engines();
    apu_synth_engine_.reset();

    log_info("%s: Shutting down system\n", Traits::name);

    // Release cartridge — mapper pointers reference the flat mem which
    // bus_.init() will reallocate on re-initialize, so the cartridge is
    // stale anyway.  CPU and PPU are value members, no manual cleanup.
    cartridge_.reset();

    initialized_ = false;
    system_ready_ = false;

    System::shutdown();
}

template<NintendoVariant V>
void NintendoSystem<V>::reset() {
    if (!initialized_) return;
    
    log_info("%s: Resetting system\n", Traits::name);
    
    pins_ = NES_BUS_DEFAULT_STATE;
    board_.cpu.reset(pins_);
    
    board_.ppu.reset();

    // Reset DMA + clock state
    dma_page_ = 0;
    dma_addr_ = 0;
    dma_data_ = 0;
    dma_transfer_ = false;
    dma_dummy_ = true;
    system_clock_counter_ = 0;
    cpu_div_ = 0;
    dma_odd_cycle_ = false;

    if (cartridge_) {
        cartridge_->reset();
        cartridge_->update_bank_map(&bus_, bus_.ciram);
    }
    
    total_cycles_ = 0;
    residual_time_ = 0.0;
    audio_sample_period_ = is_pal_ ? 33 : 37;
    audio_sample_counter_ = audio_sample_period_;

    // Flush any buffered audio samples so old game audio doesn't bleed
    // into the new cartridge.  The ring buffer in the GUI layer is reset
    // separately when the emulation thread restarts.
    audio_ring_buf_.reset();

    // Re-enter boot warp — skip frame sync until PPU enables rendering
    boot_warp_ = (cartridge_ != nullptr);

    // Reset audio thread synthesis state
    if (apu_synth_engine_) {
        audio_thread_.stop();
        apu_synth_engine_->reset();
        audio_thread_.start();
    }
}

template<NintendoVariant V>
void NintendoSystem<V>::run_frame() {
    if (!system_ready_ || !video_port_) return;

    auto& output = video_port_->output();
    while (!output.frame_ended()) {
        tick();
    }

    video_port_->swap_frame();

    // End boot warp once the PPU has rendering enabled (BG or sprites).
    // PPUMASK bits 3-4: show_bg | show_spr.  Once the game writes these,
    // the initialization period is over and we resume normal frame pacing.
    if (boot_warp_ && (board_.ppu.regs_[PPUMASK] & 0x18)) {
        boot_warp_ = false;
    }

    // Signal audio thread with accumulated CPU cycles
    if (apu_synth_engine_) {
        audio_thread_.signal_progress(board_.cpu.apu_cycle_count());
    }

    // Tick all attached peripheral devices
    tick_peripherals();
}

template<NintendoVariant V>
bool NintendoSystem<V>::load_file(const char* filepath) {
    if (!initialized_) {
        if (!initialize()) {
            return false;
        }
    }
    
    log_info("%s: Loading file: %s\n", Traits::name, filepath);

    // =========================================================================
    // Single VFS read — reuse buffer for format detection and loading
    // =========================================================================
    size_t file_size = 0;
    uint8_t* file_data = vfs_read_file(filepath, &file_size);
    if (!file_data || file_size == 0) {
        log_info("%s: Failed to read file: %s\n", Traits::name, filepath);
        free(file_data);
        return false;
    }

    // Check for NSF by extension or header magic
    std::string ext_str = vfs_extension(filepath);
    const char* ext = ext_str.empty() ? nullptr : ext_str.c_str();
    bool is_nsf = (ext && (cermu_strcasecmp(ext, ".nsf") == 0));

    if (!is_nsf && file_size >= 5) {
        if (file_data[0] == 'N' && file_data[1] == 'E' && file_data[2] == 'S' &&
            file_data[3] == 'M' && file_data[4] == 0x1A) {
            is_nsf = true;
        }
    }

    // =========================================================================
    // NSF FILE — parse from buffer, then launch NSF player via standard
    // Cartridge + MapperNsf (same pipeline as iNES ROM loading).
    // =========================================================================
    if (is_nsf) {
        // Parse NSF header
        nsf_header_t header;
        if (!nsf_parse_header(file_data, file_size, &header)) {
            log_info("%s: Invalid NSF header\n", Traits::name);
            free(file_data);
            return false;
        }

        // Extract payload
        const uint8_t* payload = file_data + 128;
        size_t payload_size = file_size - 128;

        // Compute 0-based subtune index from 1-based start_song
        uint16_t subtune = header.start_song;
        if (subtune > 0) subtune--;

        // Detect bankswitching
        bool bankswitched = false;
        for (int i = 0; i < 8; i++) {
            if (header.bankswitch[i] != 0) { bankswitched = true; break; }
        }

        // ---- Build a standard Cartridge ----
        cartridge_ = std::make_unique<Cartridge>();
        cartridge_->mapper_id = MapperNsf::NSF_MAPPER_ID;
        cartridge_->mirror_mode = Mirror::HORIZONTAL;

        // Populate PRG-ROM: for bankswitched NSFs, round up to 4KB pages.
        // For non-bankswitched, pad from load_addr to $FFFF.
        if (bankswitched) {
            size_t num_banks = (payload_size + 0x0FFF) / 0x1000;
            cartridge_->prg_memory.resize(num_banks * 0x1000, 0);
            std::memcpy(cartridge_->prg_memory.data(), payload, payload_size);
        } else {
            size_t rom_size = 0x10000 - header.load_addr;
            cartridge_->prg_memory.resize(rom_size, 0);
            std::memcpy(cartridge_->prg_memory.data(), payload, payload_size);
        }
        cartridge_->prg_banks = static_cast<uint8_t>(
            (cartridge_->prg_memory.size() + 0x3FFF) / 0x4000);

        // CHR-RAM (8KB for font tiles — no CHR-ROM)
        cartridge_->chr_memory.clear();
        cartridge_->chr_banks = 0;

        // PRG-RAM (8KB work RAM at $6000-$7FFF)
        cartridge_->prg_ram.resize(nes_constants::INES_PRG_RAM_DEFAULT, 0);

        // Create MapperNsf and assign to cartridge
        auto nsf_mapper = std::make_unique<MapperNsf>(
            bankswitched, header.bankswitch, header.load_addr);

        // Assign mapper via Cartridge's internal mechanism — we need to
        // set it up the same way load_from_buffer does.  Since Cartridge
        // doesn't have a public set_mapper(), we use update_bank_map
        // after init_flat_mem has been called and memory pointers
        // reference the flat mem copy.

        // ---- Allocate flat mem ----
        board_.ppu.connect_cartridge(cartridge_.get());
        bus_.init_flat_mem(
            cartridge_->prg_memory.data(), cartridge_->prg_memory.size(),
            nullptr, 0,            // no CHR-ROM data
            true,                  // CHR is RAM
            cartridge_->prg_ram.data(), cartridge_->prg_ram.size());

        // Give mapper pointers into the flat mem copy
        nsf_mapper->set_memory_pointers(
            bus_.prg_rom_ptr, bus_.prg_rom_size,
            bus_.chr_data_ptr, bus_.chr_data_size,
            true,  // CHR is RAM
            bus_.prg_ram, bus_.prg_ram_size);
        nsf_mapper->set_header_mirror(Mirror::HORIZONTAL);
        nsf_mapper->set_ciram(bus_.ciram);

        // Install mapper into cartridge (access via friend-like helper)
        cartridge_->install_mapper(std::move(nsf_mapper));

        // Re-connect PPU to bus (ciram pointer may have changed)
        board_.ppu.connect_bus(&bus_);
        cartridge_->update_bank_map(&bus_, bus_.ciram);

        // ---- Write vectors and 6502 stubs ----
        log_info("NES NSF: Loading \"%s\" by %s\n", header.name, header.artist);
        log_info("NES NSF: load=$%04X init=$%04X play=$%04X songs=%d start=%d\n",
               header.load_addr, header.init_addr, header.play_addr,
               header.num_songs, header.start_song);

        NsfPlayer::setup_cpu(
            &board_.cpu, bus_.cpu_ram,
            bus_.prg_rom_ptr, bus_.prg_rom_size,
            bankswitched, header.bankswitch, header.load_addr,
            &header, subtune, is_pal_);

        // Re-update bank map after vectors are written to ROM
        cartridge_->update_bank_map(&bus_, bus_.ciram);

        NsfPlayer::write_info_page(&board_.ppu, &header, subtune);

        // Save state for subtune switching
        active_nsf_header_ = header;
        active_nsf_data_.assign(payload, payload + payload_size);
        active_nsf_subtune_ = subtune;
        nsf_bankswitched_ = bankswitched;
        nsf_player_active_ = true;
        system_ready_ = true;

        // Set program title from NSF header
        program_title_ = header.name;
        if (header.artist[0]) {
            program_title_ += " - ";
            program_title_ += header.artist;
        }

        log_info("%s: NSF player active — \"%s\" by %s\n",
               Traits::name, header.name, header.artist);
        free(file_data);
        return true;
    }

    // =========================================================================
    // FDS FILE — Famicom Disk System disk image
    // =========================================================================
    bool is_fds = (ext && cermu_strcasecmp(ext, ".fds") == 0);
    if (!is_fds && file_size >= 4) {
        if (file_data[0] == 'F' && file_data[1] == 'D' &&
            file_data[2] == 'S' && file_data[3] == 0x1A) {
            is_fds = true;
        }
        // Headerless FDS: first byte $01 + "*NINTENDO-HVC*" verification
        if (!is_fds && file_size >= FDS_SIDE_SIZE && file_data[0] == 0x01 &&
            file_size >= 15 && memcmp(file_data + 1, "*NINTENDO-HVC*", 14) == 0) {
            is_fds = true;
        }
    }

    if (is_fds) {
        // Parse FDS disk image
        const uint8_t* disk_data = file_data;
        size_t disk_size = file_size;

        // Strip fwNES header if present
        if (file_size >= FDS_HEADER_SIZE &&
            file_data[0] == 'F' && file_data[1] == 'D' &&
            file_data[2] == 'S' && file_data[3] == 0x1A) {
            disk_data = file_data + FDS_HEADER_SIZE;
            disk_size = file_size - FDS_HEADER_SIZE;
        }

        uint8_t num_sides = static_cast<uint8_t>(disk_size / FDS_SIDE_SIZE);
        if (num_sides == 0 || num_sides > FDS_MAX_SIDES) {
            log_info("%s: Invalid FDS disk size %zu\n", Traits::name, disk_size);
            free(file_data);
            return false;
        }

        // Load FDS BIOS ROM (disksys.rom, 8KB)
        char rom_root[1024];
        if (!system_config_discover_rom_root(Traits::data_folder, rom_root, sizeof(rom_root))) {
            log_info("%s: Cannot find ROM directory for FDS BIOS\n", Traits::name);
            free(file_data);
            return false;
        }

        std::string bios_path = std::string(rom_root) + "/disksys.rom";
        size_t bios_size = 0;
        uint8_t* bios_data = vfs_read_file(bios_path.c_str(), &bios_size);
        if (!bios_data || bios_size != FDS_BIOS_SIZE) {
            log_info("%s: FDS BIOS not found at %s (need 8KB disksys.rom)\n",
                     Traits::name, bios_path.c_str());
            free(bios_data);
            free(file_data);
            return false;
        }

        // ---- Build Cartridge ----
        cartridge_ = std::make_unique<Cartridge>();
        cartridge_->mapper_id = MapperFDS::FDS_MAPPER_ID;
        cartridge_->mirror_mode = Mirror::VERTICAL;

        // PRG-ROM = BIOS (8KB, mapped at $E000-$FFFF)
        cartridge_->prg_memory.resize(FDS_BIOS_SIZE);
        std::memcpy(cartridge_->prg_memory.data(), bios_data, FDS_BIOS_SIZE);
        cartridge_->prg_banks = 1;
        free(bios_data);

        // CHR-RAM (8KB, loaded from disk)
        cartridge_->chr_memory.clear();
        cartridge_->chr_banks = 0;

        // PRG-RAM: 32KB ($6000-$DFFF) for disk-loaded program data
        cartridge_->prg_ram.resize(0x8000, 0);

        // ---- Create FDS mapper ----
        auto fds_mapper = std::make_unique<MapperFDS>();

        // ---- Init flat mem ----
        board_.ppu.connect_cartridge(cartridge_.get());
        bus_.init_flat_mem(
            cartridge_->prg_memory.data(), cartridge_->prg_memory.size(),
            nullptr, 0,     // no CHR-ROM
            true,           // CHR is RAM
            cartridge_->prg_ram.data(), cartridge_->prg_ram.size());

        // Give mapper pointers into flat mem
        fds_mapper->set_memory_pointers(
            bus_.prg_rom_ptr, bus_.prg_rom_size,
            bus_.chr_data_ptr, bus_.chr_data_size,
            true,
            bus_.prg_ram, bus_.prg_ram_size);
        fds_mapper->set_header_mirror(Mirror::VERTICAL);
        fds_mapper->set_ciram(bus_.ciram);

        // Provide disk data — mapper keeps a pointer; we'll store the data
        // in fds_disk_data_ to keep it alive for the session.
        size_t total_disk = static_cast<size_t>(num_sides) * FDS_SIDE_SIZE;
        fds_disk_data_.assign(disk_data, disk_data + total_disk);
        fds_mapper->set_disk_data(fds_disk_data_.data(), fds_disk_data_.size(), num_sides);

        // Install mapper
        cartridge_->install_mapper(std::move(fds_mapper));
        board_.ppu.connect_bus(&bus_);
        cartridge_->update_bank_map(&bus_, bus_.ciram);

        // Reset and boot
        reset();
        system_ready_ = true;
        boot_warp_ = true;
        nsf_player_active_ = false;

        // Set program title
        std::string fname = vfs_filename(filepath);
        program_title_ = fname.empty() ? filepath : fname;

        log_info("%s: FDS loaded — %d side%s\n",
                 Traits::name, num_sides, num_sides > 1 ? "s" : "");
        free(file_data);
        return true;
    }

    // =========================================================================
    // STANDARD PATH — iNES ROM cartridge (load from already-read buffer)
    // =========================================================================
    nsf_player_active_ = false;
    
    try {
        cartridge_ = std::make_unique<Cartridge>();
        if (!cartridge_->load_from_buffer(file_data, file_size, filepath)) {
            log_info("%s: Failed to parse cartridge data\n", Traits::name);
            free(file_data);
            return false;
        }
        free(file_data);

        // Connect cartridge to PPU and set up page-pointer bank maps
        board_.ppu.connect_cartridge(cartridge_.get());

        // Allocate flat mem with cartridge ROM/RAM data
        bus_.init_flat_mem(
            cartridge_->prg_memory.data(), cartridge_->prg_memory.size(),
            cartridge_->chr_memory.data(), cartridge_->chr_memory.size(),
            cartridge_->chr_memory.size() == 0 ||
                (cartridge_->get_mapper() && cartridge_->get_mapper()->chr_is_ram()),
            cartridge_->prg_ram.data(), cartridge_->prg_ram.size());

        // Re-set mapper memory pointers to reference the flat mem copy
        // so that bank configs return pointers the bus can convert to block numbers.
        if (auto* m = cartridge_->get_mapper()) {
            m->set_memory_pointers(
                bus_.prg_rom_ptr, bus_.prg_rom_size,
                bus_.chr_data_ptr, bus_.chr_data_size,
                bus_.chr_is_ram,
                bus_.prg_ram, bus_.prg_ram_size);
            // Give mapper access to CIRAM for custom nametable pages
            // (MMC5 ExRAM at ciram+0x800, fill mode at ciram+0xC00)
            m->set_ciram(bus_.ciram);
        }

        // Re-connect PPU to bus (ciram pointer may have changed)
        board_.ppu.connect_bus(&bus_);

        cartridge_->update_bank_map(&bus_, bus_.ciram);
        
        // Reset system with new cartridge
        reset();
        system_ready_ = true;
        boot_warp_ = true;  // Warp through blank initialization frames

        // Set program title to bare filename (VFS-aware)
        std::string fname = vfs_filename(filepath);
        program_title_ = fname.empty() ? filepath : fname;
        
        log_info("%s: Cartridge loaded successfully\n", Traits::name);
        return true;
    } catch (const std::exception& e) {
        log_info("%s: Failed to load cartridge: %s\n", Traits::name, e.what());
        return false;
    }
}


template<NintendoVariant V>
void NintendoSystem<V>::handle_keyboard_event(SDL_Keycode key, bool pressed) {
#ifdef CERMU_HAS_GUI
    // NES has no system keyboard — all keyboard input flows through
    // the attached NesStandardController peripheral devices via
    // process_sdl_event_for_devices().  Nothing to do here.
    (void)key;
    (void)pressed;
#else
    (void)key;
    (void)pressed;
#endif
}

template<NintendoVariant V>
void NintendoSystem<V>::handle_controller_event(int controller, int button, bool pressed) {
    if (controller < 0 || controller >= static_cast<int>(get_ports().size())) return;

    auto* dev = get_port(controller)->get_attached_device();
    if (auto* pad = dynamic_cast<device::input::NesStandardController*>(dev)) {
        pad->set_button_state(static_cast<device::input::NesStandardController::Button>(button), pressed);
    }
}

// =============================================================================
// NSF Player — Extended keyboard handler with subtune selection
// =============================================================================

template<NintendoVariant V>
void NintendoSystem<V>::handle_keyboard_event_ex(SDL_Keycode key, SDL_Scancode scancode,
                                          uint16_t mod, bool pressed, bool repeat) {
    // NSF player subtune selection — intercept before controller mapping
    if (nsf_player_active_ && pressed && !repeat) {
        if (handle_nsf_player_key(key)) return;
    }

    // Fall through to standard keyboard handling
    if (!repeat) {
        handle_keyboard_event(key, pressed);
    }
}

// =============================================================================
// NSF Player — Subtune selection via keyboard
// =============================================================================
//
// Digits 1-9:  select subtune 1-9 directly (0-based index 0-8)
// Digit 0:     select subtune 10 (0-based index 9)
// Right arrow:  next subtune (wraps from last → first)
// Left arrow:   previous subtune (wraps from first → last)
// ESC:          exit application
// =============================================================================

template<NintendoVariant V>
bool NintendoSystem<V>::handle_nsf_player_key(SDL_Keycode key) {
    if (!initialized_ || active_nsf_header_.num_songs == 0) return false;

    const uint16_t num_songs = active_nsf_header_.num_songs;
    int new_subtune = -1;

    // Digit keys: 1→subtune 1, ..., 9→subtune 9, 0→subtune 10
    if (key >= SDLK_0 && key <= SDLK_9) {
        int digit = (key == SDLK_0) ? 10 : (key - SDLK_0);
        if (digit <= num_songs) {
            new_subtune = digit - 1;  // Convert to 0-based
        }
    }
    // Cursor right = next subtune (with wrapping)
    else if (key == SDLK_RIGHT) {
        new_subtune = (active_nsf_subtune_ + 1) % num_songs;
    }
    // Cursor left = previous subtune (with wrapping)
    else if (key == SDLK_LEFT) {
        new_subtune = (active_nsf_subtune_ == 0) ? (num_songs - 1)
                                                   : (active_nsf_subtune_ - 1);
    }
    // ESC = exit application while in NSF player mode
    else if (key == SDLK_ESCAPE) {
        request_quit();
        return true;
    }

    if (new_subtune < 0) return false;
    if (static_cast<uint16_t>(new_subtune) == active_nsf_subtune_) return true;

    active_nsf_subtune_ = static_cast<uint16_t>(new_subtune);
    NsfPlayer::switch_subtune(&board_.cpu, &board_.ppu, bus_.cpu_ram,
                            bus_.prg_rom_ptr, bus_.prg_rom_size,
                            cartridge_->get_mapper(),
                            &active_nsf_header_,
                            active_nsf_data_.data(), active_nsf_data_.size(),
                            active_nsf_subtune_, is_pal_);
    // Re-update bank map after subtune switch resets bank regs
    cartridge_->update_bank_map(&bus_, bus_.ciram);
    return true;
}

template<NintendoVariant V>
void NintendoSystem<V>::render_system_menu_items() {
#ifdef CERMU_HAS_GUI
    if (ImGui::MenuItem("Eject Cartridge", nullptr, false, is_cartridge_loaded())) {
        eject_cartridge();
    }
#endif
}

template<NintendoVariant V>
const char* NintendoSystem<V>::get_mode_label() const {
    return nsf_player_active_ ? "NSF Player" : nullptr;
}

template<NintendoVariant V>
std::string NintendoSystem<V>::get_subtitle_info() const {
    if (!nsf_player_active_ || active_nsf_header_.num_songs <= 1) return {};
    return "[" + std::to_string(active_nsf_subtune_ + 1) + "/" +
           std::to_string(active_nsf_header_.num_songs) + "]";
}

// ============================================================================
// Chip Registration — populate registered_chips_ for Hardware menu + debug
// ============================================================================

template<NintendoVariant V>
void NintendoSystem<V>::register_nes_chips() {
    // CPU (Ricoh 2A03) — native ChipBase, registered directly
    register_chip(static_cast<ChipBase*>(&board_.cpu),
        "Ricoh 2A03 (6502 + APU)", "2A03", "CPU", 0x0000);

    // PPU (Ricoh 2C02) — native ChipBase, registered directly
    register_chip(static_cast<ChipBase*>(&board_.ppu),
        "Ricoh 2C02 PPU", "PPU", "Video", 0x2000);

    // APU (built into 2A03) — native ChipBase, registered directly
    register_chip(board_.cpu.get_apu(),
        "APU (built-in 2A03)", "APU", "Audio", 0x4000);

    // RAM — RAMChip with layout rendering
    auto ram = std::make_unique<chip::RAMChip>(
        ChipInfo{"SRAM", "Various", {}}, nes_constants::CPU_RAM_SIZE, chip::RAMChip::SRAM, &pins_,
        "RAM", 0x0000);
    ram->bind(bus_.cpu_ram);  // Point at flat mem RAM for live debug view
    register_chip(std::move(ram));

    // CIRAM (2KB nametable VRAM on NES motherboard)
    auto ciram = std::make_unique<chip::RAMChip>(
        ChipInfo{"SRAM", "Various", {}}, 2048, chip::RAMChip::SRAM, &pins_,
        "CIRAM", 0x2000);
    ciram->bind(bus_.ciram);  // Point at flat mem CIRAM for live debug view
    register_chip(std::move(ciram));

    // Cartridge — now a proper ChipBase subclass
    if (cartridge_) {
        register_chip(cartridge_.get(),
            "Cartridge", "Cart", "Memory", 0x4020);
    }

    // Controller shift registers (CD4021 × 2)
    auto ctrl1 = std::make_unique<chip::CD4021>();
    register_chip(std::move(ctrl1), "Controller 1 SR", "CTRL1", "Input", 0x4016);

    auto ctrl2 = std::make_unique<chip::CD4021>();
    register_chip(std::move(ctrl2), "Controller 2 SR", "CTRL2", "Input", 0x4017);
}

template<NintendoVariant V>
void NintendoSystem<V>::render_configuration_ui() {
#ifdef CERMU_HAS_GUI
    ImGui::Text("%s Configuration", Traits::name);
    ImGui::Separator();
    
    // Region configuration
    ImGui::Text("Video Region:");
    for (size_t i = 0; i < hardware_traits_.video_standard_configs.size(); i++) {
        bool selected = (config_.region_option_index == static_cast<int>(i));
        if (ImGui::RadioButton(hardware_traits_.video_standard_configs[i].name, selected)) {
            SystemConfiguration new_config = config_;
            new_config.region_option_index = static_cast<int>(i);
            set_configuration(new_config);
            apply_configuration();
        }
    }
    
    ImGui::Separator();
    
    // Cartridge info
    if (is_cartridge_loaded()) {
        ImGui::Text("Cartridge: Loaded");
    } else {
        ImGui::TextDisabled("Cartridge: None");
    }

    // Palette selection
    {
        ImGui::Separator();
        if (palette_selector::render(board_.ppu, config_.custom_settings)) {
            set_configuration(config_);
            apply_configuration();
        }
    }
#endif
}


template<NintendoVariant V>
uint32_t NintendoSystem<V>::get_audio_samples(float* buffer, uint32_t max_samples) {
    if (!buffer || max_samples == 0) return 0;
    // AudioPort: unified output path
    if (audio_port_) {
        return static_cast<uint32_t>(audio_port_->read_samples(buffer, static_cast<int>(max_samples)));
    }
    // Multi-threaded: read from synth engine's ring buffer
    if (apu_synth_engine_) {
        return apu_synth_engine_->audio_read(buffer, max_samples);
    }
    // Single-threaded fallback: read from system ring buffer
    return static_cast<uint32_t>(
        audio_ring_buf_.read(buffer, static_cast<size_t>(max_samples)));
}

template<NintendoVariant V>
void NintendoSystem<V>::eject_cartridge() {
    // Save battery-backed SRAM before ejecting
    if (cartridge_ && cartridge_->battery_backed) {
        // Sync PRG-RAM from flat mem back to cartridge vector for save
        if (bus_.prg_ram && bus_.prg_ram_size > 0 && !cartridge_->prg_ram.empty()) {
            std::memcpy(cartridge_->prg_ram.data(), bus_.prg_ram,
                        std::min(static_cast<size_t>(bus_.prg_ram_size),
                                 cartridge_->prg_ram.size()));
        }
        cartridge_->save_sram(cartridge_->sram_path_for_rom(cartridge_->get_rom_filepath()));
    }
    cartridge_.reset();
    bus_.init();  // Clear page pointers and RAM
    board_.ppu.connect_cartridge(nullptr);
    system_ready_ = false;
}

template<NintendoVariant V>
void NintendoSystem<V>::tick() {
    NES_PROF_TICK();

    // ====================================================================
    // PPU tick (runs at 3× CPU clock)
    // ppu_ is guaranteed valid during frame execution (run_frame gates it)
    // ====================================================================
    NES_PROF_START(ppu);
    board_.ppu.bus_snapshot_ = board_.ppu.clock(board_.ppu.bus_snapshot_);

    // Cartridge services the PPU bus — reads the address the PPU placed
    // on the bus, performs block dispatch (CHR/nametable read) and A12
    // edge detection (mapper IRQ), then places data on the bus.  The
    // PPU captures the data at the start of the next clock() call.
    //
    // During VBlank (scanline >= 240), the PPU's fast path doesn't
    // output any bus addresses — the address lines are stale.  Skip
    // the cartridge dispatch to avoid 6,820 wasted read cycles per
    // frame.  CPU-initiated $2007 reads/writes during VBlank are
    // handled separately in the CPU bus dispatch section.
    if (cartridge_ && board_.ppu.scanline < 240) {
        board_.ppu.bus_snapshot_ = cartridge_->ppu_memory_tick(
            board_.ppu.bus_snapshot_, &bus_, board_.ppu.ppu_dot_count_);
    }
    NES_PROF_END(ppu_clock_cycles, ppu);

    // ====================================================================
    // OAM DMA controller — stalls CPU while transferring 256 bytes.
    // DMA operates at CPU clock rate: one read or write per CPU cycle.
    // Only advance DMA state on the CPU clock edge (every 3 PPU cycles).
    // ====================================================================
    if (unlikely(dma_transfer_)) {
        NES_PROF_START(dma);
        if (cpu_div_ != 0) {
            // Intermediate PPU cycle — just tick and wait for CPU edge
            cpu_div_--;
        } else {
            // CPU cycle boundary — advance DMA state machine
            cpu_div_ = 2;
            if (dma_dummy_) {
                if (dma_odd_cycle_) {
                    dma_dummy_ = false;
                }
            } else {
                if (!dma_odd_cycle_) {
                    // DMA read from CPU address space
                    uint16_t dma_src = (dma_page_ << 8) | dma_addr_;
                    dma_data_ = bus_.cpu_read(dma_src);
                } else {
                    // DMA write to OAM — destination starts at current
                    // OAMADDR and wraps.  OAMADDR itself is NOT modified.
                    board_.ppu.oam_write((board_.ppu.regs_[OAMADDR] + dma_addr_) & 0xFF, dma_data_);
                    dma_addr_++;
                    if (dma_addr_ == 0x00) {
                        dma_transfer_ = false;
                        dma_dummy_ = true;
                    }
                }
            }
            dma_odd_cycle_ = !dma_odd_cycle_;

            // ============================================================
            // Keep APU, mapper, and interrupt detection running during DMA.
            // On real hardware M2 (PHI2) continues while the bus is
            // hijacked by DMA.  The APU and mapper IRQ counters (FME-7,
            // Sunsoft 3, etc.) are clocked by M2, so they keep counting.
            // The IRQ shift register (part of the CPU pipeline) is
            // stalled — NOT fed during DMA.  When DMA ends, the CPU
            // re-samples IRQ from scratch, giving the normal 3-cycle
            // detection latency.
            // ============================================================

            // Clock APU — advances frame counter, timers, DMC
            pins_ = board_.cpu.clock_apu(pins_);

            // Mapper CPU-cycle tick — IRQ counters and expansion audio
            // must keep running during DMA (driven by M2 on real HW).
            if (cartridge_) {
                cartridge_->notify_cpu_cycle();
                cartridge_->audio_tick();
            }

            // Transfer PPU /NMI onto CPU bus
            pins_ = PPU_CPU_BITMIX(pins_, board_.ppu.bus_snapshot_);

            // Sample NMI edge — the edge-detect flip-flop continues
            // during DMA (confirmed by hardware tests)
            board_.cpu.sample_nmi_pin(pins_);

            // Update IRQ wire on pins_ so the state is current when
            // the CPU resumes.  Do NOT call process_interrupt_detection
            // — the CPU's IRQ shift register is stalled during DMA.
            {
                bool irq_asserted = false;
                if (cartridge_ && cartridge_->irq_state()) irq_asserted = true;
                if (board_.cpu.apu_irq()) irq_asserted = true;
                if (irq_asserted) {
                    BUS_CLR_BIT(pins_, BUS_IRQ_BIT);
                } else {
                    BUS_SET_BIT(pins_, BUS_IRQ_BIT);
                }
            }

            // Service DMC sample fetch during OAM DMA (real HW allows
            // the DMC to steal cycles from an in-progress OAM DMA)
            if (unlikely(board_.cpu.apu_needs_dma())) {
                uint16_t dmc_addr = board_.cpu.apu_dma_address();
                uint8_t sample = bus_.cpu_read(dmc_addr);
                board_.cpu.apu_load_dma_sample(sample);
            }

            // Audio sample generation (keep sample rate steady during DMA)
            // In multi-threaded mode the audio thread produces samples.
            if (!apu_synth_engine_) {
                if (--audio_sample_counter_ == 0) {
                    audio_sample_counter_ = audio_sample_period_;
                    float sample = board_.cpu.generate_audio_sample();
                    if (cartridge_) sample += cartridge_->audio_output();
                    if (audio_port_) {
                        audio_port_->drive_sample(sample);
                    } else {
                        audio_ring_buf_.write(&sample, 1);
                    }
                }
            }
        }
        system_clock_counter_++;
        total_cycles_++;
        NES_PROF_END(dma_cycles, dma);
        return;
    }

    system_clock_counter_++;

    // ====================================================================
    // CPU tick — one PHI2/PHI1 cycle every 3 PPU ticks
    // ====================================================================
    if (cpu_div_ != 0) {
        cpu_div_--;
        total_cycles_++;
        return;
    }
    cpu_div_ = 2;  // Reset countdown (next CPU tick in 3 PPU cycles)

    NES_PROF_CPU_TICK();

    // Notify mapper of CPU cycle — for CPU-clocked IRQ counters (FME-7)
    if (cartridge_) {
        cartridge_->notify_cpu_cycle();
        cartridge_->audio_tick();
    }

    // Transfer PPU /NMI onto CPU bus BEFORE PHI2, so the CPU's
    // edge-detect flip-flop samples the current NMI level.
    //
    // NMI pulse preservation DISABLED — the CPU's edge-detect latch
    // (nmi_edge_latch) handles persistence.  Once latched, the NMI fires
    // was giving iteration 05 of blargg 06-suppression an extra NMI LOW
    // cycle, making NMI fire when it shouldn't.
    pins_ = PPU_CPU_BITMIX(pins_, board_.ppu.bus_snapshot_);

    // IRQ wire update BEFORE PHI2 — ensures the CPU's interrupt shift
    // register samples the current IRQ state.  On real 2A03 hardware the
    // APU IRQ line is driven combinationally: when the frame counter sets
    // irq_flag the /IRQ line goes LOW within the same clock cycle.  Our
    // split-phase model (PHI2 before PHI1) needs this pre-PHI2 update to
    // make the pin state visible to process_interrupt_detection without
    // an extra cycle of pipeline delay.
    {
        bool irq_asserted = false;
        if (cartridge_ && cartridge_->irq_state()) irq_asserted = true;
        if (board_.cpu.apu_irq()) irq_asserted = true;
        if (irq_asserted) {
            BUS_CLR_BIT(pins_, BUS_IRQ_BIT);
        } else {
            BUS_SET_BIT(pins_, BUS_IRQ_BIT);
        }
    }

    // PHI2: CPU drives address bus and R/W signal
    NES_PROF_START(phi2);
    pins_ = board_.cpu.tick<chip::RICOH_2A03::Phase::PHI2>(pins_);
    NES_PROF_END(cpu_phi2_cycles, phi2);

    const uint16_t addr = BUS_GET_ADDR(pins_);
    const bool is_read = BUS_GET_BIT(pins_, BUS_RW_BIT);

    // ====================================================================
    // CPU bus dispatch — page-pointer fast path with I/O fallback
    // ====================================================================
    NES_PROF_START(bus);

    if (is_read) {
        // ---- READ ----
        {
            const uint16_t block = bus_.cpu_read_block[addr >> 12];
            if (likely(block < nes_bus::BLOCK_SENTINEL_MIN)) {
                // Block hit: WRAM, PRG-ROM, PRG-RAM, or expansion
                BUS_SET_DATA(pins_, bus_.cpu_block_read(block, addr));
            } else if (block == nes_bus::BLOCK_PPU_REGS) {
                // PPU registers ($2000-$3FFF, mirrored every 8 bytes)
                auto [cpu_result, ppu_result] = board_.ppu.service_cpu_bus(
                    pins_, board_.ppu.bus_snapshot_);
                pins_ = cpu_result;
                board_.ppu.bus_snapshot_ = ppu_result;
                // service_cpu_bus may have placed a new address on the PPU
                // bus ($2006 second write, $2007 read/write post-increment).
                // Run ppu_memory_tick to let the cartridge observe it —
                // handles A12 edge detection and mapper hooks.
                if (cartridge_) {
                    board_.ppu.bus_snapshot_ = cartridge_->ppu_memory_tick(
                        board_.ppu.bus_snapshot_, &bus_, board_.ppu.ppu_dot_count_);
                }
            } else if (block == nes_bus::BLOCK_APU_IO) {
                // APU/IO registers ($4000-$4FFF)
                if (addr == 0x4016 || addr == 0x4017) {
                    // Controller read via Port signal protocol.
                    // Read D0 from device, then pulse CLK to shift next bit.
                    // Hardware returns controller data in D0-D4, open bus
                    // (last value on data bus) in D5-D7.
                    const int p = addr & 1;  // 0 for $4016, 1 for $4017
                    uint8_t result = 0;
                    if (p < static_cast<int>(get_ports().size())) {
                        auto* dev = get_port(p)->get_attached_device();
                        if (dev) {
                            uint32_t sigs = dev->get_output_signals();
                            // D0 is active-low: bit clear = button pressed → result bit 0 = 1
                            if (!(sigs & (1u << PortSignals::NESControllerBit::NES_D0)))
                                result = 1;
                        }
                        // Pulse CLK high then low to advance shift register
                        const uint32_t clk_mask = 1u << PortSignals::NESControllerBit::NES_CLK;
                        get_port(p)->write_system_signals(clk_mask, clk_mask);
                        get_port(p)->write_system_signals(clk_mask, 0);
                    }
                    // D0-D4: controller/expansion data, D5-D7: open bus
                    uint8_t open_bus = BUS_GET_DATA(pins_);
                    BUS_SET_DATA(pins_, (open_bus & 0xE0) | (result & 0x1F));
                }
                // FDS disk I/O reads ($4030-$4033) — forward to mapper
                else if (addr >= 0x4020 && cartridge_) {
                    if (auto* m = cartridge_->get_mapper()) {
                        bool handled = false;
                        uint8_t val = m->expansion_read(addr, handled);
                        if (handled) {
                            BUS_SET_DATA(pins_, val);
                        }
                    }
                }
                // Other APU reads ($4015 etc.) handled by CPU PHI1
            } else {
                // Unmapped expansion or cartridge I/O — check mapper
                // for readable expansion registers ($5000-$5FFF).
                if (cartridge_ && addr >= 0x5000 && addr < 0x6000) {
                    if (auto* m = cartridge_->get_mapper()) {
                        bool handled = false;
                        uint8_t val = m->expansion_read(addr, handled);
                        if (handled) {
                            BUS_SET_DATA(pins_, val);
                        }
                    }
                }
            }
        }
    } else {
        // ---- WRITE ----
        const uint8_t data = BUS_GET_DATA(pins_);

        {
            const uint16_t block = bus_.cpu_write_block[addr >> 12];
            if (likely(block < nes_bus::BLOCK_SENTINEL_MIN)) {
                // Block hit: WRAM, PRG-RAM, or expansion write
                bus_.cpu_block_write(block, addr, data);
            } else if (block == nes_bus::BLOCK_PPU_REGS) {
                // PPU registers ($2000-$3FFF, mirrored every 8 bytes)
                auto [cpu_result, ppu_result] = board_.ppu.service_cpu_bus(
                    pins_, board_.ppu.bus_snapshot_);
                pins_ = cpu_result;
                board_.ppu.bus_snapshot_ = ppu_result;
                // service_cpu_bus may have placed a new address on the PPU
                // bus ($2006/$2007).  Let the cartridge observe it.
                if (cartridge_) {
                    board_.ppu.bus_snapshot_ = cartridge_->ppu_memory_tick(
                        board_.ppu.bus_snapshot_, &bus_, board_.ppu.ppu_dot_count_);
                    // PPUCTRL write — notify mapper for CHR bank splitting
                    if ((addr & 7) == 0) {
                        if (cartridge_->handle_ppuctrl_write(data)) {
                            cartridge_->update_bank_map(&bus_, bus_.ciram);
                        }
                    }
                }
            } else if (block == nes_bus::BLOCK_APU_IO) {
                // APU/IO registers ($4000-$4FFF)
                if (addr == 0x4014) {
                    // OAM DMA trigger
                    dma_page_ = data;
                    dma_addr_ = 0x00;
                    dma_transfer_ = true;
                } else if (addr == 0x4016) {
                    // Drive LATCH signal on both controller ports.
                    // Bit 0 of data: 1 = LATCH high, 0 = LATCH low.
                    const uint32_t latch_mask = 1u << PortSignals::NESControllerBit::NES_LATCH;
                    const uint32_t latch_val  = (data & 1) ? latch_mask : 0;
                    for (size_t cp = 0; cp < 2 && cp < get_ports().size(); cp++)
                        get_port(cp)->write_system_signals(latch_mask, latch_val);
                }
                // FDS disk I/O writes ($4020-$4026) — forward to mapper
                else if (addr >= 0x4020 && cartridge_) {
                    if (cartridge_->handle_mapper_write(addr, data)) {
                        cartridge_->update_bank_map(&bus_, bus_.ciram);
                    }
                }
                // Other APU writes ($4000-$4013, $4015, $4017) handled by CPU PHI1
            } else {
                // BLOCK_OPEN_BUS — mapper register write ($5xxx expansion
                // or $8000+ PRG space).  Delegates to mapper->register_write.
                if (cartridge_) {
                    if (cartridge_->handle_mapper_write(addr, data)) {
                        cartridge_->update_bank_map(&bus_, bus_.ciram);
                    }
                }
            }
        }
    }

    // ====================================================================
    // Interrupt wire handling — post bus-dispatch update
    // ====================================================================
    NES_PROF_END(bus_dispatch_cycles, bus);

    NES_PROF_START(irq);

    // Re-transfer PPU /NMI after bus dispatch — service_cpu_bus() may have
    // changed NMI state ($2002 read clears VBL, $2000 write toggles enable).
    pins_ = PPU_CPU_BITMIX(pins_, board_.ppu.bus_snapshot_);

    // Sample NMI pin AFTER bus dispatch so the CPU sees the post-operation
    // pin state.  End of PHI2 and start of PHI1 are the same clock edge;
    // sampling here is equivalent to sampling at the end of PHI2.
    // The 1-cycle-before-acting delay is inherent: edge latched at end of
    // cycle N → process_interrupt_detection at PHI2 of N+1 sees it.
    board_.cpu.sample_nmi_pin(pins_);

    // IRQ — level-sensitive (active low)
    // Mapper IRQ (e.g. MMC3 scanline counter) stays asserted until the game
    // explicitly acknowledges it by writing to the appropriate mapper register
    // ($E000 for MMC3).  Do NOT auto-clear — the line must remain low so the
    // CPU's level-sensitive detection can sample it reliably.
    bool irq_asserted = false;
    if (cartridge_ && cartridge_->irq_state()) {
        irq_asserted = true;
    }
    if (board_.cpu.apu_irq()) {
        irq_asserted = true;
    }
    if (irq_asserted) {
        BUS_CLR_BIT(pins_, BUS_IRQ_BIT);
    } else {
        BUS_SET_BIT(pins_, BUS_IRQ_BIT);
    }
    NES_PROF_END(irq_nmi_cycles, irq);

    // PHI1: CPU internal operations (including APU clock)
    NES_PROF_START(phi1);
    pins_ = board_.cpu.tick<chip::RICOH_2A03::Phase::PHI1>(pins_);

    // ====================================================================
    // Audio sample generation
    // In multi-threaded mode the audio thread produces samples.
    // ====================================================================
    if (!apu_synth_engine_) {
        if (--audio_sample_counter_ == 0) {
            audio_sample_counter_ = audio_sample_period_;
            float sample = board_.cpu.generate_audio_sample();
            if (cartridge_) sample += cartridge_->audio_output();
            if (audio_port_) {
                audio_port_->drive_sample(sample);
            } else {
                audio_ring_buf_.write(&sample, 1);
            }
        }
    }

    // ====================================================================
    // DMC DMA — service sample fetch requests from the APU's DMC channel.
    // On real hardware this steals 1-4 CPU cycles; for now we do an
    // instantaneous read to get the DMC functionally working.
    // ====================================================================
    if (unlikely(board_.cpu.apu_needs_dma())) {
        uint16_t dmc_addr = board_.cpu.apu_dma_address();
        uint8_t sample = bus_.cpu_read(dmc_addr);
        board_.cpu.apu_load_dma_sample(sample);
    }

    NES_PROF_END(cpu_phi1_cycles, phi1);

    total_cycles_++;
}

template<NintendoVariant V>
void NintendoSystem<V>::set_controller_state(int controller, uint8_t state) {
    if (controller < 0 || controller >= static_cast<int>(get_ports().size())) return;

    auto* dev = get_port(controller)->get_attached_device();
    if (auto* pad = dynamic_cast<device::input::NesStandardController*>(dev)) {
        for (int i = 0; i < 8; i++) {
            pad->set_button_state(
                static_cast<device::input::NesStandardController::Button>(1 << i),
                (state >> i) & 1);
        }
    }
}

template<NintendoVariant V>
void NintendoSystem<V>::set_audio_sample_rate(uint32_t rate) {
    audio_sample_rate_ = rate;
}

template<NintendoVariant V>
bool NintendoSystem<V>::save_state(const std::string& filename) const {
    if (!initialized_) return false;

    std::ofstream f(filename, std::ios::binary);
    if (!f.is_open()) return false;

    // Magic + version
    const char magic[4] = {'C','S','S','1'};  // cermu save state v1
    f.write(magic, 4);

    // CPU state — save pins and the full register file
    f.write(reinterpret_cast<const char*>(&pins_), sizeof(pins_));

    // PPU state
    f.write(reinterpret_cast<const char*>(&board_.ppu.regs_), board_.ppu.num_regs_);
    f.write(reinterpret_cast<const char*>(bus_.ciram), nes_bus::CIRAM_SIZE);
    f.write(reinterpret_cast<const char*>(board_.ppu.oam.bytes), sizeof(board_.ppu.oam.bytes));
    f.write(reinterpret_cast<const char*>(board_.ppu.palette.data()), board_.ppu.palette.size());
    f.write(reinterpret_cast<const char*>(&board_.ppu.internal), sizeof(board_.ppu.internal));
    int16_t sl = board_.ppu.scanline; f.write(reinterpret_cast<const char*>(&sl), sizeof(sl));
    uint16_t cy = board_.ppu.cycle;   f.write(reinterpret_cast<const char*>(&cy), sizeof(cy));
    uint64_t fc = board_.ppu.frame_count; f.write(reinterpret_cast<const char*>(&fc), sizeof(fc));

    // Bus state -- CPU RAM
    f.write(reinterpret_cast<const char*>(bus_.cpu_ram), nes_bus::WRAM_SIZE);
    f.write(reinterpret_cast<const char*>(&dma_page_), 1);
    f.write(reinterpret_cast<const char*>(&dma_addr_), 1);
    f.write(reinterpret_cast<const char*>(&dma_data_), 1);
    uint8_t dma_flags = (dma_transfer_ ? 1 : 0) | (dma_dummy_ ? 2 : 0);
    f.write(reinterpret_cast<const char*>(&dma_flags), 1);
    f.write(reinterpret_cast<const char*>(&system_clock_counter_), sizeof(system_clock_counter_));

    // PRG RAM (if present -- saved from flat mem)
    if (bus_.prg_ram && bus_.prg_ram_size > 0) {
        uint32_t ram_size = bus_.prg_ram_size;
        f.write(reinterpret_cast<const char*>(&ram_size), sizeof(ram_size));
        f.write(reinterpret_cast<const char*>(bus_.prg_ram), ram_size);
    } else {
        uint32_t zero = 0;
        f.write(reinterpret_cast<const char*>(&zero), sizeof(zero));
    }

    log_info("%s: Saved state to %s\n", Traits::name, filename.c_str());
    return true;
}

template<NintendoVariant V>
bool NintendoSystem<V>::load_state(const std::string& filename) {
    if (!initialized_) return false;

    std::ifstream f(filename, std::ios::binary);
    if (!f.is_open()) return false;

    char magic[4];
    f.read(magic, 4);
    if (magic[0] != 'C' || magic[1] != 'S' || magic[2] != 'S' || magic[3] != '1') {
        log_info("%s: Invalid save state file\n", Traits::name);
        return false;
    }

    // CPU pins
    f.read(reinterpret_cast<char*>(&pins_), sizeof(pins_));

    // PPU state
    f.read(reinterpret_cast<char*>(&board_.ppu.regs_), board_.ppu.num_regs_);
    f.read(reinterpret_cast<char*>(bus_.ciram), nes_bus::CIRAM_SIZE);
    f.read(reinterpret_cast<char*>(board_.ppu.oam.bytes), sizeof(board_.ppu.oam.bytes));
    f.read(reinterpret_cast<char*>(board_.ppu.palette.data()), board_.ppu.palette.size());
    f.read(reinterpret_cast<char*>(&board_.ppu.internal), sizeof(board_.ppu.internal));
    int16_t sl; f.read(reinterpret_cast<char*>(&sl), sizeof(sl)); board_.ppu.scanline = sl;
    uint16_t cy; f.read(reinterpret_cast<char*>(&cy), sizeof(cy)); board_.ppu.cycle = cy;
    uint64_t fc; f.read(reinterpret_cast<char*>(&fc), sizeof(fc)); board_.ppu.frame_count = fc;

    // Bus state
    f.read(reinterpret_cast<char*>(bus_.cpu_ram), nes_bus::WRAM_SIZE);
    f.read(reinterpret_cast<char*>(&dma_page_), 1);
    f.read(reinterpret_cast<char*>(&dma_addr_), 1);
    f.read(reinterpret_cast<char*>(&dma_data_), 1);
    uint8_t dma_flags; f.read(reinterpret_cast<char*>(&dma_flags), 1);
    dma_transfer_ = (dma_flags & 1) != 0;
    dma_dummy_ = (dma_flags & 2) != 0;
    f.read(reinterpret_cast<char*>(&system_clock_counter_), sizeof(system_clock_counter_));

    // Derive fast-path dividers from restored system_clock_counter
    cpu_div_ = static_cast<uint8_t>(system_clock_counter_ % 3);
    dma_odd_cycle_ = (system_clock_counter_ & 1) != 0;

    // PRG RAM
    uint32_t ram_size = 0;
    f.read(reinterpret_cast<char*>(&ram_size), sizeof(ram_size));
    if (ram_size > 0 && bus_.prg_ram && bus_.prg_ram_size >= ram_size) {
        f.read(reinterpret_cast<char*>(bus_.prg_ram), ram_size);
    }

    log_info("%s: Loaded state from %s\n", Traits::name, filename.c_str());
    return true;
}

template<NintendoVariant V>
void NintendoSystem<V>::power_cycle() {
    eject_cartridge();
    reset();
}

// ============================================================================
// CONNECTOR PORT SETUP — NES
// ============================================================================
// NES has: 2× front controller ports (7-pin) and 1× bottom expansion port (48-pin).
// Controller ports use a serial shift-register protocol (LATCH + CLK + D0).
// Port manifests are declared in nes_system.hpp (kNESManifest / kFCManifest).
// ============================================================================
// Debug / Test harness helpers
// ============================================================================

template<NintendoVariant V>
uint8_t NintendoSystem<V>::peek_memory(uint16_t addr) const {
    // Block dispatch first — consistent with the tick loop's read path.
    uint16_t block = bus_.cpu_read_block[addr >> 12];
    if (block < nes_bus::BLOCK_SENTINEL_MIN) {
        return bus_.cpu_block_read(block, addr);
    }

    // PPU registers ($2000-$3FFF): side-effect-free peek
    if (block == nes_bus::BLOCK_PPU_REGS) {
        return board_.ppu.cpu_peek(addr);
    }

    return 0;
}

template<NintendoVariant V>
void NintendoSystem<V>::poke_memory(uint16_t addr, uint8_t value) {
    // All writable ranges: block dispatch (WRAM, PRG-RAM, expansion)
    uint16_t block = bus_.cpu_write_block[addr >> 12];
    if (block < nes_bus::BLOCK_SENTINEL_MIN) {
        bus_.cpu_block_write(block, addr, value);
    }
}

template<NintendoVariant V>
uint8_t NintendoSystem<V>::peek_ppu_memory(uint16_t addr) const {
    addr &= 0x3FFF;

    // Palette RAM ($3F00-$3F1F, mirrors above $3F20)
    if (addr >= 0x3F00) {
        return board_.ppu.palette[PPU::pal_mirror_[addr & 0x1F]] & 0x3F;
    }

    // CHR + nametable via block dispatch
    uint16_t block = bus_.ppu_read_block[addr >> nes_bus::PPU_PAGE_SHIFT];
    if (block < nes_bus::BLOCK_SENTINEL_MIN) {
        return bus_.ppu_block_read(block, addr);
    }
    return 0;
}

template<NintendoVariant V>
uint16_t NintendoSystem<V>::get_cpu_pc() const {
    return static_cast<uint16_t>(board_.cpu.get(PC));
}

template<NintendoVariant V>
void NintendoSystem<V>::set_cpu_pc(uint16_t addr) {
    board_.cpu.set(PC, addr);
}


// ============================================================================
// Explicit Template Instantiations
// ============================================================================

template class systems::nes::NintendoSystem<systems::nes::NintendoVariant::NES>;
template class systems::nes::NintendoSystem<systems::nes::NintendoVariant::FAMICOM>;

// ============================================================================
// SYSTEM REGISTRATION
// ============================================================================

REGISTER_SYSTEM(systems::nes::NESSystem::static_descriptor(), []() {
    return std::make_unique<systems::nes::NESSystem>();
})

REGISTER_SYSTEM(systems::nes::FamicomSystem::static_descriptor(), []() {
    return std::make_unique<systems::nes::FamicomSystem>();
})
} // namespace systems::nes