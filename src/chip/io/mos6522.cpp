#include "chip/io/mos6522.hpp"
#include "core/chip_manifest.hpp"
#include "core/chip_registry.hpp"
#include <cstring>
#include <cstdlib>
#include <cstdio>
using namespace chip::mos6522::reg;

namespace chip::inline io {
#ifdef CERMU_HAS_GUI
bool mos6522_t::has_settings_content() const { return true; }
#endif

void mos6522_t::set_port_a_read_callback(uint8_t (*callback)(void*, uint8_t), void* context) {
    port_a_read_callback = callback;
    port_a_read_context = context;
}

void mos6522_t::set_port_b_read_callback(uint8_t (*callback)(void*, uint8_t), void* context) {
    port_b_read_callback = callback;
    port_b_read_context = context;
}
void mos6522_t::reset() {
    // Reset ports via io_port (sets DDR=0, ORA/ORB=0xFF, pins=0xFF)
    port_a.reset(0x00, 0xFF, 0xFF);
    port_b.reset(0x00, 0xFF, 0xFF);

    // Reset timers
    timer1_latch = 0xFFFF;
    timer1_counter = 0xFFFF;
    timer2_latch = 0xFFFF;
    timer2_counter = 0xFFFF;

    // Reset control registers
    acr = 0x00;
    pcr = 0x00;
    ifr = 0x00;
    ier = 0x00;

    // Reset timer state
    timer1_running = false;
    timer2_running = false;

    // Reset interrupt state (preserves interrupt_bit — that's hardware wiring config)
    interrupt_active = false;

    // Reset CA1/CB1 pin state
    ca1_pin_ = true;
    ca1_prev_ = true;
    cb1_pin_ = true;
    cb1_prev_ = true;
}

void mos6522_t::bus_attach(void* b) {
    bus = b;
}

bus_state_t mos6522_t::registers_read(bus_state_t bus_state) {

    uint8_t reg = BUS_GET_ADDR(bus_state) & 0x0F; // 16 registers

    switch (reg) {
        case PORTB: {
            // 6522 Port B read: output pins (DDR=1) return ORB, input pins (DDR=0) return pin state
            if (port_b_read_callback) {
                uint8_t port_b_output = port_b.output();
                port_b.set_input(port_b_read_callback(port_b_read_context, port_b_output));
            }
            BUS_SET_DATA(bus_state, port_b.read());
            // Reading ORB clears CB1 and CB2 interrupt flags (6522 datasheet)
            ifr &= ~(MOS6522_IFR_CB1 | MOS6522_IFR_CB2);
            if (!(ifr & ier & 0x7F))
                ifr &= ~MOS6522_IFR_IRQ;
            break;
        }
        case PORTA: {
            // 6522 Port A read: output pins (DDR=1) return ORA, input pins (DDR=0) return pin state
            if (port_a_read_callback) {
                uint8_t port_a_output = port_a.output();
                port_a.set_input(port_a_read_callback(port_a_read_context, port_a_output));
            }
            BUS_SET_DATA(bus_state, port_a.read());
            // Reading ORA clears CA1 and CA2 interrupt flags (6522 datasheet)
            ifr &= ~(MOS6522_IFR_CA1 | MOS6522_IFR_CA2);
            if (!(ifr & ier & 0x7F))
                ifr &= ~MOS6522_IFR_IRQ;
            break;
        }
        case DDRB:
            BUS_SET_DATA(bus_state, *port_b.ddr);
            break;
        case DDRA:
            BUS_SET_DATA(bus_state, *port_a.ddr);
            break;
        case T1CL:
            BUS_SET_DATA(bus_state, (uint8_t)(timer1_counter & 0xFF));
            // Reading T1CL clears Timer 1 interrupt flag (per 6522 datasheet)
            ifr &= ~MOS6522_IFR_T1;
            if (!(ifr & ier & 0x7F)) {
                ifr &= ~MOS6522_IFR_IRQ;
            }
            break;
        case T1CH:
            BUS_SET_DATA(bus_state, (uint8_t)(timer1_counter >> 8));
            break;
        case T1LL:
            BUS_SET_DATA(bus_state, (uint8_t)(timer1_latch & 0xFF));
            break;
        case T1LH:
            BUS_SET_DATA(bus_state, (uint8_t)(timer1_latch >> 8));
            break;
        case T2CL:
            BUS_SET_DATA(bus_state, (uint8_t)(timer2_counter & 0xFF));
            // Reading T2CL clears Timer 2 interrupt flag (per 6522 datasheet)
            ifr &= ~MOS6522_IFR_T2;
            if (!(ifr & ier & 0x7F)) {
                ifr &= ~MOS6522_IFR_IRQ;
            }
            break;
        case T2CH:
            BUS_SET_DATA(bus_state, (uint8_t)(timer2_counter >> 8));
            break;
        case SR:
            BUS_SET_DATA(bus_state, shift_register);
            break;
        case ACR:
            BUS_SET_DATA(bus_state, acr);
            break;
        case PCR:
            BUS_SET_DATA(bus_state, pcr);
            break;
        case IFR:
            // Reading IFR returns current flags - does NOT clear them
            // (Flags are cleared by reading T1CL/T2CL or writing to IFR)
            BUS_SET_DATA(bus_state, ifr);
            break;
        case IER:
            // Reading IER returns enable bits with bit 7 always set (per 6522 datasheet)
            BUS_SET_DATA(bus_state, ier | 0x80);
            break;
        case PORTA_NH: {
            // Port A read without handshake - same logic as PORTA
            if (port_a_read_callback) {
                uint8_t port_a_output = port_a.output();
                port_a.set_input(port_a_read_callback(port_a_read_context, port_a_output));
            }
            BUS_SET_DATA(bus_state, port_a.read());
            break;
        }
        default:
            // Unknown register - return last bus data
            break;
    }

    return bus_state;
}

bus_state_t mos6522_t::registers_write(bus_state_t bus_state) {

    uint8_t reg = BUS_GET_ADDR(bus_state) & 0x0F; // 16 registers
    uint8_t value = BUS_GET_DATA(bus_state);

    switch (reg) {
        case PORTB:
            (void)port_b.write_data(value);
            if (port_b_write_callback)
                port_b_write_callback(port_b_write_context, value);
            // Writing ORB clears CB1 and CB2 interrupt flags (6522 datasheet)
            ifr &= ~(MOS6522_IFR_CB1 | MOS6522_IFR_CB2);
            if (!(ifr & ier & 0x7F))
                ifr &= ~MOS6522_IFR_IRQ;
            break;
        case PORTA:
            (void)port_a.write_data(value);
            if (port_a_write_callback)
                port_a_write_callback(port_a_write_context, value);
            // Writing ORA clears CA1 and CA2 interrupt flags (6522 datasheet)
            ifr &= ~(MOS6522_IFR_CA1 | MOS6522_IFR_CA2);
            if (!(ifr & ier & 0x7F))
                ifr &= ~MOS6522_IFR_IRQ;
            break;
        case DDRB:
            (void)port_b.write_ddr(value);
            break;
        case DDRA:
            (void)port_a.write_ddr(value);
            break;
        case T1LL:
            // Write to T1 Low Latch only (does not affect counter or start timer)
            timer1_latch = (timer1_latch & 0xFF00) | value;
            break;
        case T1CH:
            // Write to T1 Counter High (register 0x05):
            // 1. Load latch high byte
            // 2. Transfer latch to counter
            // 3. START the timer (this is the key missing piece!)
            // 4. Clear T1 interrupt flag
            timer1_latch = (timer1_latch & 0x00FF) | (value << 8);
            timer1_counter = timer1_latch;
            timer1_running = true;
            ifr &= ~MOS6522_IFR_T1;  // Clear T1 interrupt flag
            // If IRQ master bit was only set due to T1, clear it
            if (!(ifr & ier & 0x7F)) {
                ifr &= ~MOS6522_IFR_IRQ;
            }
            break;
        case T1LH:
            // Write to T1 Latch High only (does not start timer)
            timer1_latch = (timer1_latch & 0x00FF) | (value << 8);
            // NOTE: Unlike T1CH, writing T1LH does NOT load counter or start timer
            // It only updates the latch for the next reload
            break;
        case T2CL: // 0x08 - T2 Low Latch (write) / Counter Low (read)
            // Write to T2 Low Latch only
            timer2_latch = (timer2_latch & 0xFF00) | value;
            break;
        case T2CH: // 0x09 - T2 Counter High (write starts timer)
            // Write to T2 Counter High:
            // 1. Load latch high byte (low byte was already loaded)
            // 2. Transfer latch to counter
            // 3. START the timer
            // 4. Clear T2 interrupt flag
            timer2_latch = (timer2_latch & 0x00FF) | (value << 8);
            timer2_counter = timer2_latch;
            timer2_running = true;
            ifr &= ~MOS6522_IFR_T2;  // Clear T2 interrupt flag
            // If IRQ master bit was only set due to T2, clear it
            if (!(ifr & ier & 0x7F)) {
                ifr &= ~MOS6522_IFR_IRQ;
            }
            break;
        case SR:
            shift_register = value;
            break;
        case ACR:
            acr = value;
            break;
        case PCR:
            pcr = value;
            break;
        case IFR:
            // Writing to IFR: bit 7 is set/clear control for lower 7 bits
            // Writing with bit 7=0: clear the specified bits in lower 7
            // (Bit 7 of IFR cannot be directly set/cleared - it's computed)
            ifr &= ~(value & 0x7F);
            // Recalculate master IRQ bit (bit 7)
            if (ifr & ier & 0x7F) {
                ifr |= MOS6522_IFR_IRQ;
            } else {
                ifr &= ~MOS6522_IFR_IRQ;
            }
            break;
        case IER:
            // IER bit 7 is set/clear control:
            // Bit 7=1: SET the specified lower 7 bits (enable interrupts)
            // Bit 7=0: CLEAR the specified lower 7 bits (disable interrupts)
            if (value & 0x80) {
                ier |= (value & 0x7F);   // Set specified bits
            } else {
                ier &= ~(value & 0x7F);  // Clear specified bits
            }
            break;
        case PORTA_NH:
            (void)port_a.write_data(value);
            break;
        default:
            // Unknown register - ignore write
            break;
    }

    return bus_state;
}

bus_state_t mos6522_t::tick(bus_state_t bus_state) {

    // Read timer modes from ACR (Auxiliary Control Register)
    // ACR bit 6: Timer 1 control - 0=one-shot, 1=continuous (free-running)
    // ACR bit 5: Timer 2 control - 0=timed interrupt, 1=count pulses on PB6
    bool t1_continuous = (acr & MOS6522_ACR_T1_CONT) != 0;
    bool t2_pulse_count_mode = (acr & MOS6522_ACR_T2_CONT) != 0;  // T2 in pulse counting mode, not used here

    // ── Phase 1: Service writes (input latched on clock edge) ──
    // Writes are applied before state advance so that e.g. a T1CH write
    // in the same cycle as a timer underflow reloads from the NEW latch.
    const bool cs = is_cs_selected(bus_state);
    const bool rw = BUS_GET_BIT(bus_state, BUS_RW_BIT);
    if (cs && !rw) {
        bus_state = on_bus_write(bus_state);
    }

    // ── Phase 1.5: CA1/CB1 edge detection ──
    // Compare current pin level against previous to detect active edges.
    // PCR bit 0: CA1 edge polarity (0=negative/falling, 1=positive/rising)
    // PCR bit 4: CB1 edge polarity (0=negative/falling, 1=positive/rising)
    if (ca1_pin_ != ca1_prev_) {
        bool positive_edge = (pcr & 0x01) != 0;
        bool rising = (!ca1_prev_ && ca1_pin_);
        if (rising == positive_edge)
            ifr |= MOS6522_IFR_CA1;
        ca1_prev_ = ca1_pin_;
    }
    if (cb1_pin_ != cb1_prev_) {
        bool positive_edge = (pcr & 0x10) != 0;
        bool rising = (!cb1_prev_ && cb1_pin_);
        if (rising == positive_edge)
            ifr |= MOS6522_IFR_CB1;
        cb1_prev_ = cb1_pin_;
    }

    // ── Phase 2: State advance (timers) ──

    // Timer 1 processing
    if (timer1_running) {
        // Decrement counter first
        uint16_t old_counter = timer1_counter;
        timer1_counter--;
        
        // Check for underflow: counter wrapped from 0x0000 to 0xFFFF
        // This happens when old_counter was 0
        if (old_counter == 0) {
            // Timer 1 underflow - set interrupt flag
            ifr |= MOS6522_IFR_T1;

            if (t1_continuous) {
                // Free-running mode (ACR bit 6 = 1): Reload from latch and keep running
                timer1_counter = timer1_latch;
            } else {
                // One-shot mode (ACR bit 6 = 0): Keep counting down (wraps to 0xFFFF)
                // Timer keeps running but only generates one interrupt per T1CH write
                // The timer doesn't stop - it just doesn't reload from latch
            }
        }
    }

    // Timer 2 processing (always one-shot mode in timed interrupt mode)
    if (timer2_running && !t2_pulse_count_mode) {
        // Decrement counter first
        uint16_t old_counter = timer2_counter;
        timer2_counter--;
        
        // Check for underflow: counter wrapped from 0x0000 to 0xFFFF
        if (old_counter == 0) {
            // Timer 2 underflow - set interrupt flag
            ifr |= MOS6522_IFR_T2;
            
            // Timer 2 is always one-shot: stop after underflow
            timer2_running = false;
        }
    }

    // ── Phase 3: Interrupt processing ──
    // The VIA continuously asserts IRQ as long as any enabled interrupt flag is set.
    // Check if any enabled interrupt is active (bits 0-6 of IFR AND IER).
    // Placed after state advance so newly-set flags (from underflow) and
    // recently-cleared flags (from phase-1 writes to IFR/IER) are visible.
    if (ifr & ier & 0x7F) {
        // Set the master IRQ bit in IFR
        ifr |= MOS6522_IFR_IRQ;
        
        // Assert interrupt line (active-low: clear the pin bit to assert).
        // This must happen EVERY tick, not just once, because the bus state is
        // reset to default at the start of each cycle.
        if (interrupt_bit != 0)
            BUS_CLR_BIT(bus_state, interrupt_bit);
    } else {
        // Clear the master IRQ bit if no enabled interrupts are active
        ifr &= ~MOS6522_IFR_IRQ;
    }

    // ── Phase 4: Service reads (combinatorial from new state) ──
    // Reads see post-advance state: updated counters, freshly-set IFR bits, etc.
    if (cs) {
        if (rw) {
            bus_state = on_bus_read(bus_state);
        }
        mark_cs_serviced(bus_state);
    }

#ifdef CERMU_HAS_GUI
    bus_snapshot_ = bus_state;
#endif
    return bus_state;
}

REGISTER_CHIP_TYPE("MOS6522", mos6522_t)
} // namespace chip::io
