// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Open Embedded Probe

#include "OepSpiController.h"

#include <string.h>

#include <initializer_list>

#if defined(ARDUINO_ARCH_ESP32)
#include <esp_cpu.h>
// ESP-IDF's GPIO matrix initializer leaves fields zero; silence its aggregate warning only in the SDK header.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include <hal/gpio_ll.h>
#pragma GCC diagnostic pop
#include <soc/gpio_struct.h>
#include <soc/soc_caps.h>
// The CPU's dedicated GPIO (every ESP32 but the classic): a write or a read is an instruction. A GPIO register access
// takes some 300 ns on the ESP32-P4, and the read of MISO before its edge went into every bit (750 kHz came out at 600).
#if !defined(CONFIG_IDF_TARGET_ESP32) && defined(SOC_DEDICATED_GPIO_SUPPORTED)
#define OEP_SPI_DEDIC 1
#include <driver/dedic_gpio.h>
#include <driver/gpio.h>
#include <esp_rom_gpio.h>
#include <hal/dedic_gpio_cpu_ll.h>
#include <soc/gpio_sig_map.h>
#endif
#endif

namespace oep {

namespace {
// The clock the times are counted on: the CPU's cycles on an ESP32, micros() elsewhere; the host tests' a 160 MHz CPU
#if defined(OEP_HOST_FAKE_SPI_BUS)
constexpr uint32_t tickHz() { return 160000000u; }
#elif defined(ARDUINO_ARCH_ESP32)
uint32_t tickHz() { return getCpuFrequencyMhz() * 1000000u; }
inline uint32_t ticks() { return esp_cpu_get_cycle_count(); }
#if defined(OEP_SPI_DEDIC)
inline void line(int mask, bool high) { dedic_gpio_cpu_ll_write_mask(static_cast<uint32_t>(mask), high ? static_cast<uint32_t>(mask) : 0); }
inline bool level(int mask) { return (dedic_gpio_cpu_ll_read_in() & static_cast<uint32_t>(mask)) != 0; }
#else
inline void line(int pad, bool high) { gpio_ll_set_level(&GPIO, static_cast<uint32_t>(pad), high ? 1 : 0); }
inline bool level(int pad) { return gpio_ll_get_level(&GPIO, static_cast<uint32_t>(pad)) != 0; }
#endif
#else
constexpr uint32_t tickHz() { return 1000000u; }
inline uint32_t ticks() { return micros(); }
inline void line(int pad, bool high) { digitalWrite(pad, high ? HIGH : LOW); }
inline bool level(int pad) { return digitalRead(pad) != 0; }
#endif
// The timed part runs from internal RAM on an ESP32: a cache miss in the middle of a transfer (code in flash) stretched
// the first bits' halves to 2-5 us at 1 MHz (P4X, the bench)
#if defined(ARDUINO_ARCH_ESP32)
#define OEP_SPI_TIMED IRAM_ATTR
#else
#define OEP_SPI_TIMED
#endif
#define OEP_SPI_INLINE __attribute__((always_inline))
// A time asked as whole ticks at or above it, and those ticks as ns rounded down: what the line kept at least
uint32_t cyclesOf(uint32_t ns, uint32_t hz) { return static_cast<uint32_t>((static_cast<uint64_t>(ns) * hz + 999999999u) / 1000000000u); }
uint32_t nsOf(uint32_t cycles, uint32_t hz) { return static_cast<uint32_t>(static_cast<uint64_t>(cycles) * 1000000000u / hz); }
#if !defined(OEP_HOST_FAKE_SPI_BUS)
// A GPIO write that takes this long was interrupted (sckEdge)
#if defined(OEP_SPI_DEDIC)
constexpr uint32_t kLateNs = 100;
#else
constexpr uint32_t kLateNs = 1000;
#endif
// An edge no later than this after its time, nor than a quarter of a half SCK, counts as on it (sckEdge); under one tick
// of micros(): 0 there
constexpr uint32_t kSlackNs = 400;
#endif
#if defined(ARDUINO_ARCH_ESP32) && !defined(OEP_HOST_FAKE_SPI_BUS)
portMUX_TYPE gMux = portMUX_INITIALIZER_UNLOCKED;
#endif
constexpr size_t kItem = 14;   // gap_ns setup_ns hold_ns count: a transfer's fixed part, asked and answered
}  // namespace

uint8_t SpiController::planCheck(const RoleAssignment *roles, size_t count) {
  // roles 1 to 4 exactly once each, on four channels (fixture §6): another set is unsupported (oep-if-plan §2.4)
  if (count != 4) return kRejectUnsupported;
  int pin[5] = {-1, -1, -1, -1, -1};
  for (size_t i = 0; i < count; ++i) {
    if (roles[i].role < kRoleSck || roles[i].role > kRoleCs || pin[roles[i].role] >= 0) return kRejectUnsupported;
    pin[roles[i].role] = roles[i].channel;
  }
  for (int r = kRoleSck; r <= kRoleCs; ++r) {
    for (int q = r + 1; q <= kRoleCs; ++q) if (pin[r] == pin[q]) return kRejectUnsupported;
  }
  for (int r = kRoleSck; r <= kRoleCs; ++r) if (!pins_.allowed(pin[r])) return kRejectUnsupported;
  // the driven lines: not an input-only pin
  if (!pins_.canOutput(pin[kRoleSck]) || !pins_.canOutput(pin[kRoleMosi]) || !pins_.canOutput(pin[kRoleCs]))
    return kRejectUnsupported;
  refusal_cause_ = reg::core::kUnavailableCauseWrongState;
  refusal_channel_ = 0xffff;
  for (size_t i = 0; i < count; ++i) {
    const uint8_t idle = pins_.idle(roles[i].channel);
    if (idle == PinTable::kIdleOutputLow || idle == PinTable::kIdleOutputHigh) {
      refusal_cause_ = reg::core::kUnavailableCauseHeldBySettings;
      refusal_channel_ = roles[i].channel;
      return kRejectUnavailable;
    }
  }
  for (int r = kRoleSck; r <= kRoleCs; ++r) if (!pins_.freeFor(pin[r], kOwnerId)) return kRejectUnavailable;
  if (sck_ >= 0 && started_) return kRejectUnavailable;   // running (state 1): no change, cause 6 (fixture §6)
  return 0;
}

bool SpiController::planApply(const RoleAssignment *roles, size_t count) {
  int pin[5] = {-1, -1, -1, -1, -1};
  for (size_t i = 0; i < count; ++i) pin[roles[i].role] = roles[i].channel;
  for (int r = kRoleSck; r <= kRoleCs; ++r) {
    if (!pins_.claim(pin[r], kOwnerId)) { pins_.release(kOwnerId); return false; }
  }
  sck_ = pin[kRoleSck]; mosi_ = pin[kRoleMosi]; miso_ = pin[kRoleMiso]; cs_ = pin[kRoleCs];
  for (int r = kRoleSck; r <= kRoleCs; ++r) pins_.ownStrength(static_cast<uint16_t>(pin[r]));
  return true;
}

// Releasing or replacing the plan: back to the state right after describe (fixture §6).
void SpiController::planRelease() {
  stop();
  pins_.release(kOwnerId);
  sck_ = mosi_ = miso_ = cs_ = -1;
  mode_ = bit_order_ = 0;
  transfers_ = 0;
}

size_t SpiController::describe(uint8_t *out, size_t capacity) {
  static const uint8_t kDriven[] = {kRoleSck, kRoleMosi, kRoleCs}, kMiso[] = {kRoleMiso};
  namespace spi = reg::fixture_spi_controller;
  TlvWriter w(out, capacity);
  w.roleChannels(kDriven, sizeof kDriven, pins_.outputMask());
  w.roleChannels(kMiso, sizeof kMiso, pins_.allowedMask());   // MISO is only read
  w.u16(kTagMaxLength, kMaxLength);
  w.u32(kTagMaxClockHz, kMaxClockHz);
  w.u32(kTagMinClockHz, kMinClockHz);
  w.u32(kTagFeatures, spi::kFeaturesLsbFirst);
  w.u32(spi::kTlvDescribeTimeStepNs, (1000000000u + tickHz() - 1) / tickHz());   // one tick, rounded up
  w.u8(spi::kTlvDescribeModes, kModes);
  w.u32(spi::kTlvDescribeMaxDelayNs, kMaxDelayNs);
  return w.ok() ? w.length() : 0;
}

bool SpiController::start() {
#if defined(OEP_HOST_FAKE_SPI_BUS)
  if (fake_fail_start) { fake_fail_start = false; return false; }
  started_ = host_bus != nullptr;
  return started_;
#else
  if (!takeLines({platformPad(sck_), platformPad(mosi_), platformPad(cs_), platformPad(miso_)})) return false;
  started_ = true;
  return true;
#endif
}

// state 0: the channels in core §8's free state
void SpiController::stop() {
  if (started_) {
#if !defined(OEP_HOST_FAKE_SPI_BUS)
    giveLines({platformPad(sck_), platformPad(mosi_), platformPad(cs_), platformPad(miso_)});
    for (const int c : {cs_, sck_, mosi_, miso_}) platformGpio(c, kGpioInputFloating);
#endif
  }
  started_ = false;
}

#if defined(OEP_HOST_FAKE_SPI_BUS)

void SpiController::lineTransfer(bool first, uint32_t gap, uint32_t setup, uint32_t hold, const uint8_t *tx, uint8_t *rx,
                                 size_t count, bool) {
  host_bus->transfer(first, gap, setup, hold, tx, rx, count);
}

#else

// The pads (SCK, MOSI, CS, MISO) taken: CS high, SCK at CPOL, MOSI low before the outputs are on, MISO an input without a
// pull (fixture §6). Made on the calling task's core, where every transfer runs (loop()).
bool SpiController::takeLines(const int (&pads)[4]) {
  const bool levels[] = {(mode_ >> 1) != 0, false, true};
#if defined(OEP_SPI_DEDIC)
  auto preset = [&] { for (int i = 0; i < 3; ++i) gpio_set_level(static_cast<gpio_num_t>(pads[i]), levels[i]); };
#else
  auto preset = [&] { for (int i = 0; i < 3; ++i) line(pads[i], levels[i]); };
#endif
  preset();
  for (int i = 0; i < 3; ++i) pinMode(pads[i], OUTPUT);
  preset();
  pinMode(pads[3], INPUT);
#if defined(OEP_SPI_DEDIC)
  // Into the bundles with the pads held: a new bundle's channels have whatever level was left in them, and the pads would
  // follow it until ours are written (a pulse on CS).
  for (int i = 0; i < 3; ++i) gpio_hold_en(static_cast<gpio_num_t>(pads[i]));
  dedic_gpio_bundle_config_t out = {}, in = {};
  out.gpio_array = pads;
  out.array_size = 3;
  out.flags.out_en = 1;
  in.gpio_array = pads + 3;
  in.array_size = 1;
  in.flags.in_en = 1;
  dedic_gpio_bundle_handle_t made_out = nullptr, made_in = nullptr;
  uint32_t out_mask = 0, in_mask = 0;
  const bool made = dedic_gpio_new_bundle(&out, &made_out) == ESP_OK && dedic_gpio_new_bundle(&in, &made_in) == ESP_OK &&
                    dedic_gpio_get_out_mask(made_out, &out_mask) == ESP_OK && dedic_gpio_get_in_mask(made_in, &in_mask) == ESP_OK;
  out_bundle_ = made_out;
  in_bundle_ = made_in;
  if (made) {
    const int first = static_cast<int>(out_mask & (~out_mask + 1));   // the channels follow the pads' order
    sck_line_ = first; mosi_line_ = first << 1; cs_line_ = first << 2;
    miso_line_ = static_cast<int>(in_mask);
    line(sck_line_, levels[0]);
    line(mosi_line_, levels[1]);
    line(cs_line_, levels[2]);
    // the pads' output enable stays the GPIO enable register's (a bundle takes it over: OepRvswdPhy.cpp)
    for (int i = 0; i < 3; ++i) gpio_ll_set_output_enable_ctrl(&GPIO, static_cast<uint32_t>(pads[i]), false, false);
  } else {
    giveLines(pads);
  }
  for (int i = 0; i < 3; ++i) gpio_hold_dis(static_cast<gpio_num_t>(pads[i]));
  return made;
#else
  sck_line_ = pads[0]; mosi_line_ = pads[1]; cs_line_ = pads[2]; miso_line_ = pads[3];
  return true;
#endif
}

// The pads back to plain GPIOs, their outputs off (the caller gives them their free state)
void SpiController::giveLines(const int (&pads)[4]) {
#if defined(OEP_SPI_DEDIC)
  for (int i = 0; i < 3; ++i) gpio_ll_output_disable(&GPIO, static_cast<uint32_t>(pads[i]));
  if (out_bundle_) dedic_gpio_del_bundle(static_cast<dedic_gpio_bundle_handle_t>(out_bundle_));
  if (in_bundle_) dedic_gpio_del_bundle(static_cast<dedic_gpio_bundle_handle_t>(in_bundle_));
  out_bundle_ = in_bundle_ = nullptr;
  for (int i = 0; i < 3; ++i) esp_rom_gpio_connect_out_signal(static_cast<uint32_t>(pads[i]), SIG_GPIO_OUT_IDX, false, false);
#endif
  (void)pads;
  sck_line_ = mosi_line_ = miso_line_ = cs_line_ = -1;
}

// One CS-framed transfer. Mode = CPOL x 2 + CPHA (fixture §4): with CPHA 0 a bit is on MOSI before its leading edge
// (the first one right at CS), MISO read at the leading edge; with CPHA 1 a bit goes out at its leading edge and MISO is
// read at the trailing one. The last edge is a trailing one either way; hold counts from it.
// MISO is read right before the edge it is read at is issued: the bit has been there since the edge before, and a
// read after the write met a slave that puts its next bit out at that
// edge - a CH32V103 SPI slave at each byte's end, where the probe read every byte's last bit as the next one's first.
// CS's time is taken after its write returns, and hold counts from after the last edge's: setup, hold and gap only come out
// longer for it, which the answer allows.
//
// One function with nothing called, its state in locals: on the P4 the calls between a wait and its edge took 100 ns more
// or less in some builds than in others (the code's place in the caches).
void OEP_SPI_TIMED SpiController::lineTransfer(bool first, uint32_t gap, uint32_t setup, uint32_t hold, const uint8_t *tx, uint8_t *rx,
                                 size_t count, bool unbroken) {
  const bool cpol = mode_ >> 1, cpha = mode_ & 1, lsb = bit_order_;
  const int sck = sck_line_, mosi = mosi_line_, miso = miso_line_, cs = cs_line_;
  const uint32_t half = half_, late = late_, slack = slack_;
  const size_t bits = count * 8;
  uint32_t edge = edge_, due = 0;   // the last edge's time, and the time the last wait was for
  auto bitOf = [&](size_t k) OEP_SPI_INLINE { return ((tx[k / 8] >> (lsb ? k % 8 : 7 - k % 8)) & 1) != 0; };
  // Until `cycles` ticks after the last edge
  auto waitFor = [&](uint32_t cycles) OEP_SPI_INLINE {
    due = edge + cycles;
    while (static_cast<int32_t>(ticks() - due) < 0) {}
  };
  // An SCK edge, waitFor just done. Its time is the one it was due at when it went out within `slack` of it: what comes
  // between the wait and the write (MISO's read, a cache miss) then stays out of the next half, and SCK keeps its
  // frequency. An interrupt makes the edge late, and counting from the due time - or from a look before the write -
  // would make the half after it short (SCK held 0.7 us of a 5 us half after a 9.6 us one: 4-2, 100 kHz, a CH32X035 slave, 1
  // transfer in 3): then its time is the look before the write, or after it when the write itself took `late` or more. So
  // a half comes out short by `slack` at the most, and otherwise only longer - a master may stretch its clock.
  auto sckEdge = [&](bool high) OEP_SPI_INLINE {
    const uint32_t before = ticks();
    line(sck, high);
    const uint32_t after = ticks();
    edge = after - before >= late ? after : before - due > slack ? before : due;
  };
  if (!first) waitFor(gap);   // the CS rise that ended the transfer before
#if defined(ARDUINO_ARCH_ESP32)
  if (unbroken) portENTER_CRITICAL(&gMux);
#else
  (void)unbroken;
#endif
  line(cs, false);
  edge = ticks();
  if (!bits) {
    waitFor(setup + hold);
  } else {
    for (size_t k = 0; k < count; ++k) rx[k] = 0;   // not memset: it may sit in flash
    if (!cpha) line(mosi, bitOf(0));
    waitFor(setup);
    for (size_t k = 0; k < bits; ++k) {
      if (k) waitFor(half);
      bool in = cpha ? false : level(miso);   // at the leading edge: read as it is issued
      sckEdge(!cpol);   // the leading edge
      if (cpha) line(mosi, bitOf(k));
      waitFor(half);
      if (cpha) in = level(miso);             // at the trailing edge: read as it is issued
      sckEdge(cpol);   // the trailing edge
      if (in) rx[k / 8] |= static_cast<uint8_t>(1u << (lsb ? k % 8 : 7 - k % 8));
      if (!cpha && k + 1 < bits) line(mosi, bitOf(k + 1));
    }
    edge = ticks();
    waitFor(hold);
  }
  line(cs, true);
  edge_ = ticks();
#if defined(ARDUINO_ARCH_ESP32)
  if (unbroken) portEXIT_CRITICAL(&gMux);
#endif
}

#endif

// n(u8) n x (gap_ns setup_ns hold_ns count tx) [TLV] -> n x (gap_ns setup_ns hold_ns count rx) [TLV]
Result SpiController::transfer(const uint8_t *payload, size_t length, uint8_t *out, size_t capacity) {
  if (length < 1) return rejected(kRejectMalformed);
  const uint8_t n = payload[0];
  size_t at = 1, total = 0;
  uint64_t ns = 0;   // the whole request's line time: the times asked and the clock
  bool too_long = false;
  for (uint8_t t = 0; t < n; ++t) {
    if (at + kItem > length) return rejected(kRejectMalformed);
    const uint16_t count = getU16(payload + at + 12);
    for (int k = 0; k < 3; ++k) {
      const uint32_t v = getU32(payload + at + 4 * k);
      if (v > kMaxDelayNs) too_long = true;
      if (k || t) ns += v;
    }
    at += kItem + count;
    if (at > length) return rejected(kRejectMalformed);
    total += count;
  }
  Tail tail;
  const Result parsed = plainTail(tail, payload, length, at, out, capacity);
  if (refused(parsed)) return parsed;
  if (n == 0) return rejected(kRejectMalformed);
  if (too_long || total > kMaxLength) return unsupportedValue(out, capacity);
  if (!started_) return wrongState(out, capacity);
  ns += static_cast<uint64_t>(total) * 16 * nsOf(half_, tick_hz_);
  if (ns > static_cast<uint64_t>(kMaxOpMs) * 1000000u) return unsupportedValue(out, capacity);   // past max_op_ms
  if (capacity < 1 + kItem * n + total) return failed();
  out[0] = n;   // n(u8) n x (the times used, count, rx) [TLV]
  at = 1;
  size_t put = 1;
  for (uint8_t t = 0; t < n; ++t) {
    const uint32_t gap = t ? cyclesOf(getU32(payload + at), tick_hz_) : 0;
    const uint32_t setup = cyclesOf(getU32(payload + at + 4), tick_hz_), hold = cyclesOf(getU32(payload + at + 8), tick_hz_);
    const uint16_t count = getU16(payload + at + 12);
    // A short transfer goes out unbroken: this core's interrupts wait (some us each, in the middle of the bits, otherwise).
    // Not a long one: the USB and the ticks wait with them.
    const bool unbroken = static_cast<uint64_t>(setup) + hold + static_cast<uint64_t>(count) * 16 * half_ <= quiet_;
    lineTransfer(t == 0, gap, setup, hold, payload + at + kItem, out + put + kItem, count, unbroken);
    putU32(out + put, nsOf(gap, tick_hz_));
    putU32(out + put + 4, nsOf(setup, tick_hz_));
    putU32(out + put + 8, nsOf(hold, tick_hz_));
    putU16(out + put + 12, count);
    at += kItem + count;
    put += kItem + count;
    if (transfers_ != 0xffffffffu) ++transfers_;
  }
  return completed(put);
}

Result SpiController::handle(uint8_t operation, const uint8_t *payload, size_t length, uint8_t *out, size_t capacity) {
  Tail tail;
  switch (operation) {
    case kOpConfigure: {   // mode(u8) bit_order(u8) clock_hz(u32) [TLV] -> clock_hz(u32) [TLV]
      const Result parsed = plainTail(tail, payload, length, 6, out, capacity);
      if (refused(parsed)) return parsed;
      const uint32_t clock = getU32(payload + 2);
      if (payload[0] > 3 || payload[1] > 1 || clock == 0) return rejected(kRejectMalformed);
      if (!(kModes >> payload[0] & 1) || clock < kMinClockHz || clock > kMaxClockHz) return unsupportedValue(out, capacity);
      if (sck_ < 0) return wrongState(out, capacity);   // needs a plan (fixture §6: unavailable cause 6)
      if (capacity < 4) return failed();
      // already driving: the lines stay driven (CS high, MOSI low) and SCK goes straight to the new CPOL - letting them
      // float in between moved SCK twice and CS once while CS was high (a target counted them)
      const bool driving = started_;
      mode_ = payload[0]; bit_order_ = payload[1]; transfers_ = 0;
      const uint32_t cpu = tick_hz_ = tickHz();
      quiet_ = static_cast<uint32_t>(static_cast<uint64_t>(kUnbrokenNs) * cpu / 1000000000u);
      half_ = (cpu + 2 * clock - 1) / (2 * clock);   // the SCK used: the nearest at or below the one asked
#if !defined(OEP_HOST_FAKE_SPI_BUS)
      late_ = cyclesOf(kLateNs, cpu) < 2 ? 2 : cyclesOf(kLateNs, cpu);   // micros() elsewhere: 2, past one tick's step
      slack_ = static_cast<uint32_t>(static_cast<uint64_t>(kSlackNs) * cpu / 1000000000u);
      if (slack_ > half_ / 4) slack_ = half_ / 4;
#endif
      if (driving) {
#if !defined(OEP_HOST_FAKE_SPI_BUS)
        line(sck_line_, mode_ >> 1);
#endif
      } else if (!start()) {
        stop(); mode_ = bit_order_ = 0; return failed();
      }
      putU32(out, cpu / (2 * half_));
      return completed(4);
    }
    case kOpTransfer:
      return transfer(payload, length, out, capacity);
    case kOpStatus: {   // [TLV] -> state(u8) mode(u8) bit_order(u8) transfers(u32) [TLV]
      const Result parsed = plainTail(tail, payload, length, 0, out, capacity);
      if (refused(parsed)) return parsed;
      if (capacity < 7) return failed();
      out[0] = started_ ? reg::fixture_spi_controller::kStateRunning : reg::fixture_spi_controller::kStateUnconfigured;
      out[1] = mode_;
      out[2] = bit_order_;
      putU32(out + 3, transfers_);
      return completed(7);
    }
    default:
      return rejected(kRejectUnknownOperation);
  }
}

}  // namespace oep
