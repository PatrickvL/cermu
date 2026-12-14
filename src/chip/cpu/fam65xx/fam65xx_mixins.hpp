#pragma once
/*
 * fam65xx_mixins.hpp - Conditional Feature Mixins for MOS 65xx Family
 *
 * This file contains mixin classes that add processor-specific data and
 * functionality only when the corresponding feature is enabled via CPUTraits.
 * Empty base optimization ensures zero overhead when features are disabled.
 */

#include "chip/cpu/fam65xx/fam65xx_processor_traits.hpp"
#include "chip/cpu/fam65xx/fam65xx_types.hpp" // For bus_state_t
#include "chip/sound/nes_apu.hpp"  // For nes6502_apu::APU class
#include "core/ioport.hpp" // For io_port<Mask> and io_port_state
#include "utils/audio_cmd_queue.hpp"  // For AudioCommandQueue (used by apu_mixin_t inline methods)
#include <cstdint>
#include <cstdio>          // For printf in debug output
#include <type_traits>

namespace chip::inline cpu {
namespace fam65xx {

// ============================================================================
// EMPTY BASES FOR DISABLED FEATURES (processor-specific to avoid collisions)
// ============================================================================

// Separate empty types per feature to prevent duplicate base class errors
struct empty_io_port_mixin_t {};
struct empty_apu_mixin_t {};

// ============================================================================
// I/O PORT MIXIN (6510-style processors)
// ============================================================================

// I/O Port functionality for processors like MOS 6510 (C64/C128)
template <const CPUTraits &Traits> struct io_port_mixin_t {
  // I/O Port storage (DDR, data, pins — aligned to 4 bytes)
  io_port_state io_port_regs;

  // Non-owning view over the storage, with compile-time pin mask
  io_port<Traits.io_port_mask> port{io_port_regs};

  // Typed bank-change callback for memory banking.
  // Called when I/O port banking bits (0-2) change. Context is typically the
  // system struct (e.g. c64_t*) so the callback can reconfigure the PLA.
  using bank_change_fn_t = void(*)(void* context, uint8_t banking_bits);
  bank_change_fn_t bank_change_fn = nullptr;
  void*            bank_change_ctx = nullptr;

  // Initialize I/O port with explicit initial values (no hardcoded defaults).
  // System layer provides chip-appropriate values:
  //   C64:      init_io_port(0x2F, 0x17, 0x17)
  //   C16/Plus4: init_io_port(0x00, 0x00, 0xFF)
  void init_io_port(uint8_t init_ddr = 0x2F, uint8_t init_data = 0x17,
                    uint8_t init_pins = 0x17) {
    port.reset(init_ddr, init_data, init_pins);
  }

  // Write to Data Direction Register ($00)
  void write_io_ddr(uint8_t value) {
    uint8_t changed = port.write_ddr(value);
    // If DDR changes affect banking bits (0-2), notify via bank_change callback
    if ((changed & 0x07) && bank_change_fn) {
      bank_change_fn(bank_change_ctx, port.output() & 0x07);
    }
  }

  // Write to Port data register ($01)
  void write_io_data(uint8_t value) {
    uint8_t changed = port.write_data(value);
    // If banking bits (0-2) changed, notify via bank_change callback
    if ((changed & 0x07) && bank_change_fn) {
      bank_change_fn(bank_change_ctx, port.output() & 0x07);
    }
  }

  // Read from Port (combines output and input based on direction)
  uint8_t read_io_port() const {
    return port.read();
  }

  // Update external input pins (for cartridge/tape interface)
  void set_io_input(uint8_t value) { port.set_input(value); }
};

// Note: 16-bit register support is now handled by fam65xx_register_mixins.hpp
// The register layout mixins provide both narrow and wide register support
// with automatic mode switching based on M and X flags.

// ============================================================================
// APU MIXIN (NES 6502 Audio Processing Unit)
// ============================================================================

// APU functionality for NES 6502 processors with integrated audio.
//
// Supports two operating modes:
//   Single-threaded (cmd_queue == nullptr):
//     clock_apu() runs the full APU tick; generate_audio_sample() returns a
//     mixed sample.  This is the legacy path.
//   Multi-threaded  (cmd_queue != nullptr):
//     clock_apu() runs tick_mmio() only (IRQ, DMA, $4015 state).  Register
//     writes and DMC sample bytes are enqueued for the audio thread which
//     runs a second APU instance via NesApuSynthEngine.
template <const CPUTraits &Traits> struct apu_mixin_t {
  // APU instance (aligned for performance)
  struct alignas(8) {
    nes6502_apu::APU *apu_instance = nullptr;
    AudioCommandQueue *cmd_queue = nullptr;  // null → single-threaded mode
    uint64_t cycle_count = 0;                // monotonic CPU cycle counter
    bool is_pal = false;
    uint8_t _padding[7]{};
  } apu_state;

  // Initialize APU (first-time creation only)
  void init_apu() {
    destroy_apu(); // Free any existing instance before creating a new one
    apu_state.is_pal = false;               // Default to NTSC
    apu_state.apu_instance = new nes6502_apu::APU(apu_state.is_pal);
  }

  // Reset APU to power-up state (preserves the existing instance)
  void reset_apu() {
    if (apu_state.apu_instance) {
      apu_state.apu_instance->reset_to_soft_state();
    }
    apu_state.cycle_count = 0;
  }

  // Cleanup APU
  void destroy_apu() {
    if (apu_state.apu_instance != nullptr) {
      delete apu_state.apu_instance;
      apu_state.apu_instance = nullptr;
    }
  }

  /// Connect a command queue to enable multi-threaded audio mode.
  /// Pass nullptr to revert to single-threaded mode.
  void set_audio_cmd_queue(AudioCommandQueue* queue) {
    apu_state.cmd_queue = queue;
  }

  /// Current CPU cycle count (for AudioThread::signal_progress).
  uint64_t apu_cycle_count() const { return apu_state.cycle_count; }

  // APU register write handler ($4000-$4017)
  bool write_apu_register(uint16_t addr, uint8_t value) {
    if (addr >= 0x4000 && addr <= 0x4017) {
      if (apu_state.apu_instance) {
        // Always apply to the emu-thread APU (maintains MMIO state)
        bus_state_t bus_state = 0;
        FAM65XX_SET_ADDR(bus_state, addr);
        FAM65XX_SET_DATA(bus_state, value);
        apu_state.apu_instance->write(addr, value, bus_state);
      }
      // Multi-threaded: also enqueue for the audio thread's APU
      if (apu_state.cmd_queue) {
        apu_state.cmd_queue->push_write(
            apu_state.cycle_count,
            static_cast<uint8_t>(addr & 0x1F),
            value);
      }
      return true; // Handled
    }
    return false; // Not APU register
  }

  // APU register read handler ($4015)
  bool read_apu_register(uint16_t addr, uint8_t &value) {
    if (addr == 0x4015) {
      if (apu_state.apu_instance) {
        // Read from the emu-thread APU (both modes)
        bus_state_t bus_state = 0;
        FAM65XX_SET_ADDR(bus_state, addr);
        bus_state = apu_state.apu_instance->read(addr, bus_state);
        value = FAM65XX_GET_DATA(bus_state);
      } else {
        value = 0;
      }
      return true; // Handled
    }
    return false; // Not APU register
  }

  // Clock APU (called every CPU cycle).
  // Single-threaded: runs the full tick (synthesis + MMIO).
  // Multi-threaded:  runs tick_mmio() only (IRQ, DMA, $4015).
  bus_state_t clock_apu(bus_state_t bus_state) {
    if (apu_state.apu_instance) {
      if (apu_state.cmd_queue) {
        apu_state.apu_instance->tick_mmio();
      } else {
        apu_state.apu_instance->tick(bus_state);
      }
    }
    apu_state.cycle_count++;
    return bus_state;
  }

  // Generate audio sample (single-threaded mode only).
  // In multi-threaded mode returns 0 — audio comes from the synth engine.
  float generate_audio_sample() {
    if (apu_state.cmd_queue) {
      return 0.0f;
    }
    if (apu_state.apu_instance) {
      return apu_state.apu_instance->sample();
    }
    return 0.0f;
  }

  // DMC DMA handling
  bool apu_needs_dma() const {
    return apu_state.apu_instance && apu_state.apu_instance->dmc_needs_sample();
  }

  uint16_t apu_dma_address() const {
    return apu_state.apu_instance ? apu_state.apu_instance->dmc_sample_address()
                                  : 0;
  }

  void apu_load_dma_sample(uint8_t data) {
    if (apu_state.apu_instance) {
      apu_state.apu_instance->dmc_load_sample(data);
    }
    // Multi-threaded: also enqueue for the audio thread's APU
    if (apu_state.cmd_queue) {
      apu_state.cmd_queue->push_dmc_sample(apu_state.cycle_count, data);
    }
  }

  // APU IRQ status
  bool apu_irq() const {
    return apu_state.apu_instance && apu_state.apu_instance->irq();
  }

  // Set PAL/NTSC mode
  void set_apu_region(bool is_pal_region) {
    if (apu_state.is_pal == is_pal_region)
      return;

    apu_state.is_pal = is_pal_region;
    if (apu_state.apu_instance) {
      destroy_apu();
      init_apu();
    }
  }

  // Get the APU instance pointer (for debug GUI / chip registration)
  nes6502_apu::APU* get_apu() const {
    return apu_state.apu_instance;
  }
};

// ============================================================================
// CONDITIONAL MIXIN TYPE SELECTION
// ============================================================================

// Use std::conditional to include mixins only when features are present
template <const CPUTraits &Traits>
using io_port_base_t =
    std::conditional_t<Traits.has_io_port(), io_port_mixin_t<Traits>,
                       empty_io_port_mixin_t>;

// Note: Register layout selection is now handled by register_base_t in
// fam65xx_register_mixins.hpp

template <const CPUTraits &Traits>
using apu_base_t = std::conditional_t<Traits.peripheral.has_sound(),
                                      apu_mixin_t<Traits>, empty_apu_mixin_t>;

} // namespace fam65xx
} // namespace chip::cpu