#pragma once
/*
 * hudson_huc6280.h — Hudson HuC6280 CPU type (separation layer)
 *
 * Defines the Hudson Soft HuC6280 CPU trait.  The HuC6280 is the
 * TurboGrafx-16/PC Engine CPU — a CMOS 65xx with HuC6280 extensions,
 * variable clock, HuC6280-style banking, and an integrated PSG.
 * No dedicated pin layout yet — falls through to generic DIP fallback.
 */

#include "chip/cpu/fam65xx/fam65xx.hpp"

namespace chip::inline cpu {
namespace fam65xx {

inline constexpr CPUTraits HUDSON_HUC6280Traits = {
    "Hudson Soft",    // vendor
    "HuC6280",        // chip_id
    "Hudson HuC6280", // display_name
    CoreFlags::CMOS_BASE_FLAGS | CPUCoreFlags::HUC6280_EXTENDED |
        CPUCoreFlags::VARIABLE_CLOCK | CPUCoreFlags::HAS_BANKING, // core_flags
    21,                                                 // address_bits
    0x00,                                               // io_port_mask
    BankingType::HUC6280,                               // banking
    {SoundChip::HUC6280_PSG, DMAController::NONE, true} // peripheral
};

} // namespace fam65xx

using HUDSON_HUC6280 = fam65xx::fam65xx_t<fam65xx::HUDSON_HUC6280Traits>;
} // namespace chip::cpu
