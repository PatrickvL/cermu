#pragma once

#include <cstdint>
#include "chip/memory/memory_chip_base.hpp"

namespace chip::inline memory {
// ============================================================================
// MOS Technology 2114 Static RAM — 1K × 4-bit
// ============================================================================
//
// Used as Color RAM in C64 at $D800–$DBFF.
// Only the lower 4 bits of each byte are significant (color indices 0–15).
// https://www.amiga-stuff.com/hardware/1kx4-sram.html
//
// HARDWARE CONNECTION: PLA _GRW Signal Control
// ============================================
// In C64 hardware, the #WE (Write Enable) pin is driven by the PLA's _GRW
// output.  The PLA blocks writes when:
//   - I/O region is disabled (Character ROM visible instead)
//   - Address is outside $D800–$DBFF
//   - CPU is reading, not writing
//   - Memory banking prevents I/O access
//
class MOS2114 : public MemoryChipBase {
public:
    uint8_t memory[1024];  // 1K × 4-bit Color RAM (public for VIC-II access)

    MOS2114();
    ~MOS2114() override = default;

    // --- ChipBase bus interface (MMIO) ---
    bool has_mmio() const override { return true; }
    bus_state_t on_bus_read(bus_state_t bus) noexcept override {
        return bus_read(this, bus);
    }
    bus_state_t on_bus_write(bus_state_t bus) noexcept override {
        return bus_write(this, bus);
    }

    // --- CS-tick: self-dispatch when chip-selected ---
    bus_state_t tick_mmio(bus_state_t bus) noexcept {
        if (is_cs_selected(bus)) {
            bus = BUS_GET_BIT(bus, BUS_RW_BIT)
                ? bus_read(this, bus) : bus_write(this, bus);
            mark_cs_serviced(bus);
        }
        return bus;
    }

    // --- ChipBase interface ---
#ifdef CERMU_HAS_GUI
    bool has_settings_content() const override;
    void render_settings_content() override;
    ChipLayout* create_chip_layout() const override;
    std::vector<PinSignalState> get_layout_pin_states(ChipLayout& layout) override;
#endif

    // --- Bus interface (static methods matching I/O handler table signature) ---
    static bus_state_t bus_read(void* context, bus_state_t bus_state);
    static bus_state_t bus_write(void* context, bus_state_t bus_state);

private:
#ifdef CERMU_HAS_CHIP_DEBUG
    void register_debug_fields();
#endif
};
} // namespace chip::memory
