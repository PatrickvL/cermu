#pragma once
/*
 * mapper_118_txsrom.h — iNES Mapper 118 (TxSROM / MMC3 variant)
 *
 * Identical to standard MMC3 (Mapper 004) except nametable mirroring
 * is controlled by CHR bank D7 instead of the $A000 mirroring register.
 * This allows per-nametable-slot CIRAM page selection.
 *
 * Games: Armadillo, Pro Sport Hockey, Goal! Two
 *
 * Registers: Same as MMC3, but:
 *   $A000 mirroring register is IGNORED.
 *   Nametable page for each slot is taken from bit 7 of the CHR bank
 *   register that maps into that slot's address range.
 */

#include "systems/nes/cartridge/mappers/mapper_helpers.hpp"
#include <cstring>


namespace systems::inline nintendo::nes {
class Mapper118 : public Mapper {
private:

    uint8_t target_register_ = 0;
    bool prg_bank_mode_ = false;
    bool chr_inversion_ = false;
    uint8_t registers_[8] = {};

    bool prg_ram_enabled_ = true;
    bool prg_ram_write_protect_ = false;

    mapper_helpers::MMC3IRQ irq_;

    uint32_t prg_bank_[4] = {};
    uint32_t chr_bank_[8] = {};

    void update_prg_banks() {
        uint32_t total_8k = static_cast<uint32_t>(prg_rom_size_ / 0x2000);
        if (total_8k == 0) total_8k = 1;
        uint32_t last_bank = total_8k - 1;
        if (!prg_bank_mode_) {
            prg_bank_[0] = (registers_[6] & 0x3F) % total_8k;
            prg_bank_[1] = (registers_[7] & 0x3F) % total_8k;
            prg_bank_[2] = (total_8k >= 2) ? total_8k - 2 : 0;
            prg_bank_[3] = last_bank;
        } else {
            prg_bank_[0] = (total_8k >= 2) ? total_8k - 2 : 0;
            prg_bank_[1] = (registers_[7] & 0x3F) % total_8k;
            prg_bank_[2] = (registers_[6] & 0x3F) % total_8k;
            prg_bank_[3] = last_bank;
        }
    }

    void update_chr_banks() {
        uint32_t chr_1k = static_cast<uint32_t>(chr_mem_size_ / 0x0400);
        if (chr_1k == 0) chr_1k = 1;
        if (!chr_inversion_) {
            chr_bank_[0] = ((registers_[0] & 0xFE) + 0) % chr_1k;
            chr_bank_[1] = ((registers_[0] & 0xFE) + 1) % chr_1k;
            chr_bank_[2] = ((registers_[1] & 0xFE) + 0) % chr_1k;
            chr_bank_[3] = ((registers_[1] & 0xFE) + 1) % chr_1k;
            chr_bank_[4] = registers_[2] % chr_1k;
            chr_bank_[5] = registers_[3] % chr_1k;
            chr_bank_[6] = registers_[4] % chr_1k;
            chr_bank_[7] = registers_[5] % chr_1k;
        } else {
            chr_bank_[0] = registers_[2] % chr_1k;
            chr_bank_[1] = registers_[3] % chr_1k;
            chr_bank_[2] = registers_[4] % chr_1k;
            chr_bank_[3] = registers_[5] % chr_1k;
            chr_bank_[4] = ((registers_[0] & 0xFE) + 0) % chr_1k;
            chr_bank_[5] = ((registers_[0] & 0xFE) + 1) % chr_1k;
            chr_bank_[6] = ((registers_[1] & 0xFE) + 0) % chr_1k;
            chr_bank_[7] = ((registers_[1] & 0xFE) + 1) % chr_1k;
        }
    }

public:
    Mapper118(uint8_t /*prgBanks*/, uint8_t /*chrBanks*/) {}

    bool irq_state() override { return irq_.active; }
    void irq_clear() override { irq_.active = false; }
    void notify_a12(bool a12_high, uint64_t ppu_cycle) override { irq_.notify_a12(a12_high, ppu_cycle); }

    void reset() override {
        target_register_ = 0;
        prg_bank_mode_ = false;
        chr_inversion_ = false;
        std::memset(registers_, 0, sizeof(registers_));
        prg_ram_enabled_ = true;
        prg_ram_write_protect_ = false;
        irq_.reset();
        update_prg_banks();
        update_chr_banks();
    }

    void get_prg_bank_config(MapperBankConfig& config) const override {
        const uint32_t prg_mask = static_cast<uint32_t>(prg_rom_size_) - 1;
        for (int slot = 0; slot < 4; slot++) {
            uint32_t bank_base = prg_bank_[slot] * 0x2000;
            for (int half = 0; half < 2; half++) {
                uint32_t offset = (bank_base + half * 0x1000) & prg_mask;
                config.prg_pages[slot * 2 + half] = prg_rom_ + offset;
            }
        }
        config.prg_ram_base = prg_ram_;
        config.prg_ram_size = static_cast<uint32_t>(prg_ram_size_);
        config.prg_ram_enabled = prg_ram_enabled_ && (prg_ram_ != nullptr);
        config.prg_ram_write_protected = prg_ram_write_protect_;
    }

    void get_chr_bank_config(MapperChrConfig& config) const override {
        const uint32_t chr_mask = static_cast<uint32_t>(chr_mem_size_) - 1;
        for (int i = 0; i < 8; i++) {
            uint32_t offset = (chr_bank_[i] * 0x0400) & chr_mask;
            if (chr_is_ram_) {
                config.chr_pages[i] = chr_mem_ + offset;
                config.chr_writable[i] = true;
            } else {
                config.chr_pages[i] = chr_mem_ + offset;
                config.chr_writable[i] = false;
            }
        }

        // TxSROM: nametable mirroring from CHR bank D7
        // NT addresses route through CHR banking: $2000→$0000, $2400→$0400,
        // $2800→$0800, $2C00→$0C00.  The CHR bank register covering each
        // address provides bit 7 as CIRAM A10.
        //
        // Without inversion: R0 is 2KB ($0000-$07FF) → NT0+NT1, R1 is 2KB
        //   ($0800-$0FFF) → NT2+NT3.
        // With inversion: R2=$0000→NT0, R3=$0400→NT1, R4=$0800→NT2,
        //   R5=$0C00→NT3 (each 1KB).
        if (!chr_inversion_) {
            config.nt_page[0] = (registers_[0] >> 7) & 0x01;
            config.nt_page[1] = (registers_[0] >> 7) & 0x01;  // still R0 (2KB)
            config.nt_page[2] = (registers_[1] >> 7) & 0x01;
            config.nt_page[3] = (registers_[1] >> 7) & 0x01;  // still R1 (2KB)
        } else {
            config.nt_page[0] = (registers_[2] >> 7) & 0x01;
            config.nt_page[1] = (registers_[3] >> 7) & 0x01;
            config.nt_page[2] = (registers_[4] >> 7) & 0x01;
            config.nt_page[3] = (registers_[5] >> 7) & 0x01;
        }
        config.custom_nt = true;  // TxSROM: nametable derived from CHR bank D7
    }

    // Do NOT override mirror() — TxSROM uses nt_page[] from get_chr_bank_config()

    bool register_write(uint16_t addr, uint8_t data) override {
        if (addr < 0x8000) return false;

        bool even = !(addr & 0x0001);

        if (addr <= 0x9FFF) {
            if (even) {
                target_register_ = data & 0x07;
                prg_bank_mode_ = (data & 0x40) != 0;
                chr_inversion_ = (data & 0x80) != 0;
            } else {
                registers_[target_register_] = data;
            }
            update_prg_banks();
            update_chr_banks();
            return true;
        } else if (addr <= 0xBFFF) {
            if (even) {
                // Mirroring register is IGNORED on TxSROM — controlled by CHR D7
            } else {
                prg_ram_enabled_ = (data & 0x80) != 0;
                prg_ram_write_protect_ = (data & 0x40) != 0;
            }
            return true;
        } else {
            irq_.write(addr, data);
            return false;
        }
    }
};
} // namespace systems::nes

