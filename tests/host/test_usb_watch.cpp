// Host tests: UsbWatch (OepUsbWatch.h) - each stall found only when every sample over its time has it, a busy device
// and a long request never one, a bus unplugged, suspended or never addressed nothing for kAddress.
#include <stdio.h>

#include "OepUsbWatch.h"

using oep::UsbWatch;
using Stall = UsbWatch::Stall;

static int failures = 0, checks = 0;
#define CHECK(cond)                                                              \
  do {                                                                           \
    ++checks;                                                                    \
    if (!(cond)) { ++failures; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
  } while (0)

static constexpr uint32_t kStuck = UsbWatch::kStuckMs / UsbWatch::kSampleMs;
static constexpr uint32_t kNoAddress = UsbWatch::kNoAddressMs / UsbWatch::kSampleMs;

int main() {
  // at most one sample per kSampleMs, the clock's wrap too
  {
    UsbWatch w;
    CHECK(!w.due(UsbWatch::kSampleMs - 1) && w.due(UsbWatch::kSampleMs) && !w.due(UsbWatch::kSampleMs + 1));
    CHECK(w.due(0xffffffc0u) && !w.due(0x10u) && w.due(0x40u));
  }
  // kIrq / kTask: every sample over kStuckMs, one clear sample starts again
  for (int which = 0; which < 2; ++which) {
    const Stall want = which ? Stall::kTask : Stall::kIrq;
    UsbWatch w;
    uint32_t frame = 0;
    auto sample = [&](bool stuck) { return w.check({!which && stuck, which && stuck, true, frame += 800}); };
    for (uint32_t i = 0; i < kStuck - 1; ++i) CHECK(sample(true) == Stall::kNone);
    CHECK(sample(false) == Stall::kNone);
    for (uint32_t i = 0; i < kStuck - 1; ++i) CHECK(sample(true) == Stall::kNone);
    CHECK(sample(true) == want);
  }
  // both at once on alternate samples (a busy device seen at work): never
  {
    UsbWatch w;
    for (uint32_t i = 0; i < 100 * kStuck; ++i) CHECK(w.check({i % 2 == 0, i % 2 == 1, true, i}) == Stall::kNone);
  }
  // kAddress: addressed once, then the bus running without an address for kNoAddressMs in all
  {
    UsbWatch w;
    uint32_t frame = 0;
    for (uint32_t i = 0; i < 10 * kNoAddress; ++i) CHECK(w.check({false, false, false, ++frame}) == Stall::kNone);   // never addressed
    CHECK(w.check({false, false, true, ++frame}) == Stall::kNone);
    for (uint32_t i = 0; i < 10 * kNoAddress; ++i) CHECK(w.check({false, false, false, frame}) == Stall::kNone);     // unplugged: no frame
    for (uint32_t i = 0; i < kNoAddress - 1; ++i) CHECK(w.check({false, false, false, ++frame}) == Stall::kNone);
    CHECK(w.check({false, false, true, ++frame}) == Stall::kNone);                                                    // addressed after all
    for (uint32_t i = 0; i < kNoAddress - 1; ++i) {
      CHECK(w.check({false, false, false, ++frame}) == Stall::kNone);
      CHECK(w.check({false, false, false, frame}) == Stall::kNone);   // the host's retries: the bus stops between them
    }
    CHECK(w.check({false, false, false, ++frame}) == Stall::kAddress);
  }
  // suspended for long with its address: nothing
  {
    UsbWatch w;
    for (uint32_t i = 0; i < 10 * kNoAddress; ++i) CHECK(w.check({false, false, true, 7}) == Stall::kNone);
  }
  printf("usb_watch: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
