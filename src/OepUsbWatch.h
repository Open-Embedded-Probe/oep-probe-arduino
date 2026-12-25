// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Open Embedded Probe

// A probe whose own USB device stopped while loop() still comes round. The chip's watchdogs (OepBootGuard.h) see loop()
// and the interrupts as a whole, not one peripheral's: such a probe stays on the bus and answers nothing, until a replug.
//
// The sketch samples its controller from loop() and gives each sample to check(): what it answers is stuck, and the
// sketch resets the chip (BootGuard::crashed with a note of the registers). Three ways:
//   kIrq      an event the controller raised is not served by the interrupt
//   kTask     an event the interrupt passed on is not taken by the USB task
//   kAddress  the host keeps the bus running (start-of-frame) but the device, addressed before in this boot, gets no
//             address: endpoint 0 answers nothing though interrupt and task run
// Each has to be so in every sample over its time; one sample without it starts again. The time is counted in samples,
// not by the clock: loop() away for seconds (a long request) is one sample. An unplugged or suspended bus counts for
// nothing in kAddress, and neither does a host that never addressed the device: after the reset it does not repeat.
#pragma once

#include <stdint.h>

namespace oep {

class UsbWatch {
 public:
  static constexpr uint32_t kSampleMs = 100;       // the least time between two samples
  static constexpr uint32_t kStuckMs = 5000;       // kIrq, kTask: far over a flash sector's erase in the USB task (DFU)
  static constexpr uint32_t kNoAddressMs = 10000;  // kAddress: a host addresses a device within a second of its reset

  enum class Stall : uint8_t { kNone, kIrq, kTask, kAddress };
  struct Sample {
    bool irq;         // an event raised by the controller waits for the interrupt
    bool task;        // an event waits for the USB task
    bool addressed;   // the device has an address
    uint32_t frame;   // the controller's frame number: it moves while the host keeps the bus running
  };

  // Time for a sample (at most one per kSampleMs).
  bool due(uint32_t now) {
    if (now - last_ms_ < kSampleMs) return false;
    last_ms_ = now;
    return true;
  }

  Stall check(const Sample &s) {
    const bool running = s.frame != frame_;
    frame_ = s.frame;
    irq_ = s.irq ? irq_ + 1 : 0;
    task_ = s.task ? task_ + 1 : 0;
    if (s.addressed) {
      was_addressed_ = true;
      unaddressed_ = 0;
    } else if (was_addressed_ && running) {
      ++unaddressed_;
    }
    if (irq_ >= kStuckMs / kSampleMs) return Stall::kIrq;
    if (task_ >= kStuckMs / kSampleMs) return Stall::kTask;
    if (unaddressed_ >= kNoAddressMs / kSampleMs) return Stall::kAddress;
    return Stall::kNone;
  }

 private:
  uint32_t last_ms_ = 0, frame_ = 0, irq_ = 0, task_ = 0, unaddressed_ = 0;
  bool was_addressed_ = false;
};

}  // namespace oep
