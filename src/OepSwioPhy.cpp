// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Open Embedded Probe

#include "OepSwioPhy.h"

#if defined(ARDUINO_ARCH_ESP32)
#include <soc/soc_caps.h>
// Every ESP32 but the classic with the CPU's dedicated GPIO (ESP32-P4, -S3, the C series...): one branch, picked by
// what ESP-IDF declares the SoC has, never the chip's name.
#if !defined(CONFIG_IDF_TARGET_ESP32) && defined(SOC_DEDICATED_GPIO_SUPPORTED)
#define OEP_SWIO_DEDIC 1
#endif
#endif

#if defined(ARDUINO_ARCH_ESP32) && defined(CONFIG_IDF_TARGET_ESP32)
#include <driver/gpio.h>
#include <soc/gpio_struct.h>

namespace oep {
namespace {
constexpr int kCoefficient = 8;
// The pin as a mask in its bank's registers: GPIO0-31 (out / enable / in) or GPIO32-33 (out1 / enable1 / in1; 34-39 are
// inputs only). The hot paths read the mask once into a local and each frame is built for its bank at compile time
// (Bank0 / Bank1 below), so a register store is the same one instruction on either bank and the bit timing is the same.
int gPin = -1;
uint32_t gMask = 0;
bool gBank1 = false;
constexpr uint8_t kDmControl = 0x10, kDmCfgr = 0x7d, kDmShadowCfgr = 0x7e;
constexpr uint32_t kCfgr = 0x5aa50400;   // key + outen
portMUX_TYPE gMux = portMUX_INITIALIZER_UNLOCKED;
constexpr int kRisePolls = 1000;   // a read frame's polls of GPIO.in for the line to come back high, all bits together
// Before a frame: the wire taken (held until loop() comes round; waited for while a sampler window is exclusive), then
// the frame announced - the sampler stops reading GPIO.in until frameEnd(), right after its last GPIO access (before
// the gap after it) (OepWireGate.h). Interrupts go off a few instructions after the announcement is acknowledged and
// come back on only after frameEnd(): the sampler waits for the frame alone, not for an interrupt or a task (the Wi-Fi
// driver's, above loop()'s priority) that took this core in between - frameEnd() after portEXIT_CRITICAL let a pending
// interrupt run first, and the sampler waited it out too.
inline void IRAM_ATTR waitWire() {
  gWireGate.hold();
  gWireGate.frameBegin();
}

#define OEP_HOT inline __attribute__((always_inline))
OEP_HOT void waitCycles(int count) {
  asm volatile("1: addi %[n], %[n], -1\n   bbci %[n], 31, 1b\n" : [n] "+r"(count));
}
// A bank's registers. Everything below that touches the pin is inlined into the IRAM frame functions, once per bank.
struct Bank0 {
  static OEP_HOT void low(uint32_t m) { GPIO.out_w1tc = m; }
  static OEP_HOT void high(uint32_t m) { GPIO.out_w1ts = m; }
  static OEP_HOT void outputOn(uint32_t m) { GPIO.enable_w1ts = m; }
  static OEP_HOT void outputOff(uint32_t m) { GPIO.enable_w1tc = m; }
  static OEP_HOT uint32_t in() { return GPIO.in; }
};
struct Bank1 {
  static OEP_HOT void low(uint32_t m) { GPIO.out1_w1tc.val = m; }
  static OEP_HOT void high(uint32_t m) { GPIO.out1_w1ts.val = m; }
  static OEP_HOT void outputOn(uint32_t m) { GPIO.enable1_w1ts.val = m; }
  static OEP_HOT void outputOff(uint32_t m) { GPIO.enable1_w1tc.val = m; }
  static OEP_HOT uint32_t in() { return GPIO.in1.val; }
};
template <class B> OEP_HOT void sendOne(uint32_t m) { B::low(m); waitCycles(kCoefficient); B::high(m); waitCycles(kCoefficient); }
template <class B> OEP_HOT void sendZero(uint32_t m) { B::low(m); waitCycles(kCoefficient * 4); B::high(m); waitCycles(kCoefficient); }

// Read one bit: drive the low start, release, recharge the line high, sample. A slow
// rise (the target holding a zero) gets a second recharge; 2 = the line never came back.
// rise_polls: the frame's polls left for the line to come back high (kRisePolls a frame, not a bit: interrupts are off
// for the whole frame, and a line rising slowly at every bit kept them off 32 x 1000 polls).
template <class B> OEP_HOT int readBit(uint32_t m, int &rise_polls) {
  B::low(m);
  waitCycles(kCoefficient);
  B::outputOff(m);
  B::high(m);
  waitCycles(kCoefficient / 2);
  B::outputOn(m);
  B::outputOff(m);
  waitCycles(kCoefficient / 2);
  const int sampled = (B::in() & m) != 0;
  if (!sampled) {
    waitCycles(kCoefficient * 2);
    B::outputOn(m);
    B::outputOff(m);
  }
  do {   // one poll always (a frame's polls spent leave a bit whose line is already high to be read)
    if (B::in() & m) {
      B::outputOn(m);
      waitCycles(kCoefficient / 2);
      return sampled;
    }
  } while (--rise_polls > 0);
  return 2;   // the line never came back: left released to its pull-up, not driven high against it (§3.2)
}

// free_after: the wire does not answer (oep-if-debug §2, §3.2) - the line released to its pull-up once the frame is out.
template <class B> OEP_HOT void writeFrame(uint8_t address, uint32_t value, bool free_after) {
  waitWire();
  const uint32_t m = gMask;
  portENTER_CRITICAL(&gMux);
  B::high(m);
  B::outputOn(m);
  sendOne<B>(m);
  for (uint8_t mask = 0x40; mask; mask >>= 1) (address & mask) ? sendOne<B>(m) : sendZero<B>(m);
  sendOne<B>(m);
  for (uint32_t mask = 0x80000000u; mask; mask >>= 1) (value & mask) ? sendOne<B>(m) : sendZero<B>(m);
  if (free_after) B::outputOff(m);
  gWireGate.frameEnd();
  portEXIT_CRITICAL(&gMux);
  delayMicroseconds(8);   // a WCH-LinkE's frame gap: median 6.7 us
}
void IRAM_ATTR writeRaw(uint8_t address, uint32_t value, bool free_after = false) {
  if (gBank1) writeFrame<Bank1>(address, value, free_after);
  else writeFrame<Bank0>(address, value, free_after);
}

// A read frame: false when the line never came back (rest_free set); otherwise the 32 bits and rest_free by the outcome.
template <class B> OEP_HOT bool readFrame(uint8_t address, uint32_t &value, bool &rest_free) {
  waitWire();
  const uint32_t m = gMask;
  uint32_t result = 0;
  int rise_polls = kRisePolls;
  portENTER_CRITICAL(&gMux);
  B::high(m);
  B::outputOn(m);
  sendOne<B>(m);
  for (uint8_t mask = 0x40; mask; mask >>= 1) (address & mask) ? sendOne<B>(m) : sendZero<B>(m);
  sendZero<B>(m);
  for (int bit = 0; bit < 32; ++bit) {
    result <<= 1;
    const int decoded = readBit<B>(m, rise_polls);
    if (decoded == 2) {   // no answer: released to the pull-up until a read answers (oep-if-debug §2, §3.2)
      B::outputOff(m);
      gWireGate.frameEnd();
      portEXIT_CRITICAL(&gMux);
      rest_free = true;
      delayMicroseconds(8);
      return false;
    }
    result |= decoded;
  }
  const DmiPhy::Outcome outcome = DmiPhy::outcomeOf(address, true, result);
  if (outcome == DmiPhy::kAnswered) rest_free = false;
  else if (outcome == DmiPhy::kNoAnswer) rest_free = true;   // a DMSTATUS of all ones: the line, no module
  if (rest_free) B::outputOff(m);
  gWireGate.frameEnd();
  portEXIT_CRITICAL(&gMux);
  delayMicroseconds(8);
  value = result;
  return true;
}

void configureIo() {
  gpio_config_t config = {};
  config.pin_bit_mask = uint64_t{1} << gPin;
  config.mode = GPIO_MODE_INPUT_OUTPUT;
  config.pull_up_en = GPIO_PULLUP_ENABLE;
  config.pull_down_en = GPIO_PULLDOWN_DISABLE;
  config.intr_type = GPIO_INTR_DISABLE;
  gpio_config(&config);
  // The weakest drive (about 5 mA): the line's sharp edges at the default 20 mA coupled into the fixture lines next to
  // it - on the V003 jig a 1 MHz SPI target lost or shifted bits while the console was read over this wire (23 of 36
  // frames good; 72 of 72 at the weakest drive, the wire's own timing unchanged, 2026-10-02). OEP_SWIO_DRIVE_CAP
  // chooses another gpio_drive_cap_t.
#ifndef OEP_SWIO_DRIVE_CAP
#define OEP_SWIO_DRIVE_CAP GPIO_DRIVE_CAP_0
#endif
  gpio_set_drive_capability(static_cast<gpio_num_t>(gPin), OEP_SWIO_DRIVE_CAP);
  if (gBank1) { Bank1::high(gMask); Bank1::outputOn(gMask); }
  else { Bank0::high(gMask); Bank0::outputOn(gMask); }
}
}  // namespace

bool SwioPhy::begin(int swio) {
  if (swio < 0 || swio > 33) return false;   // GPIO0-33 (34-39 are inputs only)
  gPin = swio;
  gBank1 = swio >= 32;
  gMask = 1u << (swio & 31);
  pinMode(gPin, INPUT);   // free until a connection takes it (oep-core §8), the same as after a release; attach pulls it up
  ready_ = true;
  return true;
}

bool SwioPhy::usePins(int swdio, int swclk) {
  if (swdio == gPin && swclk < 0) return true;
  if (attached_ || swclk >= 0 || swdio < 0 || swdio > 33) return false;
  if (gPin >= 0) pinMode(gPin, INPUT);   // the old pin Hi-Z, without the pull-up it had
  return begin(swdio);
}

// IRAM: the coefficient-8 bit timing cannot afford flash-cache misses.
bool IRAM_ATTR SwioPhy::readRaw(uint8_t address, uint32_t &value) {
  return gBank1 ? readFrame<Bank1>(address, value, rest_free_) : readFrame<Bank0>(address, value, rest_free_);
}

bool SwioPhy::readWire(uint8_t address, uint32_t &value) {
  if (!ready_) return false;
  ++transactions_;
  return readRetried(address, value);
}

void SwioPhy::write(uint8_t address, uint32_t value) {
  if (!ready_) return;
  ++transactions_;
  writeRaw(address, value, rest_free_);
}

// The line up and driven: left to its pull-up for 2 ms first, no target if it then reads low (held low: no pull-up, or
// the target is wedged).
bool SwioPhy::lineUp() {
  pinMode(gPin, INPUT_PULLUP);
  delay(2);
  if (!digitalRead(gPin)) return false;
  configureIo();
  return true;
}

void SwioPhy::release() {
  attached_ = rest_free_ = false;
  if (gPin >= 0) pinMode(gPin, INPUT_PULLUP);
}

void SwioPhy::hold() {
  attached_ = rest_free_ = false;
  if (gPin >= 0) configureIo();   // driven high (configureIo ends that way)
}

// The free state (oep-core §8): Hi-Z, no pull. attach() puts the pull-up back before it looks at the line.
void SwioPhy::free() {
  attached_ = rest_free_ = false;
  if (gPin >= 0) pinMode(gPin, INPUT);
}

// The console's turn (DmiPhy::backgroundTurn): the wire taken unless a sampler window is exclusive; then refused - the
// console reads nothing this poll, and a trigger search is told a turn was wanted. Once the console has sent the target
// what it had, a search's turn may end (backgroundSent).
bool SwioPhy::backgroundTurn() { return gWireGate.tryHold(); }
void SwioPhy::backgroundDone() {}
void SwioPhy::backgroundSent() { gWireGate.endTurn(); }

}  // namespace oep
#undef OEP_HOT

#elif defined(OEP_SWIO_DEDIC)
#include <driver/dedic_gpio.h>
#ifndef OEP_SWIO_DRIVE_CAP
#define OEP_SWIO_DRIVE_CAP GPIO_DRIVE_CAP_0   // see the classic block: sharp edges couple into fixture lines
#endif
#include <driver/gpio.h>
#include <esp_cpu.h>
#include <esp_rom_gpio.h>
#include <hal/dedic_gpio_cpu_ll.h>
// ESP-IDF's GPIO matrix initializer leaves fields zero; silence its aggregate warning only in the SDK header.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include <hal/gpio_ll.h>
#pragma GCC diagnostic pop
#include <soc/gpio_sig_map.h>
#include <soc/gpio_struct.h>

// The ESP32s with the CPU's dedicated GPIO (the P4, the S3, ...): the classic's frames and read recharge, on one
// channel out and one channel in (on the P4 CSR accesses of a cycle, its output enable too; a GPIO register access
// takes about 260 ns there, 2026-10-02, as long as a whole short pulse; the S3 has no output enable in the CPU: the
// GPIO enable register) and timed in nanoseconds against the cycle counter, every edge at a deadline from the one
// before - so the bit timing does not depend on the clock. Any output-capable GPIO. The pin is in the dedicated GPIO
// bundle only while attached; release gives it back as a plain GPIO input with its pull-up.
namespace oep {
namespace {
// The classic's coefficient-8 timing (262.5 / 862.5 ns low, the high as long as a short low: the WCH-LinkE's 240 /
// 860 ns), and its read phases (half a short pulse to the recharge, half again to the sample; a zero's wait twice
// a short pulse).
constexpr uint32_t kShortLowNs = 262, kLongLowNs = 862, kHighNs = 262;
constexpr uint32_t kHalfNs = 131, kRechargeNs = 30, kZeroNs = 524;
// the line never came back: a read frame's whole wait for the line to rise, all bits together (the classic: 1000 polls
// of GPIO.in) - interrupts are off for the frame, and a line rising slowly at every bit kept them off 32 x 100 us
constexpr uint32_t kRiseTimeoutNs = 100000;
struct Times { uint32_t shortLow, longLow, high, half, recharge, zero, riseTimeout; };
Times gT = {};
int gPin = -1;
uint32_t gOut = 0, gIn = 0;   // the bundles' channel masks (CSR bits)
dedic_gpio_bundle_handle_t gOutBundle = nullptr, gInBundle = nullptr;
constexpr uint8_t kDmControl = 0x10, kDmCfgr = 0x7d, kDmShadowCfgr = 0x7e;
constexpr uint32_t kCfgr = 0x5aa50400;   // key + outen
portMUX_TYPE gMux = portMUX_INITIALIZER_UNLOCKED;

uint32_t cyclesFor(uint32_t ns, uint32_t mhz) { return (ns * mhz + 999) / 1000; }

inline uint32_t IRAM_ATTR now() { return esp_cpu_get_cycle_count(); }
inline void IRAM_ATTR until(uint32_t deadline) { while (static_cast<int32_t>(now() - deadline) < 0) {} }
inline void IRAM_ATTR low(uint32_t m) { dedic_gpio_cpu_ll_write_mask(m, 0); }
inline void IRAM_ATTR high(uint32_t m) { dedic_gpio_cpu_ll_write_mask(m, m); }
inline bool IRAM_ATTR sample(uint32_t in) { return (dedic_gpio_cpu_ll_read_in() & in) != 0; }
#if defined(CSR_GPIO_OEN_USER)
// RISC-V cores with the bundle's output enable as a CSR (the P4): the pad's enable follows the bundle's OEN bit.
constexpr bool kBundleOen = true;
inline void IRAM_ATTR outputOn(uint32_t m) { RV_CLEAR_CSR(CSR_GPIO_OEN_USER, m); }   // OEN: active low
inline void IRAM_ATTR outputOff(uint32_t m) { RV_SET_CSR(CSR_GPIO_OEN_USER, m); }
#else
// No output enable in the CPU (the S3's Xtensa instructions drive the level only): the pad's enable from the GPIO
// enable register, one write each way.
constexpr bool kBundleOen = false;
inline void IRAM_ATTR outputOn(uint32_t) { gpio_ll_output_enable(&GPIO, gPin); }
inline void IRAM_ATTR outputOff(uint32_t) { gpio_ll_output_disable(&GPIO, gPin); }
#endif

// `count` bits of `bits`, most significant first, from deadline t (the previous high's end): each a low (short for a
// 1, long for a 0) then a high. The next bit's length is worked out before the wait (deciding it after the wait
// shortened every low by about 80 ns, 2026-10-02). Each low is timed from the moment the line fell, and the high after
// it from the moment it rose: the CPU can stall for 0.3 - 0.6 us even with interrupts off (the P4 fetches this code
// from L2 memory that the logic capture's and USB's DMA share), and a stall before an edge timed against the previous
// edge shortened the low after it - a read's long rw bit came out 300 - 600 ns, a CH32V003 took the read of DMCONTROL
// for a write, the probe's short read pulses for 32 ones, and set ndmreset (bench, 30eda0ea068b: the target reset in
// test_spi_contract with a 10 MS/s stream and the spi-target running). A stall now lengthens the high before it.
// Returns the last high's end, not yet waited for.
inline uint32_t IRAM_ATTR sendBits(uint32_t m, const Times &tm, uint64_t bits, int count, uint32_t t) {
  for (uint64_t mask = uint64_t{1} << (count - 1); mask; mask >>= 1) {
    const uint32_t lowFor = (bits & mask) ? tm.shortLow : tm.longLow;
    until(t);
    low(m);
    const uint32_t fell = now();
    until(fell + lowFor);
    high(m);
    t = now() + tm.high;
  }
  return t;
}

// Read one bit: drive the low start, release, recharge the line high, sample. A slow
// rise (the target holding a zero) gets a second recharge; 2 = the line never came back.
// rise_left: the frame's cycles left for the line to come back high (tm.riseTimeout a frame).
inline int IRAM_ATTR readBit(uint32_t m, uint32_t in, const Times &tm, uint32_t &rise_left) {
  uint32_t t = now();
  low(m);
  until(t += tm.shortLow);
  outputOff(m);
  high(m);
  until(t += tm.half);
  outputOn(m);
  until(t += tm.recharge);
  outputOff(m);
  until(t += tm.half);
  const int sampled = sample(in);
  if (!sampled) {
    until(t += tm.zero);
    outputOn(m);
    until(t += tm.recharge);
    outputOff(m);
  }
  t = now();
  do {
    if (sample(in)) {
      outputOn(m);
      const uint32_t waited = now() - t;
      rise_left = waited < rise_left ? rise_left - waited : 0;
      until(now() + tm.half);
      return sampled;
    }
  } while (now() - t < rise_left);
  return 2;   // the line never came back: left released to its pull-up, not driven high against it (§3.2)
}

// free_after: the wire does not answer (oep-if-debug §2, §3.2) - the line released to its pull-up once the frame is out.
void IRAM_ATTR writeRaw(uint8_t address, uint32_t value, bool free_after = false) {
  const uint32_t m = gOut;
  const Times tm = gT;
  high(m);
  outputOn(m);
  // start 1, address, 1 (write), data
  const uint64_t bits = (uint64_t{1} << 40) | (uint64_t{address & 0x7fu} << 33) | (uint64_t{1} << 32) | value;
  portENTER_CRITICAL(&gMux);
  until(sendBits(m, tm, bits, 41, now()));
  if (free_after) outputOff(m);
  portEXIT_CRITICAL(&gMux);
  delayMicroseconds(8);   // a WCH-LinkE's frame gap: median 6.7 us
}

void dropBundles() {
  if (gOutBundle) dedic_gpio_del_bundle(gOutBundle);
  if (gInBundle) dedic_gpio_del_bundle(gInBundle);
  gOutBundle = gInBundle = nullptr;
  gOut = gIn = 0;
}

// The pin into a one-channel dedicated GPIO bundle (out, and in), its output enable taken from the bundle's OEN bit;
// left driven high. Made on the calling task's core, where every frame runs (loop()).
bool configureIo() {
  dropBundles();
  gpio_set_level(gpio_num_t(gPin), 1);
  gpio_config_t config = {};
  config.pin_bit_mask = uint64_t{1} << gPin;
  config.mode = GPIO_MODE_INPUT_OUTPUT;
  config.pull_up_en = GPIO_PULLUP_ENABLE;
  config.pull_down_en = GPIO_PULLDOWN_DISABLE;
  config.intr_type = GPIO_INTR_DISABLE;
  gpio_config(&config);
  gpio_set_drive_capability(gpio_num_t(gPin), OEP_SWIO_DRIVE_CAP);   // the weakest, as the classic and the RVSWD PHY's SWDIO
  const int pins[] = {gPin};
  dedic_gpio_bundle_config_t out = {};
  out.gpio_array = pins;
  out.array_size = 1;
  out.flags.out_en = 1;
  dedic_gpio_bundle_config_t in = {};
  in.gpio_array = pins;
  in.array_size = 1;
  in.flags.in_en = 1;
  if (dedic_gpio_new_bundle(&out, &gOutBundle) != ESP_OK || dedic_gpio_new_bundle(&in, &gInBundle) != ESP_OK ||
      dedic_gpio_get_out_mask(gOutBundle, &gOut) != ESP_OK || dedic_gpio_get_in_mask(gInBundle, &gIn) != ESP_OK) {
    dropBundles();
    return false;
  }
  high(gOut);
  outputOn(gOut);
  gpio_ll_set_output_enable_ctrl(&GPIO, gPin, kBundleOen, false);   // the pad's output enable: the bundle's OEN bit, or the enable register
  gpio_ll_input_enable(&GPIO, gPin);
  gpio_ll_pullup_en(&GPIO, gPin);
  return true;
}

// Out of the bundle: a plain GPIO input with the pull-up (the classic's release).
void unconfigureIo() {
  if (gPin < 0) return;
  const bool had = gOutBundle != nullptr;
  if (had) outputOff(gOut);
  dropBundles();
  if (had) {
    gpio_ll_set_output_enable_ctrl(&GPIO, gPin, false, false);
    esp_rom_gpio_connect_out_signal(gPin, SIG_GPIO_OUT_IDX, false, false);
  }
  pinMode(gPin, INPUT_PULLUP);
}
}  // namespace

bool SwioPhy::begin(int swio) {
  if (!GPIO_IS_VALID_OUTPUT_GPIO(swio)) return false;
  gPin = swio;
  const uint32_t mhz = getCpuFrequencyMhz();
  gT = {cyclesFor(kShortLowNs, mhz), cyclesFor(kLongLowNs, mhz), cyclesFor(kHighNs, mhz), cyclesFor(kHalfNs, mhz),
        cyclesFor(kRechargeNs, mhz), cyclesFor(kZeroNs, mhz), cyclesFor(kRiseTimeoutNs, mhz)};
  pinMode(gPin, INPUT);   // free until a connection takes it (oep-core §8), the same as after a release; attach pulls it up
  ready_ = true;
  return true;
}

bool SwioPhy::usePins(int swdio, int swclk) {
  if (swdio == gPin && swclk < 0) return true;
  if (attached_ || swclk >= 0 || !GPIO_IS_VALID_OUTPUT_GPIO(swdio)) return false;
  if (gPin >= 0) { unconfigureIo(); pinMode(gPin, INPUT); }   // the old pin Hi-Z, without the pull-up it had
  return begin(swdio);
}

bool IRAM_ATTR SwioPhy::readRaw(uint8_t address, uint32_t &value) {
  const uint32_t m = gOut, in = gIn;
  const Times tm = gT;
  high(m);
  outputOn(m);
  uint32_t result = 0;
  const uint64_t bits = (1u << 8) | ((address & 0x7fu) << 1);   // start 1, address, 0 (read)
  uint32_t rise_left = tm.riseTimeout;
  portENTER_CRITICAL(&gMux);
  until(sendBits(m, tm, bits, 9, now()));
  for (int bit = 0; bit < 32; ++bit) {
    result <<= 1;
    const int decoded = readBit(m, in, tm, rise_left);
    if (decoded == 2) {   // no answer: released to the pull-up until a read answers (oep-if-debug §2, §3.2)
      outputOff(m);
      portEXIT_CRITICAL(&gMux);
      rest_free_ = true;
      delayMicroseconds(8);
      return false;
    }
    result |= decoded;
  }
  const DmiPhy::Outcome outcome = DmiPhy::outcomeOf(address, true, result);
  if (outcome == DmiPhy::kAnswered) rest_free_ = false;
  else if (outcome == DmiPhy::kNoAnswer) rest_free_ = true;   // a DMSTATUS of all ones: the line, no module
  if (rest_free_) outputOff(m);
  portEXIT_CRITICAL(&gMux);
  delayMicroseconds(8);
  value = result;
  return true;
}

bool SwioPhy::readWire(uint8_t address, uint32_t &value) {
  if (!ready_ || !gOutBundle) return false;
  ++transactions_;
  return readRetried(address, value);
}

void SwioPhy::write(uint8_t address, uint32_t value) {
  if (!ready_ || !gOutBundle) return;
  ++transactions_;
  writeRaw(address, value, rest_free_);
}

// The line up and in the bundle: left to its pull-up for 2 ms first (out of any bundle), no target if it then reads
// low (held low: no pull-up, or the target is wedged).
bool SwioPhy::lineUp() {
  unconfigureIo();   // pinMode(INPUT_PULLUP), out of any bundle
  delay(2);
  if (!digitalRead(gPin)) return false;
  if (!configureIo()) { unconfigureIo(); return false; }
  return true;
}

void SwioPhy::release() {
  attached_ = rest_free_ = false;
  unconfigureIo();
}

void SwioPhy::hold() {
  attached_ = rest_free_ = false;
  if (gPin >= 0 && !configureIo()) unconfigureIo();   // driven high in the bundle (configureIo ends that way)
}

// The free state (oep-core §8): out of the bundle, Hi-Z, no pull. attach() puts the pull-up back before it looks.
void SwioPhy::free() {
  release();
  if (gPin >= 0) pinMode(gPin, INPUT);
}

// These ESP32s capture by DMA (no sampler, no window): the wire never pauses.
bool SwioPhy::backgroundTurn() { return true; }
void SwioPhy::backgroundDone() {}
void SwioPhy::backgroundSent() {}

}  // namespace oep

#elif defined(ARDUINO_ARCH_CH32RV)
#include "OepCh32BitBang.h"
#include "OepPlatform.h"

// A WCH CH32 as the probe (ArduinoCore-CH32RV): the ESP32-P4's frames and read recharge (not on the CH32X035: below),
// every edge at a deadline from the one before, against SysTick's count (HCLK; HCLK / 8 on a CH32V103) - the core
// zeroes it in its 1 ms interrupt, which waits while a frame has interrupts off, so within a frame it only climbs. The line's direction is its 4-bit
// CNF+MODE field: both words (driven, and an input with the pull-up) worked out once a frame, each switch one store.
// Any channel (platformPad: port x 24 + bit). Driven high between frames while attached, as the ESP32s'.
namespace oep {
namespace {
constexpr uint32_t kShortLowNs = 262, kLongLowNs = 862, kHighNs = 262;
constexpr uint32_t kHalfNs = 131, kRechargeNs = 30, kZeroNs = 524;
constexpr uint32_t kRiseTimeoutNs = 100000;   // a read frame's whole wait for the line to rise (the P4's)
// The CH32X035 (48 MHz) reads a bit without the first recharge: a push high anywhere in the answer (even two stores
// back to back) broke the CH32V003's answer (every bit read 1), so the line rises on the pull-ups alone and is sampled
// where a one has risen and a zero is still held - a window too narrow for a SysTick wait (a loop round, some 100 ns,
// of jitter: 512 pattern bits read right only from 710 to 790 ns), so the wait from the release to the sample is
// kSampleSpins rounds of a two-instruction loop from RAM, the same every time: a CH32V003 at a WeAct X035 board's PA0
// read every bit right from 2 to 8 rounds (1 read all zeros, 9 mis-read). The faster chips keep the ESP32-P4's recharge.
#if defined(ARDUINO_CH32X035)
constexpr bool kReadRecharge = false;
#else
constexpr bool kReadRecharge = true;
#endif
constexpr uint32_t kSampleSpins = 5;
struct Times { uint32_t shortLow, longLow, high, half, recharge, zero, riseTimeout; };
Times gT = {};
int gPin = -1;   // the channel
ch32::Pin gIo;
bool gDriven = false;   // configured: the line an output, high between frames
constexpr uint8_t kDmControl = 0x10, kDmCfgr = 0x7d, kDmShadowCfgr = 0x7e;
constexpr uint32_t kCfgr = 0x5aa50400;   // key + outen
constexpr uint32_t kOutMode = CH32RV_GPIO_CFG_OUT_PP_10M, kInMode = CH32RV_GPIO_CFG_IN_PULL;
constexpr uint32_t kTickHz = CH32RV_SYSTICK_V103 ? CH32RV_HCLK_HZ / 8u : CH32RV_HCLK_HZ;

uint32_t ticksFor(uint32_t ns) { return static_cast<uint32_t>((uint64_t{ns} * kTickHz + 999999999u) / 1000000000u); }
// What each step costs on top of its wait - the wait loop's last SysTick read and branch, the store, the work before the
// next edge - in SysTick counts (= core cycles, SysTick on HCLK), taken off the step: measured on the line (a CH32X035 at
// 48 MHz captured by an ESP32-P4 at 80 MS/s) so its lows and highs come out as the ESP32-P4's own do there (short low
// 312 ns, long low 912 ns, high 312 ns); the read's steps the plain loop cost
constexpr uint32_t kShortLate = 5, kLongLate = 9, kHighLate = 10, kHalfLate = 2, kStepLate = 6;
uint32_t stepTicks(uint32_t ns, uint32_t late) { const uint32_t t = ticksFor(ns); return t > late ? t - late : 1; }
#define OEP_SWIO_INLINE inline __attribute__((always_inline))
OEP_SWIO_INLINE uint32_t now() { return CH32RV_SYSTICK_CNT; }
OEP_SWIO_INLINE void until(uint32_t deadline) { while (static_cast<int32_t>(now() - deadline) < 0) {} }

// The pin for a frame, copied out of gIo into locals so a frame keeps it in registers (read back from gIo, every edge
// paid its loads - the X035's short low came out 440 - 500 ns, not 262): its set / clear / input registers and masks,
// and its configuration register with the pin's field driven / released (the other pins' fields as they are now).
struct Words {
  volatile uint32_t *reg, *set, *clr, *in;
  uint32_t out, inMode, setMask, clrMask, inMask;
  OEP_SWIO_INLINE void high() const { *set = setMask; }
  OEP_SWIO_INLINE void low() const { *clr = clrMask; }
  OEP_SWIO_INLINE int read() const { return (*in & inMask) != 0; }
  OEP_SWIO_INLINE void drive() const { *reg = out; }
  OEP_SWIO_INLINE void release() const { *reg = inMode; }
};
inline Words words() {
  const uint32_t rest = *gIo.cfg & ~(0xFu << gIo.cfg_shift);
  return {gIo.cfg, gIo.set, gIo.clr, gIo.in, rest | (kOutMode << gIo.cfg_shift), rest | (kInMode << gIo.cfg_shift),
          gIo.set_mask, gIo.clr_mask, gIo.in_mask};
}

// As the P4's: each low timed from the moment the line fell, the high after it from the moment it rose - a stall before
// an edge lengthens the high before it and never shortens a long low into a short one.
// `count` bits of `bits` (up to 32), the highest first
OEP_SWIO_INLINE uint32_t sendBits(const Words &w, const Times &tm, uint32_t bits, int count, uint32_t t) {
  for (bits <<= 32 - count; count; --count, bits <<= 1) {
    const uint32_t lowFor = (bits & 0x80000000u) ? tm.shortLow : tm.longLow;
    until(t);
    w.low();
    const uint32_t fell = now();
    until(fell + lowFor);
    w.high();
    t = now() + tm.high;
  }
  return t;
}

// One bit read, as the P4's: the low start, released (OUTDR 1: the pull-up), recharged high, sampled; a zero gets a
// second recharge; 2 = the line never came back (left released). `t` carries the bit's start from one bit to the next
// and every step is a deadline after it - a SysTick read costs several cycles here, so a one (the line already high:
// recharged and sampled so) goes on to the next bit without waiting for the rise; the X035's read bits took 1.39 us
// apart, the ESP32-P4's 0.85 (captured on the line)
OEP_SWIO_INLINE int readBit(const Words &w, const Times &tm, uint32_t &rise_left, uint32_t &t) {
  until(t);
  w.low();
  until(t += tm.shortLow);
  w.release();
  w.high();
  if constexpr (kReadRecharge) {
    until(t += tm.half);
    w.drive();
    until(t += tm.recharge);
    w.release();
    until(t += tm.half);
  } else {
    uint32_t n = kSampleSpins;
    __asm__ volatile("1: addi %0, %0, -1\n bnez %0, 1b" : "+r"(n));
    t = now();
  }
  if (w.read()) {
    w.drive();
    t += tm.high;
    return 1;
  }
  until(t += tm.zero);
  w.drive();
  until(t += tm.recharge);
  w.release();
  const uint32_t from = now();
  do {
    if (w.read()) {
      w.drive();
      const uint32_t waited = now() - from;
      rise_left = waited < rise_left ? rise_left - waited : 0;
      t = now() + tm.half;
      return 0;
    }
  } while (now() - from < rise_left);
  return 2;
}

// The timed frames from RAM (CH32RV_RAMFUNC), every wait and edge inlined, the times and the pin copied into locals
// that stay in registers (through a reference, each volatile store made the compiler load them again): from flash,
// through calls, the X035 at 48 MHz overran the 131 ns steps of a read bit, and with the reloads its highs between bits
// came out 575 - 725 ns, not 262 (captured on the line)
CH32RV_RAMFUNC void frameWrite(const Times &times, const Words &pin, uint32_t head, uint32_t value) {
  const Times tm = times;
  const Words w = pin;
  w.high();
  w.drive();
  until(sendBits(w, tm, value, 32, sendBits(w, tm, head, 9, now() + tm.high)));
}
// The read's 9 request bits and its 32 answer bits; false: the line never came back (left released)
CH32RV_RAMFUNC bool frameRead(const Times &times, const Words &pin, uint32_t head, uint32_t &value) {
  const Times tm = times;
  const Words w = pin;
  w.high();
  w.drive();
  uint32_t t = sendBits(w, tm, head, 9, now() + tm.high);
  uint32_t rise_left = tm.riseTimeout, result = 0;
  for (int bit = 0; bit < 32; ++bit) {
    const int decoded = readBit(w, tm, rise_left, t);
    if (decoded == 2) return false;
    result = (result << 1) | static_cast<uint32_t>(decoded);
  }
  value = result;
  return true;
}

void writeRaw(uint8_t address, uint32_t value, bool free_after = false) {
  const Times tm = gT;
  const uint32_t head = (1u << 8) | ((address & 0x7fu) << 1) | 1u;   // start 1, address, 1 (write); then the value
  noInterrupts();
  const Words w = words();
  frameWrite(tm, w, head, value);
  if (free_after) w.release();
  interrupts();
  delayMicroseconds(8);   // a WCH-LinkE's frame gap: median 6.7 us
}

void configureIo() {   // driven high
  gIo.high();
  gIo.config(kOutMode);
  gDriven = true;
}
void unconfigureIo() {   // an input with the pull-up
  if (gPin < 0) return;
  gIo.high();
  gIo.config(kInMode);
  gDriven = false;
}
}  // namespace

bool SwioPhy::begin(int swio) {
  if (swio < 0 || swio > 63 || !gIo.resolve(platformPad(swio))) return false;
  gPin = swio;
  gT = {stepTicks(kShortLowNs, kShortLate), stepTicks(kLongLowNs, kLongLate), stepTicks(kHighNs, kHighLate),
        stepTicks(kHalfNs, kHalfLate), stepTicks(kRechargeNs, kStepLate), stepTicks(kZeroNs, kStepLate),
        ticksFor(kRiseTimeoutNs)};
  gIo.config(CH32RV_GPIO_CFG_IN_FLOAT);   // free until a connection takes it (oep-core §8); attach pulls it up
  gDriven = false;
  ready_ = true;
  return true;
}

bool SwioPhy::usePins(int swdio, int swclk) {
  if (swdio == gPin && swclk < 0) return true;
  if (attached_ || swclk >= 0 || swdio < 0 || swdio > 63) return false;
  if (gPin >= 0) gIo.config(CH32RV_GPIO_CFG_IN_FLOAT);   // the old pin Hi-Z, without the pull-up it had
  return begin(swdio);
}

bool SwioPhy::readRaw(uint8_t address, uint32_t &value) {
  const Times tm = gT;
  uint32_t result = 0;
  const uint32_t bits = (1u << 8) | ((address & 0x7fu) << 1);   // start 1, address, 0 (read)
  noInterrupts();
  const Words w = words();
  if (!frameRead(tm, w, bits, result)) {   // no answer: released to the pull-up until a read answers (oep-if-debug §2, §3.2)
    w.release();
    interrupts();
    rest_free_ = true;
    delayMicroseconds(8);
    return false;
  }
  const DmiPhy::Outcome outcome = DmiPhy::outcomeOf(address, true, result);
  if (outcome == DmiPhy::kAnswered) rest_free_ = false;
  else if (outcome == DmiPhy::kNoAnswer) rest_free_ = true;   // a DMSTATUS of all ones: the line, no module
  if (rest_free_) w.release();
  interrupts();
  delayMicroseconds(8);
  value = result;
  return true;
}

bool SwioPhy::readWire(uint8_t address, uint32_t &value) {
  if (!ready_ || !gDriven) return false;
  ++transactions_;
  return readRetried(address, value);
}

void SwioPhy::write(uint8_t address, uint32_t value) {
  if (!ready_ || !gDriven) return;
  ++transactions_;
  writeRaw(address, value, rest_free_);
}

// The line left to its pull-up for 2 ms first: no target if it then reads low (no pull-up, or the target is wedged)
bool SwioPhy::lineUp() {
  unconfigureIo();
  delay(2);
  if (!gIo.read()) return false;
  configureIo();
  return true;
}

void SwioPhy::release() {
  attached_ = rest_free_ = false;
  unconfigureIo();
}

void SwioPhy::hold() {
  attached_ = rest_free_ = false;
  if (gPin >= 0) configureIo();
}

// The free state (oep-core §8): Hi-Z, no pull. attach() puts the pull-up back before it looks.
void SwioPhy::free() {
  release();
  if (gPin >= 0) gIo.config(CH32RV_GPIO_CFG_IN_FLOAT);
}

bool SwioPhy::backgroundTurn() { return true; }
void SwioPhy::backgroundDone() {}
void SwioPhy::backgroundSent() {}

}  // namespace oep

#elif defined(ARDUINO_ARCH_RP2040)
#include <hardware/gpio.h>
#include <hardware/structs/sio.h>
#include <hardware/structs/systick.h>
#include <hardware/sync.h>

// RP2040 / RP2350 as the probe (arduino-pico): the ESP32-P4's frames and read recharge on the SIO, every edge at a
// deadline from the one before, against SysTick's count (clk_sys, the 24-bit reload arduino-pico runs it with for
// rp2040.getCycleCount: a frame is far shorter than its wrap). The frames run from RAM (__not_in_flash_func): a flash
// cache miss would stretch a pulse. GPIO0-29.
namespace oep {
namespace {
constexpr uint32_t kShortLowNs = 262, kLongLowNs = 862, kHighNs = 262;
constexpr uint32_t kHalfNs = 131, kRechargeNs = 30, kZeroNs = 524;
constexpr uint32_t kRiseTimeoutNs = 100000;   // a read frame's whole wait for the line to rise (the P4's)
struct Times { uint32_t shortLow, longLow, high, half, recharge, zero, riseTimeout; };
Times gT = {};
int gPin = -1;
uint32_t gMask = 0;
bool gDriven = false;   // configured: the line an output, high between frames
constexpr uint8_t kDmControl = 0x10, kDmCfgr = 0x7d, kDmShadowCfgr = 0x7e;
constexpr uint32_t kCfgr = 0x5aa50400;   // key + outen

uint32_t ticksFor(uint32_t ns) { return static_cast<uint32_t>((uint64_t{ns} * rp2040.f_cpu() + 999999999u) / 1000000000u); }
// SysTick counts down: its distance from the reload, climbing, in 24 bits; a deadline is passed once the difference,
// as a signed 24-bit number, is not negative
__force_inline uint32_t now() { return (0u - systick_hw->cvr) & 0xffffffu; }
__force_inline bool before(uint32_t deadline) { return static_cast<int32_t>((now() - deadline) << 8) < 0; }
__force_inline void until(uint32_t deadline) { while (before(deadline)) {} }
__force_inline uint32_t since(uint32_t t) { return (now() - t) & 0xffffffu; }
__force_inline void low(uint32_t m) { sio_hw->gpio_clr = m; }
__force_inline void high(uint32_t m) { sio_hw->gpio_set = m; }
__force_inline void outputOn(uint32_t m) { sio_hw->gpio_oe_set = m; }
__force_inline void outputOff(uint32_t m) { sio_hw->gpio_oe_clr = m; }
__force_inline bool sample(uint32_t m) { return (sio_hw->gpio_in & m) != 0; }

// As the P4's: each low timed from the moment the line fell, the high after it from the moment it rose (an XIP cache
// miss or a bus stall before an edge lengthens the high before it, never shortens a long low into a short one).
__force_inline uint32_t sendBits(uint32_t m, const Times &tm, uint64_t bits, int count, uint32_t t) {
  for (uint64_t mask = uint64_t{1} << (count - 1); mask; mask >>= 1) {
    const uint32_t lowFor = (bits & mask) ? tm.shortLow : tm.longLow;
    until(t);
    low(m);
    const uint32_t fell = now();
    until((fell + lowFor) & 0xffffffu);
    high(m);
    t = (now() + tm.high) & 0xffffffu;
  }
  return t;
}

// One bit read, as the P4's (2 = the line never came back: left released)
__force_inline int readBit(uint32_t m, const Times &tm, uint32_t &rise_left) {
  uint32_t t = now();
  low(m);
  until(t = (t + tm.shortLow) & 0xffffffu);
  outputOff(m);
  high(m);
  until(t = (t + tm.half) & 0xffffffu);
  outputOn(m);
  until(t = (t + tm.recharge) & 0xffffffu);
  outputOff(m);
  until(t = (t + tm.half) & 0xffffffu);
  const int sampled = sample(m);
  if (!sampled) {
    until(t = (t + tm.zero) & 0xffffffu);
    outputOn(m);
    until(t = (t + tm.recharge) & 0xffffffu);
    outputOff(m);
  }
  t = now();
  do {
    if (sample(m)) {
      outputOn(m);
      const uint32_t waited = since(t);
      rise_left = waited < rise_left ? rise_left - waited : 0;
      until((now() + tm.half) & 0xffffffu);
      return sampled;
    }
  } while (since(t) < rise_left);
  return 2;
}

void __not_in_flash_func(writeRaw)(uint8_t address, uint32_t value, bool free_after = false) {
  const uint32_t m = gMask;
  const Times tm = gT;
  high(m);
  outputOn(m);
  const uint64_t bits = (uint64_t{1} << 40) | (uint64_t{address & 0x7fu} << 33) | (uint64_t{1} << 32) | value;
  const uint32_t saved = save_and_disable_interrupts();
  until(sendBits(m, tm, bits, 41, now()));
  if (free_after) outputOff(m);
  restore_interrupts(saved);
  delayMicroseconds(8);   // a WCH-LinkE's frame gap: median 6.7 us
}

void configureIo() {   // driven high, the pull-up kept (the line's while it is released)
  high(gMask);
  outputOn(gMask);
  gDriven = true;
}
void unconfigureIo() {   // an input with the pull-up
  if (gPin < 0) return;
  outputOff(gMask);
  gpio_pull_up(gPin);
  gDriven = false;
}
}  // namespace

bool SwioPhy::begin(int swio) {
  if (swio < 0 || swio > 29) return false;   // GPIO0-29
  gPin = swio;
  gMask = 1u << swio;
  gT = {ticksFor(kShortLowNs), ticksFor(kLongLowNs), ticksFor(kHighNs), ticksFor(kHalfNs),
        ticksFor(kRechargeNs), ticksFor(kZeroNs), ticksFor(kRiseTimeoutNs)};
  gpio_init(swio);   // the SIO's, an input
  gpio_disable_pulls(swio);   // free until a connection takes it (oep-core §8); attach pulls it up
  gpio_set_drive_strength(swio, GPIO_DRIVE_STRENGTH_2MA);   // the weakest, as the RVSWD / SWD bit-bang's
  high(gMask);
  gDriven = false;
  ready_ = true;
  return true;
}

bool SwioPhy::usePins(int swdio, int swclk) {
  if (swdio == gPin && swclk < 0) return true;
  if (attached_ || swclk >= 0 || swdio < 0 || swdio > 29) return false;
  if (gPin >= 0) { outputOff(gMask); gpio_disable_pulls(gPin); }   // the old pin Hi-Z, without the pull-up it had
  return begin(swdio);
}

bool __not_in_flash_func(SwioPhy::readRaw)(uint8_t address, uint32_t &value) {
  const uint32_t m = gMask;
  const Times tm = gT;
  high(m);
  outputOn(m);
  uint32_t result = 0;
  const uint64_t bits = (1u << 8) | ((address & 0x7fu) << 1);   // start 1, address, 0 (read)
  uint32_t rise_left = tm.riseTimeout;
  const uint32_t saved = save_and_disable_interrupts();
  until(sendBits(m, tm, bits, 9, now()));
  for (int bit = 0; bit < 32; ++bit) {
    result <<= 1;
    const int decoded = readBit(m, tm, rise_left);
    if (decoded == 2) {   // no answer: released to the pull-up until a read answers (oep-if-debug §2, §3.2)
      outputOff(m);
      restore_interrupts(saved);
      rest_free_ = true;
      delayMicroseconds(8);
      return false;
    }
    result |= decoded;
  }
  const DmiPhy::Outcome outcome = DmiPhy::outcomeOf(address, true, result);
  if (outcome == DmiPhy::kAnswered) rest_free_ = false;
  else if (outcome == DmiPhy::kNoAnswer) rest_free_ = true;   // a DMSTATUS of all ones: the line, no module
  if (rest_free_) outputOff(m);
  restore_interrupts(saved);
  delayMicroseconds(8);
  value = result;
  return true;
}

bool SwioPhy::readWire(uint8_t address, uint32_t &value) {
  if (!ready_ || !gDriven) return false;
  ++transactions_;
  return readRetried(address, value);
}

void SwioPhy::write(uint8_t address, uint32_t value) {
  if (!ready_ || !gDriven) return;
  ++transactions_;
  writeRaw(address, value, rest_free_);
}

// The line left to its pull-up for 2 ms first: no target if it then reads low (no pull-up, or the target is wedged)
bool SwioPhy::lineUp() {
  unconfigureIo();
  delay(2);
  if (!sample(gMask)) return false;
  configureIo();
  return true;
}

void SwioPhy::release() {
  attached_ = rest_free_ = false;
  unconfigureIo();
}

void SwioPhy::hold() {
  attached_ = rest_free_ = false;
  if (gPin >= 0) configureIo();
}

// The free state (oep-core §8): Hi-Z, no pull. attach() puts the pull-up back before it looks.
void SwioPhy::free() {
  release();
  if (gPin >= 0) gpio_disable_pulls(gPin);
}

bool SwioPhy::backgroundTurn() { return true; }
void SwioPhy::backgroundDone() {}
void SwioPhy::backgroundSent() {}

}  // namespace oep

#elif defined(OEP_HOST_FAKE_SWIO)
// Host tests (tests/host): whole frames against a simulated target (fake_swio_io.h). A read that the target leaves
// unanswered reads all ones (the line stays at its pull-up); one that never comes back high fails.
#include <fake_swio_io.h>

namespace oep {
namespace {
int gPin = -1;
constexpr uint8_t kDmControl = 0x10, kDmCfgr = 0x7d, kDmShadowCfgr = 0x7e;
constexpr uint32_t kCfgr = 0x5aa50400;
// as the classic's: the frames go through the sampler's gate (OepWireGate.h)
void waitWire() {
  gWireGate.hold();
  gWireGate.frameBegin();
}
void writeRaw(uint8_t address, uint32_t value, bool free_after = false) {
  waitWire();
  fakeSwioWrite(address, value, free_after);
  gWireGate.frameEnd();
}
}  // namespace

bool SwioPhy::backgroundTurn() { return gWireGate.tryHold(); }
void SwioPhy::backgroundDone() {}
void SwioPhy::backgroundSent() { gWireGate.endTurn(); }

bool SwioPhy::begin(int swio) {
  gPin = swio;
  ready_ = swio >= 0;
  return ready_;
}
bool SwioPhy::usePins(int swdio, int) { return begin(swdio); }
bool SwioPhy::readRaw(uint8_t address, uint32_t &value) {
  waitWire();
  uint32_t result = 0;
  const bool back = fakeSwioRead(address, result);
  gWireGate.frameEnd();
  if (!back) { rest_free_ = true; return false; }
  const DmiPhy::Outcome outcome = DmiPhy::outcomeOf(address, true, result);
  if (outcome == DmiPhy::kAnswered) rest_free_ = false;
  else if (outcome == DmiPhy::kNoAnswer) rest_free_ = true;
  value = result;
  return true;
}
bool SwioPhy::readWire(uint8_t address, uint32_t &value) {
  if (!ready_) return false;
  ++transactions_;
  return readRetried(address, value);
}
void SwioPhy::write(uint8_t address, uint32_t value) {
  if (!ready_) return;
  ++transactions_;
  writeRaw(address, value, rest_free_);
}
bool SwioPhy::lineUp() { return fakeSwioLineHigh(); }
void SwioPhy::release() { attached_ = rest_free_ = false; }
void SwioPhy::hold() { release(); }
void SwioPhy::free() { release(); }

}  // namespace oep

#endif

#if (defined(ARDUINO_ARCH_ESP32) && (defined(CONFIG_IDF_TARGET_ESP32) || defined(OEP_SWIO_DEDIC))) || \
    defined(ARDUINO_ARCH_CH32RV) || defined(ARDUINO_ARCH_RP2040) || defined(OEP_HOST_FAKE_SWIO)
// ---- shared by the classic ESP32, the dedicated-GPIO ESP32s, a CH32 and an RP2 -------------------------------------------------------------
namespace oep {
namespace {
constexpr uint8_t kSwDmStatus = 0x11, kSwAbstractAuto = 0x18, kSwProgBuf0 = 0x20;
// The wire has one speed, so nothing slower to fall back to (as the RVSWD's slowest period): the checks take a few
// retries. SWIO has no parity (oep-if-debug §3.2): only a read that never comes back high is seen as failed; a wrong
// bit shows up only in a comparison.
constexpr uint8_t kCheckRetries = 3;
constexpr int kCheckRounds = 2;   // x 8 patterns: about 2 ms of frames
}  // namespace

// A read that got nothing back - it failed, or DMSTATUS read all ones / all zeros (no module) - is retried with the
// link brought back in step first (resync): a target that reset itself through a system reset - a CH32V003 whose
// bootloader hands over to the application - drops its SWIO configuration and its debug module with it, and nothing
// answers until the configuration pair is written again (a fresh attach worked; the connection was lost: oep-if-debug
// §2 says a target reset does not close it). A retry starts only when it still ends within limits::kWireRetryMs (§2).
bool SwioPhy::readRetried(uint8_t address, uint32_t &value) {
  auto answered = [&](bool ok, uint32_t v) { return ok && DmiPhy::outcomeOf(address, true, v) != DmiPhy::kNoAnswer; };
  uint32_t t0 = micros();
  bool ok = readRaw(address, value);
  if (answered(ok, value)) return true;
  uint32_t cost = micros() - t0;
  for (int attempt = 1; attempt < 4 && retryFits(cost); ++attempt) {
    ++retries_;
    t0 = micros();
    resync();
    uint32_t v = 0;
    const bool got = readRaw(address, v);
    cost = micros() - t0;
    spentRetrying(cost);
    if (got) { value = v; ok = true; }
    if (answered(got, v)) return true;
  }
  return ok;   // DMSTATUS of no module: read, its value says so
}

// Back in step (oep-if-debug §3: the wake / configuration sequence of swio - the configuration pair twice - and
// dmactive when DMCONTROL reads it clear, §1 item 2): what a target that reset itself through a system reset
// dropped. Only while the wire does not answer (rest_free_: from a read with no answer until one answers) - a link in
// step pays nothing for Ch32Dm's relink after a change of hart state.
void SwioPhy::resync() {
  for (int i = 0; i < 2; ++i) {
    writeRaw(kDmShadowCfgr, kCfgr, rest_free_);
    writeRaw(kDmCfgr, kCfgr, rest_free_);
  }
  // dmactive only when DMCONTROL plainly reads it clear (a module reset with the target): a read that did not come
  // through is no reason for a write that would clear the haltreq a reset holds (Ch32Dm::resetHalt)
  uint32_t control = 0;
  if (readRaw(kDmControl, control) && control != 0xffffffffu && !(control & 1)) writeRaw(kDmControl, 1, rest_free_);
}

void SwioPhy::reinit() {
  if (attached_ && rest_free_) resync();
}

// The wake / configuration sequence and dmactive (oep-if-debug §1 items 1 and 2, §3): the configuration pair twice -
// Shadow first, before the DM answers - then dmactive only when DMCONTROL does not already read it set (that write
// clears haltreq: a target halted earlier would run again). The configuration read back says a module is there.
bool SwioPhy::configureModule() {
  writeRaw(kDmShadowCfgr, kCfgr, rest_free_); writeRaw(kDmCfgr, kCfgr, rest_free_);
  writeRaw(kDmShadowCfgr, kCfgr, rest_free_); writeRaw(kDmCfgr, kCfgr, rest_free_);
  uint32_t control = 0;
  if (!(readRaw(kDmControl, control) && control != 0xffffffffu && (control & 1))) {
    writeRaw(kDmControl, 1, rest_free_); writeRaw(kDmControl, 1, rest_free_);   // two writes, as the first bring-up that worked made them
  }
  uint32_t configuration = 0;
  const uint32_t started = micros();
  const bool ok = readRaw(kDmCfgr, configuration);
  dmi_ns_ = (micros() - started) * 1000u;
  return ok && (configuration & 0xffff0000u) == 0x5aa50000u;
}

// The write path at the wire's one speed (oep-if-debug §1, §3): only the scratch, PROGBUF0, and ABSTRACTAUTO = 0 that
// makes it free (not restored). PROGBUF0 is read first and written back after.
bool SwioPhy::writesLand() {
  static const uint32_t kPatterns[] = {0xa5a5a5a5u, 0x5a5a5a5au, 0xffffffffu, 0x00000001u,
                                       0x0f0f0f0fu, 0xf0f0f0f0u, 0x80000000u, 0x7fffffffu};
  uint8_t missed = 0;
  uint32_t saved = 0;
  while (!readRaw(kSwProgBuf0, saved)) {
    if (missed++ >= kCheckRetries) return false;
    ++search_retries_;
  }
  writeRaw(kSwAbstractAuto, 0, rest_free_);
  bool ok = true;
  for (int round = 0; round < kCheckRounds && ok; ++round) {
    for (uint32_t pattern : kPatterns) {
      for (;;) {
        writeRaw(kSwProgBuf0, pattern, rest_free_);
        uint32_t read_back = 0;
        if (readRaw(kSwProgBuf0, read_back) && read_back == pattern) break;
        if (missed++ >= kCheckRetries) { ok = false; break; }
        ++search_retries_;
      }
      if (!ok) break;
    }
  }
  for (int attempt = 0; attempt <= kCheckRetries; ++attempt) {   // the value back, read to confirm
    writeRaw(kSwProgBuf0, saved, rest_free_);
    uint32_t read_back = 0;
    if (readRaw(kSwProgBuf0, read_back) && read_back == saved) break;
  }
  return ok;
}

bool SwioPhy::attach() {
  if (!ready_) return false;
  if (attached_) return true;
  rest_free_ = false;
  if (!lineUp()) return false;
  if (!configureModule() || !writesLand()) { release(); return false; }
  attached_ = true;
  return true;
}

// A scan's look (oep-if-debug §1): the wake / configuration and dmactive, DMSTATUS read; no write check, released after.
bool SwioPhy::bringUp(uint32_t &dmstatus) {
  if (!ready_) return false;
  if (attached_) return read(kSwDmStatus, dmstatus);
  rest_free_ = false;
  if (!lineUp()) return false;
  const bool ok = configureModule() && readRaw(kSwDmStatus, dmstatus);
  release();
  return ok;
}

}  // namespace oep

#else

namespace oep {
bool SwioPhy::begin(int) { return false; }
bool SwioPhy::usePins(int, int) { return false; }
bool SwioPhy::readRaw(uint8_t, uint32_t &) { return false; }
bool SwioPhy::readWire(uint8_t, uint32_t &) { return false; }
void SwioPhy::write(uint8_t, uint32_t) {}
bool SwioPhy::attach() { return false; }
void SwioPhy::release() { attached_ = false; }
void SwioPhy::hold() { attached_ = false; }
void SwioPhy::reinit() {}
void SwioPhy::free() { attached_ = false; }
bool SwioPhy::bringUp(uint32_t &) { return false; }
bool SwioPhy::backgroundTurn() { return true; }
void SwioPhy::backgroundDone() {}
void SwioPhy::backgroundSent() {}
}  // namespace oep

#endif
