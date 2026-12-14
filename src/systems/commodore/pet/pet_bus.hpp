#pragma once
/*
 * pet_bus.h — Commodore PET Bus State
 *
 * Simple bus structure for the PET.  The PET has a straightforward
 * fixed memory map (no PLA, no banking), making the bus logic simpler
 * than the C64 or even the VIC-20.
 */

#include <cstdint>

#include "core/bus_cycle_interface.hpp"
#include "core/system_lines.hpp"
#include "chip/cpu/fam65xx/mos6502.hpp"

// PET default bus state — MOS6502 defaults + data lines all high (pull-up)
#define PET_BUS_DEFAULT_STATE \
    (chip::MOS6502::default_bus_state() | BUS_DATA_MASK)

namespace systems::inline commodore::pet {
// PET bus structure
struct pet_bus_t {
    bus_state_t state;
    bus_state_t default_state;
};
} // namespace systems::pet
