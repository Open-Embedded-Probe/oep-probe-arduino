// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Open Embedded Probe

// oep.fixture.spi-target revision 1 (oep-spec oep-if-fixture §4), on an ESP32's hardware SPI target (the ESP-IDF
// spi_slave driver, SPI2_HOST, no DMA: 64-byte FIFO transactions).
//   configure(mode u8 0-3, bit_order u8: 0 MSB first, 1 LSB first)   arm(length u16, count u16, tx)
//   read_rx -> pending(u8) bits(u32) count(u16) data
//   status -> state mode bit_order armed queued (u8 each) transactions(u32) errors(u32) (no lock)
// Every request takes a TLV tail (oep-core §2.3). Roles: 1 SCK, 2 MOSI, 3 MISO, 4 CS.
// One CS-framed transaction is armed at a time with the MISO bytes to send;
// after the master raises CS the result (MOSI bytes, length in bits) is queued
// for read_rx. The driver's interrupt loads transactions (below); service() in loop() does the accounting.
// While nothing is armed a discard transaction (MISO 0, MOSI to a scratch buffer) waits in the driver, so a transfer
// the host did not arm is seen and counted in transactions and errors (fixture §4); arm takes it back (the driver's
// queue reset) and loads the armed one. A CS frame with no SCK edge (0 bits) is no transfer: it counts nothing and
// leaves the arm waiting (fixture §4).
// The next transaction is loaded by the driver's interrupt, in post_trans_cb, at the CS rising edge that ended the last
// one - never later from loop(): on the classic ESP32 without DMA a load is a sync reset of the slave and a rewrite of
// its buffer, so a load while CS is low restarts the frame from that bit (MISO from byte 0 again, MOSI kept from there).
#pragma once

#include <Arduino.h>

#include "OepPinTable.h"
#include "Oep.h"

// The ESP-IDF spi_slave driver; OEP_HOST_FAKE_SPI_SLAVE: a host test's fake of it (tests/host/shim)
#if defined(ARDUINO_ARCH_ESP32) || defined(OEP_HOST_FAKE_SPI_SLAVE)
#define OEP_SPI_SLAVE_DRIVER 1
#include <driver/spi_slave.h>
#include <esp_private/spi_slave_internal.h>   // spi_slave_queue_trans_isr, spi_slave_queue_reset
#include <esp_rom_gpio.h>                     // esp_rom_gpio_connect_in_signal: CS routed here, not by the driver
#include <freertos/FreeRTOS.h>
#include <hal/gpio_ll.h>
#include <soc/spi_periph.h>
#endif
#if defined(ARDUINO_ARCH_ESP32) && !defined(OEP_HOST_FAKE_SPI_SLAVE)
#include <soc/soc_caps.h>   // SOC_GPIO_SUPPORT_PIN_GLITCH_FILTER
#endif
// CS through the pad's glitch filter where the chip has one (the ESP32-P4: pulses under 2 cycles of 80 MHz, 25 ns,
// dropped): CS needs no speed, and a spike onto it inside a frame (a neighbouring line's edge) made the slave end the
// transfer there and count again - 6-2, an H417 master with CS next to MOSI: 3 frames in 25 had a CS high of one 80 MS/s
// sample, the slave took 50 or 22 bits of 56 and MISO slipped; with the filter 120 in 120 (2026-11-14). Not on MOSI,
// and on SCK only when configure asks for it (sck_filter, fixture §4): at the 24 MHz declared a half period is 21 ns.
// SCK's pad always has its input hysteresis while the target runs: a slow SCK edge with a spike on it (an H417's GPIO
// SoftSPI at its 10 MHz pin speed) crossed the threshold twice and the slave shifted MISO a bit early; hysteresis took
// 4 failing runs of 4 to 1 slip in 3 runs, with sck_filter none in 3 (h417qeu6-pico, 250 kHz / 1 MHz, modes 0-3).
#if defined(OEP_SPI_SLAVE_DRIVER) && defined(SOC_GPIO_SUPPORT_PIN_GLITCH_FILTER) && !defined(OEP_HOST_FAKE_SPI_SLAVE)
#define OEP_SPI_CS_FILTER 1
#include "OepPadFilter.h"
#endif
// The classic ESP32's slave drives MISO from spi_slave_initialize to spi_slave_free, CS high as well (bench,
// 2026-10-02: low while CS is high, configured, armed and between frames; the ESP32-P4's leaves it undriven). A target
// that drives the line while it is not selected fights any other device on it, so there the pad's output enable is taken
// from the slave and follows CS (a CS edge interrupt): on while CS is low, off while it is high. The fake spi_slave
// models the classic, so the host tests run with the gate.
// The gate only switches the pad's output enable; the pad's value stays the slave's MISO signal throughout, so once
// enabled after CS fell it carries what the slave shifts - nothing the gate holds of its own. Its handler runs on the
// core loop() is not on (kGateCore): the SWIO wire's frames run in loop() with that core's interrupts masked for up to
// about 45 us each, and a handler there waited them out. The delay from CS falling to MISO driven - the time of one level-3 GPIO
// interrupt on a core that is not masked - is declared as describe cs_setup_ns (kCsSetupNs): during it MISO is
// undriven. Not reachable in software below about 1 us on this chip: the level-5 vector is ESP-IDF's own (xt_highint5,
// the interrupt watchdog and the cache-lock fix) and the level-4 one the Bluetooth controller's dispatcher, whose C
// entry alone costs more than the 0.3 us asked for.
#if (defined(ARDUINO_ARCH_ESP32) && defined(CONFIG_IDF_TARGET_ESP32)) || defined(OEP_HOST_FAKE_SPI_SLAVE)
#define OEP_SPI_MISO_GATE 1
#include <driver/gpio.h>
#include <esp_ipc.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <hal/gpio_ll.h>
#endif

namespace oep {

class P4SpiTarget final : public Interface {
 public:
  static constexpr uint8_t kOwnerId = owners::kSpiTarget;
  static constexpr uint8_t kMisoDrive = 1;   // MISO's drive level (platformDriveLevels): one below the default
  enum Role : uint8_t { kRoleSck = 1, kRoleMosi = 2, kRoleMiso = 3, kRoleCs = 4 };
  static constexpr size_t kMaxFrame = 64;
  static constexpr size_t kQueueDepth = 4;

  enum : uint8_t {
    kOpConfigure = reg::fixture_spi_target::kOpConfigure, kOpArm = reg::fixture_spi_target::kOpArm,
    kOpReadRx = reg::fixture_spi_target::kOpReadRx, kOpStatus = reg::fixture_spi_target::kOpStatus,
  };

  P4SpiTarget(PinTable &pins, uint16_t instance = 0) : pins_(pins), instance_(instance) {}
  const char *name() const override { return reg::fixture_spi_target::kName; }
  uint16_t instance() const override { return instance_; }
  uint8_t revision() const override { return reg::fixture_spi_target::kRevision; }
  bool lockFree(uint8_t op) const override { return op == kOpStatus; }
  bool offers(uint8_t op) const override { return opIn(op, kOpConfigure, kOpStatus); }
  Result handle(uint8_t operation, const uint8_t *payload, size_t length, uint8_t *out, size_t capacity) override;
  size_t describe(uint8_t *out, size_t capacity) override;
  bool planRoles() const override { return true; }
  uint8_t planCheck(const RoleAssignment *roles, size_t count) override;
  uint8_t planRefusalCause() const override { return refusal_cause_; }
  void planRefusalDetail(uint16_t &channel) const override { channel = refusal_channel_; }
  uint8_t refusal_cause_ = reg::core::kUnavailableCauseWrongState;   // the last planCheck's unavailable (core §4.3)
  uint16_t refusal_channel_ = 0xffff;
  bool planApply(const RoleAssignment *roles, size_t count) override;
  void planRelease() override;
  void service();  // call from loop(): collects the finished transaction into the queue

  bool sckFilter() const { return sck_filter_; }   // configure's sck_filter (fixture §4)

 private:
  PinTable &pins_;
  uint16_t instance_;
  int sck_ = -1, mosi_ = -1, miso_ = -1, cs_ = -1;
  uint8_t mode_ = 0, bit_order_ = 0;
  bool sck_filter_ = false;   // configure's sck_filter (fixture §4): SCK through the pad's glitch filter while started
  bool started_ = false, armed_ = false;
  uint32_t transactions_ = 0;
  uint32_t errors_ = 0;
  // the one in-flight transaction (word aligned for the driver)
  [[maybe_unused]] alignas(4) uint8_t tx_buffer_[kMaxFrame];
  [[maybe_unused]] alignas(4) uint8_t rx_buffer_[kMaxFrame];
  [[maybe_unused]] size_t armed_length_ = 0;
  // the discard transaction while nothing is armed: MISO 0, MOSI dropped
  [[maybe_unused]] alignas(4) uint8_t idle_tx_[kMaxFrame] = {};
  [[maybe_unused]] alignas(4) uint8_t idle_rx_[kMaxFrame];
  // finished transactions, oldest first
  uint8_t queue_[kQueueDepth][kMaxFrame];
  uint8_t queue_length_[kQueueDepth] = {};
  uint32_t queue_bits_[kQueueDepth] = {};
  uint8_t queue_count_ = 0;
#if defined(OEP_SPI_SLAVE_DRIVER)
  spi_slave_transaction_t trans_ = {};
  spi_slave_transaction_t idle_trans_ = {};
#if defined(OEP_SPI_CS_FILTER)
  bool cs_filtered_ = false;
  bool sck_filtered_ = false;   // this target holds SCK's pad filter while started with sck_filter   // this target holds CS's pad filter while started (OEP_SPI_CS_FILTER, OepPadFilter)
#endif
  // What the interrupt saw since service() last looked (under lock_): the armed one ended (its bits), unarmed
  // transfers, and a load that failed (service() retries it).
  portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
  volatile bool isr_armed_done_ = false;
  volatile uint32_t isr_armed_bits_ = 0;
  volatile uint32_t isr_unarmed_ = 0;
  volatile bool isr_load_failed_ = false;
  static void onDone(spi_slave_transaction_t *done);   // post_trans_cb, in the driver's interrupt
  // post_setup_cb, in the driver's interrupt: the transaction it has just loaded (the slave takes the next frame with it)
  static void onSetup(spi_slave_transaction_t *loaded);
  const spi_slave_transaction_t *volatile loaded_ = nullptr;
  static constexpr uint32_t kLoadWaitUs = 2000;   // arm waits this long at most for the driver to load it
  bool begin();        // the driver alone
  void route();        // the pads to the slave (the driver is given none)
#endif
#if defined(OEP_SPI_MISO_GATE)
 public:
  // The core the CS handler runs on (not loop()'s, which the SWIO frames mask), and the declared delay (describe
  // cs_setup_ns) that covers both of the gate's moves: CS falling to MISO driven with the first bit, and CS rising to
  // MISO undriven (fixture §4: one value for both). Measured on the bench (classic ESP32, a CH32V003 master, the
  // console of an attached debug wire running, 2026-10): the first bit right from 2.0 us after CS fell at 1 MHz and
  // from 3.1 us at 3 MHz; MISO still driven up to 11.9 us after CS rose. 15 us is the longest of those with margin.
  // Not covered: a logic capture of the sampler running at the same time (it masks the same core, the one loop() is
  // not on, for its whole window, up to 250 ms).
#if defined(ARDUINO_RUNNING_CORE)
  static constexpr uint32_t kGateCore = ARDUINO_RUNNING_CORE ^ 1;
#else
  static constexpr uint32_t kGateCore = 0;
#endif
  static constexpr uint32_t kCsSetupNs = 15000;
  // SPI modes this target offers (bit n: mode n). Modes 1 and 3 sample on the second SCK edge: there the classic's
  // slave puts 0 on MISO from CS falling to the first SCK edge, whatever the first bit (bench, 2026-10) - neither
  // undriven nor the first bit (fixture §4), and the gate only switches the output enable. They are refused
  // unsupported (payload tag 0x00).
  static constexpr uint8_t kModes = 0x05;

 private:
  bool gated_ = false;
  static void onCs(void *self);   // a CS edge, in the GPIO interrupt: MISO's output enable = CS low
  static constexpr uint32_t kServiceStack = 4096;   // the install task's stack (bytes): esp_intr_alloc and a log
  static bool gateService();             // the GPIO ISR service on kGateCore, once per boot (an ordinary task)
  static void gateInstall(void *self);   // on kGateCore (esp_ipc): the handler, and MISO set from CS at once
  static void gateRemove(void *self);    // on kGateCore: the handler out, MISO undriven
  bool gate_ok_ = false;
  bool gateBegin();
  void gateEnd();
#else
 public:
  static constexpr uint8_t kModes = 0x0F;   // SPI modes this target offers (bit n: mode n): all four, no gate between

 private:
#endif
 public:
#if defined(OEP_SPI_CS_FILTER) || defined(OEP_HOST_FAKE_SPI_SLAVE)
  static constexpr bool kSckFilter = true;     // configure takes sck_filter (features bit1)
#else
  static constexpr bool kSckFilter = false;
#endif
  static constexpr uint32_t kSckFilterNs = 25;   // the pad filter's: pulses under 2 cycles of 80 MHz not seen (OepPadFilter)

 private:
  bool start();
  void stop();
  bool arm(const uint8_t *tx, size_t tx_length, size_t length);
};

}  // namespace oep
