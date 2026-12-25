// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Open Embedded Probe

#include "OepEndpoint.h"
#include "OepHid.h"

#include <new>
#include "OepLog.h"
#include "OepPinTable.h"

#include <string.h>

namespace oep {
namespace {

// rejected locked: remaining ms (u32), then the holder's owner TLV when it gave one (core §4.3, §6.4)
Result lockedFor(uint32_t remaining_ms, const uint8_t *owner, size_t owner_length, uint8_t *out, size_t capacity) {
  if (capacity < 4) return rejected(kRejectLocked);
  putU32(out, remaining_ms);
  size_t n = 4;
  if (owner_length && capacity >= 4 + kTlvHeader + owner_length) {
    putTlvHeader(out + 4, reg::core::kTlvLockedPayloadOwner, static_cast<uint16_t>(owner_length));
    memcpy(out + 4 + kTlvHeader, owner, owner_length);
    n += kTlvHeader + owner_length;
  }
  return {kResolutionRejected, kRejectLocked, n};
}

}  // namespace

bool Endpoint::add(Interface &interface) {
  // a name outside core §13 rule 1 is refused: list would show what no host may rely on; so is an interface with no op
  // (its describe's ops would declare nothing, core §7.4). Two places stay for the endpoint's own.
  if (sealed_ || interface.next_ || &interface == last_added_ || !interfaceName(interface.name())) return false;
  // an op its ops tag will declare (offersOp): subscribe / unsubscribe only with notifications (core §10.3)
  bool any = interface.notifies();
  for (int op = 1; op < kReservedOps && !any; ++op)
    any = op != kOpSubscribe && op != kOpUnsubscribe && interface.offers(static_cast<uint8_t>(op));
  if (!any) return false;
  for (const Interface *it = first_; it; it = it->next_)   // (name, revision, instance) names one interface (core §7.2)
    if (it->instance() == interface.instance() && it->revision() == interface.revision() &&
        strcmp(it->name(), interface.name()) == 0)
      return false;
  (last_added_ ? last_added_->next_ : first_) = &interface;
  last_added_ = &interface;
  ++count_;
  interface.setFrameLimit(limits_.max_frame);
  return true;
}

// The first poll(): the list is fixed for the boot (core §7.2). The endpoint's own interfaces go after every one the
// sketch added, always in the same order - oep.probe.plan when an interface has plan roles (oep-if-plan), then
// oep.probe.restart when the sketch set a handler (oep-if-restart).
// The endpoint's tables, made once - at the first poll(), or before it when the saved settings are applied - for the
// interfaces added and the endpoint's own two: taken for good, after which add() is refused. No room: nothing is listed
// (only fn 0), and the probe logs why.
// The tables the constructor's Tables size, taken for good: the resend record (its answers in one pool) and the event
// queue. One that finds no room is left out: no resend record (a resend is result_lost), no events queued.
void Endpoint::makeTables() {
  if (tables_.resend_entries && tables_.resend_bytes) {
    dedup_ = static_cast<Dedup *>(takeForGood(tables_.resend_entries * sizeof(Dedup)));
    uint8_t *pool = static_cast<uint8_t *>(takeForGood(static_cast<size_t>(tables_.resend_entries) * tables_.resend_bytes));
    if (!dedup_ || !pool) dedup_ = nullptr;
    else for (size_t k = 0; k < tables_.resend_entries; ++k) dedup_[k].result = pool + k * tables_.resend_bytes;
  }
  if (tables_.events) events_ = static_cast<Event *>(takeForGood(tables_.events * sizeof(Event)));
}

bool Endpoint::seal() {
  if (sealed_) return interfaces_ != nullptr;
  sealed_ = true;
  const size_t n = count_ + 2;   // and the endpoint's own two
  fn_ = static_cast<FnState *>(takeForGood(n * sizeof(FnState)));
  interfaces_ = static_cast<Interface **>(takeForGood(n * sizeof(Interface *)));
  fn_list_ = static_cast<uint16_t *>(takeForGood(n * sizeof(uint16_t)));
  if (!fn_ || !interfaces_ || !fn_list_) {
    OEP_LOGF("endpoint: no room for the tables of %u interfaces: none listed", static_cast<unsigned>(count_));
    interfaces_ = nullptr;
    count_ = 0;
    return false;
  }
  size_t i = 0;
  for (Interface *it = first_; it; it = it->next_) interfaces_[i++] = it;
  return true;
}

void Endpoint::freeze() {
  if (polled_) return;
  const bool plan = anyPlanRoles();
  polled_ = true;
  if (seal()) {
    if (plan) interfaces_[count_++] = &plan_iface_;
    if (restart_) interfaces_[count_++] = &restart_iface_;
  }
  size_t smallest = limits_.max_frame;   // the routes' max_frame, each its own (core §7.1)
  for (size_t k = 0; k < transport_count_; ++k)
    if (tr(k).max_frame < smallest) smallest = tr(k).max_frame;
  for (size_t i = 0; i < count_; ++i) interfaces_[i]->setFrameLimits(smallest, limits_.max_frame);
}

void Endpoint::useHidInput(Stream &stream, HidIn &in) {
  for (size_t i = 0; i < transport_count_; ++i)
    if (tr(i).stream == &stream && tr(i).kind == kHid) tr(i).hid = &in;
}

bool Endpoint::addTransportOf(Stream &stream, uint8_t *rx_buffer, size_t rx_capacity, uint8_t kind, uint8_t usb_interface,
                              bool flush_after_burst) {
  if (listener_) return false;
  Transport *made = newTransport();
  if (!made) return false;
  Transport &t = *made;
  t.max_frame = serialKind(kind) && limits_.max_frame > tables_.serial_frame ? tables_.serial_frame : limits_.max_frame;
  if (serialKind(kind) && !decode_) {   // the serial ports' one decode buffer, with the first of them
    decode_ = static_cast<uint8_t *>(takeForGood(tables_.serial_frame + 2u));
    if (!decode_) return false;
  }
  t.stream = &stream;
  t.kind = kind;
  t.usb_interface = usb_interface;
  t.index = entries_++;
  t.owner = this;
  // a serial port decodes at most its max_frame and the CRC: a longer message does not decode, so it is raw and gets no
  // answer (transports §1), however much the shared decode buffer holds
  if (serialKind(kind)) t.serial.reset(rx_buffer, rx_capacity, decode_, t.max_frame + 2);
  else t.reader.reset(rx_buffer, rx_capacity, t.max_frame);
  t.reader.setTcp(kind == kTcp || kind == kHid);   // no restart on a pause inside a frame (transports §2; HID: §1's first)
  t.flush_after_burst = flush_after_burst;
  ++transport_count_;
  return true;
}

// The i-th transport (i < transport_count_), along the chain.
Endpoint::Transport &Endpoint::tr(size_t i) const {
  Transport *t = transport_first_;
  while (i-- && t->next) t = t->next;
  return *t;
}

// Room for one more transport, taken for good and chained. nullptr: no room.
Endpoint::Transport *Endpoint::newTransport() {
  void *p = takeForGood(sizeof(Transport));
  if (!p) return nullptr;
  Transport *t = new (p) Transport();
  (transport_last_ ? transport_last_->next : transport_first_) = t;
  return transport_last_ = t;
}

// A TCP slot at a poll: a new connection starts with a fresh reader (and none of the old one's pushes). false: no
// connection on it now. Reached through tcp_slot_ only (set by addTcpListener): a probe with no listener links none of
// it.
bool Endpoint::slotOfTcp(Transport &t) {
  const uint32_t id = t.conn->connection();
  if (id != t.seen) {
    t.seen = id;
    t.reader.consume();
    (void)t.reader.overlong();
  }
  return id != 0;
}

bool Endpoint::addTcpListener(Connection *const *slots, uint8_t *const *rx, size_t rx_capacity, size_t count) {
  if (!count || rx_capacity < limits_.max_frame) return false;
  tcp_slot_ = slotOfTcp;
  for (size_t k = 0; k < count; ++k) {
    Transport *made = newTransport();
    if (!made) return k > 0;   // no room for more slots: the ones made serve
    Transport &t = *made;
    ++transport_count_;
    t.stream = slots[k];
    t.conn = slots[k];
    t.seen = 0;
    t.kind = kTcp;
    t.usb_interface = 0xff;
    t.index = entries_;   // every slot: the listener's one entry
    t.owner = this;
    t.max_frame = limits_.max_frame;
    t.reader.reset(rx[k], rx_capacity, limits_.max_frame);
    t.reader.setTcp(true);
    t.flush_after_burst = true;   // a slot buffers a poll's frames and sends them together when flushed
  }
  ++entries_;
  listener_ = true;
  return true;
}

void Endpoint::send(size_t length) {
  Transport &t = tr(current_);
  t.wrote = true;
  if (serialKind(t.kind)) serial_->write(*t.stream, tx_, length);
  else writeFrame(*t.stream, tx_, length);
}


// A serial port's bytes this poll (transports §1, §4): COBS frames to handleMessage, raw bytes to the binds.
// The bytes pollSerial() reads at a time, on the stack: 512 on an ESP32, 256 elsewhere (small stacks: kPollChunk)
#if defined(ARDUINO_ARCH_ESP32)
static constexpr size_t kSerialChunk = 512;
#else
static constexpr size_t kSerialChunk = 256;
#endif

void Endpoint::pollSerial(Endpoint &e, size_t i) {
  Transport &t = e.tr(i);
  uint8_t chunk[kSerialChunk];
  for (int avail; (avail = t.stream->available()) > 0;) {
    size_t n = static_cast<size_t>(avail) < sizeof chunk ? static_cast<size_t>(avail) : sizeof chunk;
    n = t.stream->readBytes(chunk, n);
    if (!n) break;
    const uint8_t *p = chunk;
    while (n) {
      const bool message = t.serial.feed(p, n, rawSink, &t);
      // the sped-up port's good frame: port_speed_idle_ms runs from it again (oep-if-link §3)
      if (message && i == e.speed_port_ && e.speed_state_ != kSpeedBase) e.speed_good_ms_ = millis();
      if (message) e.handleMessage(t.serial.message(), t.serial.length());
      if (e.restarting_) return;   // what came after the restart is not served (oep-if-restart §2)
    }
  }
  t.serial.idle(rawSink, &t);
}

void Endpoint::afterSerial(Endpoint &e, bool pushed) {
  if (pushed) e.rawOut();
  e.speedPoll();
}

void Endpoint::answeredSerial(Endpoint &e) {
  e.speedApply();
  if (e.speed_fallback_ && e.current_ == e.speed_port_) e.speedRevert();   // phase 3: this frame's answer is out (link §3)
}

Result Endpoint::portSpeedOf(Endpoint &e, const uint8_t *payload, size_t length, uint8_t *out, size_t capacity) {
  return e.portSpeed(payload, length, out, capacity);
}
Result Endpoint::portStateOf(Endpoint &e, const uint8_t *payload, size_t length, uint8_t *out, size_t capacity) {
  return e.portState(payload, length, out, capacity);
}

// Without port_speed (no setPortSpeed: a USB CDC port, say) the serial part leaves its timers and ops out, so a sketch
// that never sets it links none of them (port_speed and port_state are not offered then: Link::offers)
void Endpoint::afterRaw(Endpoint &e, bool pushed) {
  if (pushed) e.rawOut();
}
void Endpoint::answeredPlain(Endpoint &) {}

void Endpoint::useSerialTransports() {
  static const SerialOps kOps = {pollSerial, writeCobsFrame, afterRaw, answeredPlain, nullptr, nullptr};
  if (!serial_) serial_ = &kOps;   // never in place of the port_speed part
}

void Endpoint::useSerialSpeed() {
  static const SerialOps kOps = {pollSerial, writeCobsFrame, afterSerial, answeredSerial, portSpeedOf, portStateOf};
  serial_ = &kOps;
}

// A serial port's raw bytes (transports §4): to the binds, unless a session holds the port (then dropped).
void Endpoint::rawSink(void *context, const uint8_t *data, size_t length) {
  Transport &t = *static_cast<Transport *>(context);
  Endpoint &e = *t.owner;
  if (e.raw_ && !e.held(t.index)) e.raw_->rawIn(t.index, data, length);
}

// The binds' bytes out on every serial port not held, into the room the port has now beyond what a frame needs (a
// result never waits behind raw bytes, and a port nobody reads holds its position instead of losing bytes).
void Endpoint::rawOut() {
  if (!raw_) return;
  raw_->poll(locked_);
  for (size_t i = 0; i < transport_count_; ++i) {
    Transport &t = tr(i);
    const int reserve = static_cast<int>(cobsFrameMax(t.max_frame));
    if (!serialKind(t.kind) || held(i)) continue;
    int room = t.stream->availableForWrite() - reserve;
    uint8_t chunk[64];
    while (room > 0) {
      const size_t n = raw_->rawOut(static_cast<uint8_t>(i), chunk, static_cast<size_t>(room) < sizeof chunk ? room : sizeof chunk);
      if (!n) break;
      const size_t sent = t.stream->write(chunk, n);
      raw_->rawSent(static_cast<uint8_t>(i), sent);
      t.wrote = true;
      if (sent < n) break;   // the port is full: the rest waits (its position holds)
      room -= static_cast<int>(n);
    }
  }
}

// The session ended (end, lapse, force): the ports it held take up the raw transfer again (from its last host reset).
void Endpoint::sessionEnded() {
  if (speed_state_ != kSpeedBase) speed_pending_ = kSpeedRevert;   // oep-if-link §3: after the answer that ended it, if any
  if (raw_) raw_->sessionOver(held_);
  held_ = 0;
}

size_t Endpoint::appendOwner(uint8_t *out, size_t room, uint8_t tag) const {
  if (!owner_length_ || room < kTlvHeader + owner_length_) return 0;
  putTlvHeader(out, tag, owner_length_);
  memcpy(out + kTlvHeader, owner_, owner_length_);
  return kTlvHeader + owner_length_;
}

// Pushes go at a lower priority than results: poll() answers what has arrived first, and a push is only written
// into the room the transport has free right now, so it never blocks and a result is never queued behind more than
// what already sits in the transport's own buffer. One push frame per subscribed fn per poll.
bool Endpoint::queueEvent(uint16_t fn, uint8_t kind, const uint8_t *payload, size_t length) {
  if (length > sizeof(Event::payload)) return false;
  if (!events_) return false;
  if (event_head_ - event_tail_ >= tables_.events) ++event_tail_;   // full: the oldest goes (its seq never appears)
  Event &e = events_[event_head_ % tables_.events];
  e.fn = fn;
  e.seq = takeSeq(fn);   // numbered when queued: one dropped from the queue leaves a gap
  e.kind = kind;
  e.length = static_cast<uint8_t>(length);
  memcpy(e.payload, payload, length);
  ++event_head_;
  return true;
}

bool Endpoint::event(Interface &from, uint8_t kind, const uint8_t *payload, size_t length) {
  if (!interfaces_) return false;   // no tables yet: no fn, so no subscription
  for (size_t i = 0; i < count_; ++i)
    if (interfaces_[i] == &from) return fn_[i].subscribed && queueEvent(static_cast<uint16_t>(i + 1), kind, payload, length);
  return false;
}

void Endpoint::eventsLost(Interface &from, uint16_t count) {
  if (!interfaces_) return;
  for (size_t i = 0; i < count_; ++i)
    if (interfaces_[i] == &from && fn_[i].subscribed) __atomic_fetch_add(&fn_[i].push_seq, count, __ATOMIC_RELAXED);
}

bool Endpoint::directPush(const Interface &from, uint16_t &fn, uint16_t &min_bytes, uint32_t &max_delay_ms) const {
  if (!interfaces_) return false;   // no tables yet: no fn, so no subscription
  for (size_t i = 0; i < count_; ++i) {
    if (interfaces_[i] != &from) continue;
    if (!fn_[i].subscribed || !locked_) return false;
    fn = static_cast<uint16_t>(i + 1);
    min_bytes = fn_[i].min_bytes;
    max_delay_ms = fn_[i].max_delay_ms;
    return true;
  }
  return false;
}

// Events go before data and are never batched (core §10.3): out as soon as the answers ahead of them have gone. false: no
// room right now.
bool Endpoint::sendEvents() {
  while (event_tail_ != event_head_) {
    const Event &e = events_[event_tail_ % tables_.events];
    const Transport &t = tr(current_);
    const int need = static_cast<int>(serialKind(t.kind) ? cobsFrameMax(kEventHeader + e.length) : kEventHeader + e.length + 2);
    if (t.stream->availableForWrite() < need) return false;
    tx_[0] = kRoleEvent;
    putU16(tx_ + 1, e.fn);
    putU16(tx_ + 3, e.seq);
    tx_[5] = e.kind;
    memcpy(tx_ + kEventHeader, e.payload, e.length);
    ++event_tail_;
    send(kEventHeader + e.length);
  }
  return true;
}

void Endpoint::push() {
  lapse();
  if (!locked_ || pushGone()) return;   // the subscriber's TCP connection closed: its notifications go nowhere
  if (!sendEvents()) return;
  size_t room = tx_capacity_ - kPushHeader;
  const size_t frame = tr(current_).max_frame;   // the subscriber's route (core §7.1)
  if (room > frame - kPushHeader) room = frame - kPushHeader;
  for (size_t i = 0; i < count_; ++i) {
    if (!fn_[i].subscribed) continue;
    // batching, of the data only (core §10.3): wait for min_bytes, or max_delay_ms after the first byte became pending;
    // once either holds, what is pending then goes out frame after frame, min_bytes not applied again to the rest
    if ((fn_[i].min_bytes || fn_[i].max_delay_ms) && !fn_[i].draining) {
      const size_t ready = interfaces_[i]->pending();
      if (ready == 0) { fn_[i].waiting = false; continue; }
      if (!fn_[i].waiting) { fn_[i].waiting = true; fn_[i].waiting_since = millis(); }
      // 0 = that condition is not used (core §10.3): send on min_bytes ready, or max_delay_ms after the first byte
      const bool enough = fn_[i].min_bytes && ready >= fn_[i].min_bytes;
      const bool due = fn_[i].max_delay_ms && static_cast<uint32_t>(millis() - fn_[i].waiting_since) >= fn_[i].max_delay_ms;
      if (!enough && !due) continue;
      fn_[i].draining = ready;
    }
    Transport &t = tr(current_);
    const int writable = t.stream->availableForWrite();
    // Keep at most push_queue_ bytes waiting in the transport: a result queues behind no more than that. The
    // transport's capacity is taken as the most room ever seen free (idle).
    if (writable > t.tx_room_max) t.tx_room_max = writable;
    const int queued = t.tx_room_max - writable;
    if (push_queue_ && queued >= static_cast<int>(push_queue_)) return;
    // length prefix (2) or COBS/CRC overhead (about 1 per 254 + 2 CRC + delimiter) on top of the header
    const size_t overhead = kPushHeader + (serialKind(t.kind) ? 9 : 2);
    if (writable <= static_cast<int>(overhead) + 16) return;
    size_t free_room = static_cast<size_t>(writable) - overhead;
    if (serialKind(t.kind)) free_room -= free_room / 254;
    size_t cap = room < free_room ? room : free_room;
    if (push_queue_ && cap + overhead + queued > push_queue_) {
      const int left = static_cast<int>(push_queue_) - queued - static_cast<int>(overhead);
      if (left < 16) return;
      cap = static_cast<size_t>(left);
    }
    const size_t n = interfaces_[i]->pull(tx_ + kPushHeader, cap);   // the payload is the interface's
    if (n == 0) {
      if (fn_[i].draining && interfaces_[i]->pending() == 0) { fn_[i].draining = 0; fn_[i].waiting = false; }   // gone meanwhile
      continue;
    }
    tx_[0] = kRolePush;
    putU16(tx_ + 1, static_cast<uint16_t>(i + 1));
    putU16(tx_ + 3, fn_[i].push_seq++);
    send(kPushHeader + n);
    // the batch ends once what was pending when it was due has gone (resetting it after every frame sent one frame a
    // max_delay_ms and dropped the rest: 1000 bytes every 20 ms of a 10 MB/s stream, 2026-10-20 P4X)
    fn_[i].draining = fn_[i].draining > n ? fn_[i].draining - n : 0;
    if (!fn_[i].draining) fn_[i].waiting = false;
  }
}

// subscribe (0x30): min_bytes(u16) max_delay_ms(u32) [TLV]; unsubscribe (0x32): [TLV] - ops of the fn that sends the
// notifications itself, the request's header names it (core §10.3); in the ops of an interface that notifies() only
// (handleMessage refused any other unknown_operation, and checked the lock holder's session). seq starts again at 0 with
// every subscribe, which replaces the fn's subscription whole; an unsubscribe of a fn not subscribed does nothing.
Result Endpoint::subscription(uint16_t fn, uint8_t op, const uint8_t *payload, size_t length, uint8_t *out,
                              size_t capacity) {
  const bool sub = op == kOpSubscribe;
  Tail tail;
  const Result parsed = plainTail(tail, payload, length, sub ? 6 : 0, out, capacity);
  if (refused(parsed)) return parsed;
  const size_t i = fn - 1;
  if (!sub) {
    if (fn_[i].subscribed) interfaces_[i]->subscribe(false);
    fn_[i].subscribed = false;
    return completed();
  }
  const uint16_t min_bytes = getU16(payload);
  const uint32_t max_delay = getU32(payload + 2);
  pushHere();   // pushes and events go where the subscription came from (on TCP: that connection)
  interfaces_[i]->subscribe(true);
  fn_[i].subscribed = true;
  fn_[i].push_seq = 0;
  fn_[i].min_bytes = min_bytes;
  fn_[i].max_delay_ms = max_delay;
  fn_[i].waiting = false;
  fn_[i].draining = 0;
  return completed();
}

// The bytes poll() takes from a stream at a time, on the stack: 2 KiB on an ESP32, where a stream copies in bulk
// (readBytes virtual: the vendor bulk port's DirectBulkStream); 256 elsewhere, whose streams here are HID reports of 64
// bytes or a core's Stream read byte by byte, and whose stacks are small: a CH32 H41x's was 2 KiB in ArduinoCore-CH32RV
// 0.8.0 (this buffer alone overran it into the heap), and the RP2040's core 0 has 2 KiB (arduino-pico 6.3.2,
// __StackBottom): poll()'s frame was 2080 bytes, and a Pico on a busy hub took a HardFault after a few back-to-back
// requests with its SP 2.8 KB down (bench, 152a3f44e811780e, 2026-11-18)
#if defined(ARDUINO_ARCH_ESP32)
static constexpr size_t kPollChunk = 2048;
#else
static constexpr size_t kPollChunk = 256;
#endif

void Endpoint::poll() {
  if (restarting_) return;   // restart answered: nothing more is served or sent (oep-if-restart §2)
  freeze();
  (void)nowNs();   // the clock counts the wraps of a 32-bit timer as it reads it (core §2.6a): read it every pass
  for (size_t i = 0; i < transport_count_; ++i) {
    Transport &t = tr(i);
    current_ = i;   // results go back on this transport
    if (serialKind(t.kind)) {
      serial_->poll(*this, i);
      if (restarting_) return;   // what came after the restart is not served (oep-if-restart §2)
    } else {
      if (t.conn && !tcp_slot_(t)) continue;   // a TCP slot (addTcpListener): no connection on it now
      uint8_t chunk[kPollChunk];
      for (int avail;;) {
        if (t.hid && t.hid->takeRestart()) t.reader.consume();   // the frame begun is dropped (HID rule 6)
        if ((avail = t.stream->available()) <= 0) break;
        size_t n = static_cast<size_t>(avail) < sizeof chunk ? static_cast<size_t>(avail) : sizeof chunk;
        n = t.stream->readBytes(chunk, n);   // a stream that copies in bulk (DirectBulkStream, CDC) does it here
        if (!n) break;
        const uint8_t *p = chunk;
        while (n) {
          if (!t.reader.feed(p, n)) continue;
          handleMessage(t.reader.message(), t.reader.length());
          if (restarting_) return;   // what came after the restart is not served (oep-if-restart §2)
          t.reader.consume();
        }
        if (t.conn && t.reader.overlong()) {   // a length over max_frame: the connection closes (transports §1)
          t.conn->drop();
          break;
        }
        if (t.hid && t.reader.overlong()) t.hid->askBreak();   // HID: broken till the next report with a first
      }
    }
  }
  if (serial_) serial_->after(*this, false);   // port_speed's timers
  current_ = push_;
  push();   // after the results for everything that has arrived, on the subscriber's transport
  if (serial_) serial_->after(*this, true);   // then the serial ports' raw bytes (never inside a frame), and a lapse
                                              // push() found: back to the boot speed
  for (size_t i = 0; i < transport_count_; ++i) {
    Transport &t = tr(i);
    if (t.flush_after_burst && t.wrote) t.stream->flush();
    t.wrote = false;
  }
}

void Endpoint::lapse() {
  if (locked_ && static_cast<int32_t>(millis() - expires_ms_) >= 0) releaseLock();   // as an end (core §6.4, §9)
}

// The session's lock ends - end, lease expiry or force, all alike (core §6.4, §9): everything the session created is
// released - its subscriptions, its shares of the interfaces' resources (a console's stream before the wire's
// connection, so a stream it was the last user of closes with detail session_ended, oep-if-console §2), its plans (the
// pins to their idle state). A plan set through the settings (core §13) stays (probe settings, not a session's), as do a
// slot's connection and a bind's stream. The owner is forgotten; the last id and the resend table stay (a resent end
// is answered from it, core §5.1). Nothing passes to the next session: no resume.
void Endpoint::releaseLock() {
  locked_ = false;
  owner_length_ = 0;
  loseSession();
  sessionEnded();
}

void Endpoint::loseSession() {
  endSubscriptions();
  for (size_t i = 0; i < count_; ++i) if (interfaces_[i]->sessionOverFirst()) interfaces_[i]->sessionOver();
  for (size_t i = 0; i < count_; ++i) if (!interfaces_[i]->sessionOverFirst()) interfaces_[i]->sessionOver();
  uint16_t *lapsed = fn_list_;
  size_t n = 0;
  for (size_t i = 0; i < count_; ++i) if (fn_[i].planned && !fn_[i].persistent) lapsed[n++] = static_cast<uint16_t>(i + 1);
  if (n) planRelease(lapsed, n);   // n == 0 would mean every fn: only the session's plans go
}

// Subscriptions belong to the lock: they end with it (core §10.3).
void Endpoint::endSubscriptions() {
  event_tail_ = event_head_;
  for (size_t i = 0; i < count_; ++i) {
    if (fn_[i].subscribed) interfaces_[i]->subscribe(false);
    fn_[i].subscribed = false;
  }
}

uint32_t Endpoint::remaining() const {
  if (!locked_) return 0;
  const int32_t left = static_cast<int32_t>(expires_ms_ - millis());
  return left > 0 ? static_cast<uint32_t>(left) : 0;
}

// core §6.2 for a request (not open) with a session_id: no session holds the lock -> no_session (whatever the id: no
// resume); another holds it -> locked with the time left and the owner (never the holder's id); the holder's -> go on.
Result Endpoint::checkSession(uint32_t session, uint8_t *out, size_t capacity) {
  if (!locked_) return rejected(kRejectNoSession);
  if (session == holder_) return completed();
  return lockedFor(remaining(), owner_, owner_length_, out, capacity);
}

bool Endpoint::lockFreeOp(uint16_t fn, uint8_t op) const {
  if (fn == 0) return lockFreeIn(reg::core::kLockFreeOps, op);
  if (op == kOpSubscribe || op == kOpUnsubscribe) return false;   // the lock holder's (core §10.3)
  return interfaces_[fn - 1]->lockFree(op);
}

void Endpoint::handleMessage(const uint8_t *message, size_t length) {
  // other roles, and a request shorter than its header: dropped unanswered (core §2.4)
  if (length < kRequestHeader || message[0] != kRoleRequest) return;
  bootId();   // picked now if the sketch set none: the first message is the external event (core §6.5)
  const uint16_t corr = getU16(message + 1), fn = getU16(message + 3);
  const uint8_t op = message[5];
  const uint32_t session = getU32(message + 6);   // 0 = no session (core §4.1)
  const uint8_t *payload = message + kRequestHeader;
  const size_t payload_length = length - kRequestHeader;
  uint8_t *out = tx_ + kResultHeader;
  size_t capacity = tx_capacity_ - kResultHeader;
  const size_t frame = tr(current_).max_frame;   // the request's route (core §4.4)
  if (capacity > frame - kResultHeader) capacity = frame - kResultHeader;

  lapse();
  OEP_LOGF("req corr %u fn %u op 0x%02x sid %08lx len %u", corr, fn, op, static_cast<unsigned long>(session),
           static_cast<unsigned>(payload_length));
  // core §4.3 order 1, the header: a fn this probe does not have, an op that fn does not offer (its ops, core §1.2), an
  // op that needs the lock with session_id 0 (open's own id 0 is malformed: open checks it) - before the resend table
  // (order 2), so such a refusal is neither kept nor restarts the lease (core §5.1, §6.1)
  const bool is_open = fn == 0 && op == kOpOpen;
  if (corr == 0) { sendReject(corr, kRejectMalformed); return; }   // core §4.3 order 1: corr 0 first
  if (fn != 0 && fn > count_) { sendReject(corr, kRejectUnknownFunction); return; }
  if (!offersOp(fn, op)) { sendReject(corr, kRejectUnknownOperation); return; }
  if (session == 0 && !is_open && !lockFreeOp(fn, op)) { sendReject(corr, kRejectSessionRequired); return; }
  // Order 2 (core §5.1): a request of the last new session - open included - whose corr was recorded is a resend:
  // compared byte for byte with the recorded request (a different one is malformed, one not kept is result_lost) and
  // answered from the record, never run twice, before the session is judged (a resent end does not take the lock
  // back). A corr not recorded is new only 1 to 32767 past the last one (d = corr - last mod 65536); any other is
  // result_lost - a recorded request no longer kept is not run again.
  const bool mine = session != 0 && have_last_ && session == last_;
  if (mine) {
    for (size_t k = 0; k < resendEntries(); ++k) {
      Dedup &d = dedup_[k];
      if (!d.used || d.corr != corr) continue;
      if (have_newest_ && static_cast<uint16_t>(newest_corr_ - d.corr) >= 0x8000) { d.used = false; continue; }   // half a turn old: dropped (§5.1)
      if (!d.kept || !d.request_length) { sendReject(corr, kRejectResultLost); return; }
      if (d.request_length != length || memcmp(d.request, message, length) != 0) { sendReject(corr, kRejectMalformed); return; }
      memcpy(tx_, d.result, d.length);
      send(d.length);
      return;
    }
    if (have_newest_ && static_cast<uint16_t>(corr - newest_corr_ - 1) >= 0x7fff) { sendReject(corr, kRejectResultLost); return; }
  }
  fresh_session_ = false;
  Result result;
  restart_taken_ = false;
  // core §6.2 (order 3): every request with a session_id but open - lock-free ones too (core §4.1) - goes through it
  if (session != 0 && !is_open) result = checkSession(session, out, capacity);
  else result = completed();
  if (result.resolution == kResolutionCompleted) {
    if (fn == 0) result = core(op, session, payload, payload_length, out, capacity);
    else if (op == kOpSubscribe || op == kOpUnsubscribe) result = subscription(fn, op, payload, payload_length, out, capacity);
    else result = interfaces_[fn - 1]->handle(op, payload, payload_length, out, capacity);
  }
  if (result.length > capacity) result = failed(0);
  // transports §4: a serial port the lock holder's requests come in on (its open too) stops its raw transfer
  if (serialKind(tr(current_).kind) && locked_ && session == holder_ &&
      (!is_open || result.resolution == kResolutionCompleted))
    held_ |= uint32_t{1} << current_;
  // The lease runs from when the holder's request completed (a long verify must not lapse its own lock); every answer
  // to the holder that passed order 3, rejected ones too (core §6.1).
  if (session != 0 && locked_ && session == holder_) expires_ms_ = millis() + lease_ms_;
  // oep-if-link §3 condition 2: port_speed_idle_ms is not counted while a request runs (the same rule as the lease) -
  // it runs from the answer.
  if (speed_state_ == kSpeedCommitted) speed_good_ms_ = millis();
  tx_[0] = kRoleResult;
  putU16(tx_ + 1, corr);
  tx_[3] = result.resolution;
  tx_[4] = result.detail;
  const size_t total = kResultHeader + result.length;
  if (mine || fresh_session_) {   // the order and the record: rejected answers too (core §5.1; a new session's open starts them)
    newest_corr_ = corr;
    have_newest_ = true;
    if (dedup_) {
    Dedup &d = dedup_[dedup_next_];
    dedup_next_ = (dedup_next_ + 1) % tables_.resend_entries;
    d.used = true;
    d.corr = corr;
    d.kept = total <= tables_.resend_bytes;
    d.length = d.kept ? static_cast<uint16_t>(total) : 0;
    if (d.kept) memcpy(d.result, tx_, total);
    d.request_length = length <= kDedupRequestBytes ? static_cast<uint16_t>(length) : 0;
    if (d.request_length) memcpy(d.request, message, length);
    }
  }
  if (restart_taken_) {
    // oep.probe.restart (oep-if-restart §2): no notification after its answer - the session's end, and the zero-copy data
    // already queued (it would follow the answer) goes out before it
    endSubscriptions();
    if (DirectTransport *d = directT())
      for (const uint32_t start = millis(); d->queued() && static_cast<uint32_t>(millis() - start) < kRestartDrainMs;)
        delay(1);
  }
  OEP_LOGF("ans corr %u res %u detail %u len %u", corr, result.resolution, result.detail, static_cast<unsigned>(result.length));
  send(total);
  if (restart_taken_) { restartNow(); return; }
  if (serial_) serial_->answered(*this);   // port_speed: the answer went out at the old speed; now switch (or revert)
}

// After restart's answer (oep-if-restart §2): it leaves the probe, every line is let go of, and the chip restarts as from
// power-on - a new boot_id, the saved settings applied, every serial port at its boot speed, no session, connection, plan
// or table kept.
void Endpoint::restartNow() {
  restart_taken_ = false;
  restarting_ = true;
  Transport &t = tr(current_);
  // The answer out first: a UART's flush returns once its last bit is sent, a USB stream's starts the transfer. Not
  // USB-Serial/JTAG's: HWCDC's flush with no TX timeout drops what still waits; its interrupt sends it as the host reads.
  if (t.kind != kUsbSerialJtag) t.stream->flush();
  t.wrote = false;
  const uint32_t out = millis();
  // The lines let go of (oep-if-restart §2, core §8): the session ends as at its end (everything it created), every interface closes
  // what the settings keep too (a slot's connection, a bind's stream) without touching the target, and every plan goes,
  // the settings' included - each channel to its free state.
  if (locked_) releaseLock();
  for (size_t i = 0; i < count_; ++i) if (interfaces_[i]->sessionOverFirst()) interfaces_[i]->probeRestart();
  for (size_t i = 0; i < count_; ++i) if (!interfaces_[i]->sessionOverFirst()) interfaces_[i]->probeRestart();
  planRelease(nullptr, 0);
  // The host's USB stack takes the last packet meanwhile; the restart starts soon after (about 100 ms at most).
  while (static_cast<uint32_t>(millis() - out) < kRestartSettleMs) delay(1);
  OEP_LOGF("restart");
  if (restart_) restart_();   // does not return on a chip
}

void Endpoint::sendReject(uint16_t corr, uint8_t reason) {
  tx_[0] = kRoleResult;
  putU16(tx_ + 1, corr);
  tx_[3] = kResolutionRejected;
  tx_[4] = reason;
  send(kResultHeader);
}

// The ops fn 0 offers (core §11): the required ones, and the settings' (core §13) when the probe has settings.
bool Endpoint::coreOffers(uint8_t op) const {
  switch (op) {
    case kOpConfirm: case kOpList: case kOpDescribe: case kOpClock: case kOpOpen: case kOpEnd: case kOpKeepalive:
    case kOpLockState:
      return true;
    default: return settings_ && settings_->offers(op);
  }
}

bool Endpoint::offersOp(uint16_t fn, uint8_t op) const {
  if (op == 0 || op >= kReservedOps) return false;   // reserved in every interface's space (core §2.5)
  if (fn == 0) return coreOffers(op);
  const Interface *it = interfaces_[fn - 1];
  // subscribe / unsubscribe both, in every interface that sends notifications and in no other (core §10.3)
  if (op == kOpSubscribe || op == kOpUnsubscribe) return it->notifies();
  return it->offers(op);
}

// The describe's ops tag (core §1.2, §7.4): base = the lowest op offered, then the bitmap up to the highest one - base +
// 8 x bytes within 256 since no op past 0xEF is offered. Written first in every fn's describe, fn 0 included; every fn
// offers at least one op (add).
size_t Endpoint::opsTlv(uint16_t fn, uint8_t *out, size_t capacity) const {
  int lo = -1, hi = -1;
  for (int op = 1; op < kReservedOps; ++op)
    if (offersOp(fn, static_cast<uint8_t>(op))) { if (lo < 0) lo = op; hi = op; }
  if (lo > 0) lo &= ~7;   // base: the lowest op rounded down to a multiple of 8 (the shared vectors' form; core §7.4 allows any)
  const size_t bytes = lo < 0 ? 0 : static_cast<size_t>((hi - lo) / 8 + 1);
  if (capacity < kTlvHeader + 1 + bytes) return 0;
  putTlvHeader(out, kTagOps, static_cast<uint16_t>(1 + bytes));
  out[kTlvHeader] = lo < 0 ? 0 : static_cast<uint8_t>(lo);
  memset(out + kTlvHeader + 1, 0, bytes);
  for (int op = lo; lo >= 0 && op <= hi; ++op)
    if (offersOp(fn, static_cast<uint8_t>(op))) out[kTlvHeader + 1 + (op - lo) / 8] |= static_cast<uint8_t>(1u << ((op - lo) % 8));
  return kTlvHeader + 1 + bytes;
}

Result Endpoint::core(uint8_t op, uint32_t session, const uint8_t *payload, size_t length, uint8_t *out,
                      size_t capacity) {
  Tail tail;
  switch (op) {
    case kOpConfirm: {
      // "OEP?" min_rev(u8) max_rev(u8) [TLV]
      //   ->  "OEP!" revision(u8) max_frame(u16) window(u32) max_inflight(u8) boot_id(u32) [TLV]  (core §7.1)
      // TLV 0x01 transport (u8): the index (§7.5) of the transport this confirm came on, always attached. A range
      // with min_rev > max_rev is malformed; one without this probe's revision is unsupported with the supported range.
      // Request and answer fit 64 bytes (core §7.1).
      if (length < 6 || memcmp(payload, reg::kConfirmRequestMagic, 4) != 0) return rejected(kRejectMalformed);
      const Result parsed = tail.parse(payload + 6, length - 6, out, capacity);
      if (refused(parsed)) return parsed;
      if (payload[4] > payload[5]) return rejected(kRejectMalformed);
      if (reg::kProtocolRevision < payload[4] || reg::kProtocolRevision > payload[5]) {
        if (capacity < 6) return unsupportedValue(out, capacity);
        out[0] = kTagValue;
        putTlvHeader(out + 1, reg::core::kTlvUnsupportedPayloadSupported, 2);
        out[4] = reg::kProtocolRevision;   // min
        out[5] = reg::kProtocolRevision;   // max
        return {kResolutionRejected, kRejectUnsupported, 6};
      }
      if (capacity < 20) return failed();
      memcpy(out, reg::kConfirmResultMagic, 4);
      out[4] = reg::kProtocolRevision;
      putU16(out + 5, tr(current_).max_frame);   // this route's (core §7.1)
      putU32(out + 7, limits_.window_bytes);
      out[11] = limits_.max_inflight;
      putU32(out + 12, bootId());                     // a host without the lock learns of a restart here (core §6.5)
      putTlvHeader(out + 16, reg::core::kTlvConfirmAnswerTransport, 1);
      out[19] = tr(current_).index;          // the entry of describe's transport list it came on
      return completed(20);
    }
    case kOpList: return list(payload, length, out, capacity);
    case kOpDescribe: return describe(payload, length, out, capacity);
    case kOpClock: {
      // (nothing) [TLV]  ->  boot_id(u32) uptime_ns(u64) [TLV] (core §7.7): lock-free, with session_id 0 it touches no
      // session, lock or lease. uptime_ns is the clock read here, while this request is handled - after it arrived and
      // just before its answer is built and sent, never an earlier or estimated value.
      const Result parsed = plainTail(tail, payload, length, 0, out, capacity);
      if (refused(parsed)) return parsed;
      if (capacity < 12) return failed();
      putU32(out, bootId());
      putU64(out + 4, nowNs());
      return completed(12);
    }
    case kOpOpen: return open(session, payload, length, out, capacity);
    case kOpLockState: {
      const Result parsed = plainTail(tail, payload, length, 0, out, capacity);
      if (refused(parsed)) return parsed;
      if (capacity < 5) return failed();
      out[0] = locked_;   // any session holds it (who asked is not known: lock_state goes without one)
      putU32(out + 1, remaining());
      const size_t owner = locked_ ? appendOwner(out + 5, capacity - 5, reg::core::kTlvLockStateAnswerOwner) : 0;
      return completed(5 + owner);
    }
    case kOpEnd:
    case kOpKeepalive: {   // the holder's (handleMessage checked the session)
      const Result parsed = plainTail(tail, payload, length, 0, out, capacity);
      if (refused(parsed)) return parsed;
      if (op == kOpEnd) releaseLock();   // the lock and everything the session created (core §6.4, §9); no resume
      return completed();
    }
    default:
      return settings_ && settings_->offers(op) ? settings_->handle(op, payload, length, out, capacity)
                                                : rejected(kRejectUnknownOperation);
  }
}

// oep.probe.plan plan_release (oep-if-plan §2.2): n(u8) n x fn(u16) [TLV]; n = 0: every fn. The lock holder's
// (handleMessage checked the session). A fn with no plan, or none of this probe's, is left alone.
Result Endpoint::planReleaseRequest(const uint8_t *payload, size_t length, uint8_t *out, size_t capacity) {
  if (length < 1) return rejected(kRejectMalformed);
  const size_t n = payload[0];
  Tail tail;
  const Result parsed = plainTail(tail, payload, length, 1 + 2 * n, out, capacity);
  if (refused(parsed)) return parsed;
  // the session's plans only: a plan the settings put in stays (oep-if-plan §2.3), n = 0 included
  uint16_t *fns = fn_list_;
  size_t m = 0;
  for (size_t i = 0; i < count_; ++i) {
    if (!fn_[i].planned || fn_[i].persistent) continue;
    bool hit = n == 0;
    for (size_t k = 0; k < n; ++k) hit |= getU16(payload + 1 + 2 * k) == i + 1;
    if (hit) fns[m++] = static_cast<uint16_t>(i + 1);
  }
  for (size_t k = 0; k < m; ++k)   // a track bound into a capture-group: the group's (oep-if-capture §4.1)
    if (interfaces_[fns[k] - 1]->boundTo())
      return unavailable(out, capacity, reg::core::kUnavailableCauseBoundInGroup);
  if (m) planRelease(fns, m);   // m == 0 must not reach it: there an empty list means every fn
  return completed();
}

// oep.probe.plan (oep-if-plan): plan_apply / plan_release, both needing the lock (handleMessage checked the session).
Result ProbePlan::handle(uint8_t op, const uint8_t *payload, size_t length, uint8_t *out, size_t capacity) {
  if (op == kOpPlanApply) return endpoint_.planApply(payload, length, out, capacity);
  if (op == kOpPlanRelease) return endpoint_.planReleaseRequest(payload, length, out, capacity);
  return rejected(kRejectUnknownOperation);
}

// describe plan_roles (0x40, oep-if-plan §1): the most role assignments the plan holds, every fn together, the
// settings' plan included.
size_t ProbePlan::describe(uint8_t *out, size_t capacity) {
  TlvWriter w(out, capacity);
  w.u32(reg::probe_plan::kTlvDescribePlanRoles, Endpoint::kMaxRoles);
  return w.ok() ? w.length() : 0;
}

// oep.probe.restart restart (oep-if-restart §2): [TLV] -> nothing. The lock holder's (handleMessage checked the session);
// completed success, sent first; the restart follows the answer (handleMessage, restartNow).
Result ProbeRestart::handle(uint8_t op, const uint8_t *payload, size_t length, uint8_t *out, size_t capacity) {
  if (op != kOpRestart) return rejected(kRejectUnknownOperation);
  Tail tail;
  const Result parsed = plainTail(tail, payload, length, 0, out, capacity);
  if (refused(parsed)) return parsed;
  endpoint_.restart_taken_ = true;
  return completed();
}

// describe restart_max_ms (0x40, oep-if-restart §1, required).
size_t ProbeRestart::describe(uint8_t *out, size_t capacity) {
  TlvWriter w(out, capacity);
  w.u32(reg::probe_restart::kTlvDescribeRestartMaxMs, endpoint_.restart_max_ms_);
  return w.ok() ? w.length() : 0;
}

// oep.probe.link port_speed (oep-if-link §3): baud(u32) step(u8: 0 try, 1 commit, 2 revert) verify_ms(u16) [TLV]  ->
// baud(u32: the rate that applies). The port is the one the request came on: a UART bridge only (any other transport,
// unavailable cause 6). A baud this UART makes no closer than port_speed_tolerance_pct is unsupported; a step over 2 is
// unsupported. The port is in one of three states - boot, trying, committed - and a step that does not fit its state is
// unavailable cause 6: try is taken at the boot speed only (and while no other port is off its boot speed), commit while
// trying (that baud, at the new speed), revert while trying or committed. try: answered at the old speed, then
// switched; verify_ms later the probe goes back unless a commit came. commit: port_speed_idle_ms with no good frame on
// the port (counted from the last good frame and the last answer), revert. revert: answered (the boot speed) at the
// speed now, then back. The session's end goes back too (sessionEnded).
Result Endpoint::portSpeed(const uint8_t *payload, size_t length, uint8_t *out, size_t capacity) {
  // a serial port's (no serial transport on a small-RAM build: not in oep.probe.link's ops there)
  if (!port_speed_) return rejected(kRejectUnknownOperation);   // not in oep.probe.link's ops (Link::offers)
  Tail tail;
  const Result parsed = plainTail(tail, payload, length, 7, out, capacity);
  if (refused(parsed)) return parsed;
  if (capacity < 4) return failed();
  const uint32_t baud = getU32(payload);
  const uint8_t step = payload[4];
  const uint16_t verify = getU16(payload + 5);
  const uint8_t port = static_cast<uint8_t>(current_);
  // verify_ms 0 in a try is malformed; a step of 3 or more is a value a later revision may define: unsupported, tag
  // 0x00 (core §2.5)
  if (step == reg::probe_link::kPortSpeedStepTry && verify == 0) return rejected(kRejectMalformed);
  if (step > reg::probe_link::kPortSpeedStepRevert) return unsupportedValue(out, capacity);
  if (tr(port).kind != kUartBridge) return wrongState(out, capacity);
  if (speed_fallback_) return wrongState(out, capacity);   // phase 3: every step refused, never cancelled (link §3)
  const bool this_port = speed_state_ != kSpeedBase && speed_port_ == port;   // this port is off its boot speed
  uint32_t answer = 0;
  if (step == reg::probe_link::kPortSpeedStepTry) {
    if (speed_state_ != kSpeedBase) return wrongState(out, capacity);   // this port or another one off its boot speed
    answer = port_speed_(port, baud, false);
    if (!answer || !speedWithin(answer, baud)) return unsupportedValue(out, capacity);
    speed_pending_ = kSpeedSwitch;
    speed_pending_port_ = port;
    speed_pending_baud_ = baud;
    speed_pending_verify_ = verify;
  } else if (step == reg::probe_link::kPortSpeedStepCommit) {
    // at the boot speed, or committed already, or another baud than the one trying: not the state for it
    if (!this_port || speed_state_ != kSpeedTry || baud != speed_asked_) return wrongState(out, capacity);
    speed_state_ = kSpeedCommitted;
    speed_good_ms_ = millis();
    answer = speed_rate_;
  } else {
    if (!this_port) return wrongState(out, capacity);   // at the boot speed already: nothing to go back from
    speed_pending_ = kSpeedRevert;
    answer = speed_base_;
  }
  putU32(out, answer);
  return completed(4);
}

// The rate a UART makes for `baud` is within port_speed_tolerance_pct of it (oep-if-link §3).
bool Endpoint::speedWithin(uint32_t rate, uint32_t baud) {
  const uint64_t diff = rate > baud ? rate - baud : baud - rate;
  return diff * 100u <= static_cast<uint64_t>(baud) * reg::kLimitPortSpeedTolerancePct;
}

void Endpoint::speedApply() {
  const uint8_t pending = speed_pending_;
  speed_pending_ = kSpeedNone;
  if (pending == kSpeedRevert) { speedRevert(); return; }
  if (pending != kSpeedSwitch || !port_speed_) return;
  Transport &t = tr(speed_pending_port_);
  t.stream->flush();   // the answer out at the old speed first
  speed_rate_ = port_speed_(speed_pending_port_, speed_pending_baud_, true);
  speed_port_ = speed_pending_port_;
  speed_asked_ = speed_pending_baud_;
  speed_state_ = kSpeedTry;
  speed_until_ = millis() + speed_pending_verify_;
  speed_good_ms_ = millis();
}

// port_state (oep-if-link §1): [TLV] -> baud(u32) state(u8) [TLV], the port the request came on. A port that is no UART
// bridge: unavailable cause 6.
Result Endpoint::portState(const uint8_t *payload, size_t length, uint8_t *out, size_t capacity) {
  Tail tail;
  const Result parsed = plainTail(tail, payload, length, 0, out, capacity);
  if (refused(parsed)) return parsed;
  const uint8_t port = static_cast<uint8_t>(current_);
  if (tr(port).kind != kUartBridge) return wrongState(out, capacity);
  if (capacity < 5) return failed();
  const uint8_t phase = portPhase(port);
  putU32(out, phase == 0 ? speed_base_ : speed_rate_);
  out[4] = phase;
  return completed(5);
}

// A return condition (oep-if-link §3): back now, or - a frame being received on the raised port - phase 3 until that
// frame's answer has gone (handleMessage then reverts) or the line goes quiet (the reader's gap: speedPoll).
void Endpoint::speedFall() {
  if (speed_state_ == kSpeedBase) return;
  if (tr(speed_port_).serial.receiving()) { speed_fallback_ = true; return; }
  speedRevert();
}

void Endpoint::speedRevert() {
  speed_fallback_ = false;
  if (speed_state_ == kSpeedBase) return;
  tr(speed_port_).stream->flush();
  port_speed_(speed_port_, speed_base_, true);
  speed_state_ = kSpeedBase;
  speed_port_ = 0xff;
  speed_rate_ = speed_asked_ = 0;
}

void Endpoint::speedPoll() {
  if (speed_pending_ == kSpeedRevert) { speed_pending_ = kSpeedNone; speedRevert(); }
  if (speed_fallback_) {   // phase 3: back once nothing is being received (a frame's answer reverts in handleMessage)
    if (!tr(speed_port_).serial.receiving()) speedRevert();
    return;
  }
  const uint32_t now = millis();
  if (speed_state_ == kSpeedTry && static_cast<int32_t>(now - speed_until_) >= 0) speedFall();   // no commit in time
  else if (speed_state_ == kSpeedCommitted && now - speed_good_ms_ >= reg::kPortSpeedIdleMs) speedFall();
}

// open (core §6.4): lease_ms(u32) force(u8) [TLV 0x01 owner], the session's id in the header  ->  lease_ms(u32)
// boot_id(u32). lease_ms 0 = the default; 1000..60000 are taken as asked, the rest rounded into that range. core §6.2's
// table: the lock free -> taken; held by this id -> a resent open: the lease starts again, nothing released, the
// subscriptions follow this transport; held by another -> locked, or with force that session is released first (as at
// its end, §9). The owner comes from the open that takes the lock and stays while it is held. Every successful open
// drops the resend table (§5.2).
Result Endpoint::open(uint32_t session, const uint8_t *payload, size_t length, uint8_t *out, size_t capacity) {
  static const uint8_t kKnown[] = {reg::core::kTlvOpenOwner};
  if (length < 5) return rejected(kRejectMalformed);
  const uint32_t lease = getU32(payload);
  const uint8_t force = payload[4];
  // The open's own form first (it decides nothing about the lock until it is whole): its TLVs, session_id 0 (core §4.1),
  // owner text of 1 to 32 bytes (core §6.4: another length is malformed, critical or not, core §2.3). force: any
  // value other than 0 is true (core §2.1).
  Tail tail;
  const Result parsed = tail.parse(payload + 5, length - 5, kKnown, out, capacity);
  if (refused(parsed)) return parsed;
  if (session == 0) return rejected(kRejectMalformed);
  size_t owner_len = 0;
  const uint8_t *owner = tail.find(reg::core::kTlvOpenOwner, owner_len);
  if (owner && (owner_len == 0 || owner_len > sizeof owner_ || !tail.once(reg::core::kTlvOpenOwner))) return rejected(kRejectMalformed);
  if (capacity < 8) return failed();
  const uint32_t asked = lease == 0 ? kLeaseDefaultMs : (lease > kLeaseMaxMs ? kLeaseMaxMs : lease < kLeaseMinMs ? kLeaseMinMs : lease);
  if (locked_ && holder_ == session) {
    // the holder's new open (core §6.2): the lease from lease_ms; resources, the resend record and where the
    // subscriptions send all kept
    lease_ms_ = asked;
    expires_ms_ = millis() + lease_ms_;
    putU32(out, lease_ms_);
    putU32(out + 4, bootId());
    return completed(8);
  }
  if (!locked_ && have_last_ && session == last_) return rejected(kRejectNoSession);   // no resume (core §6.2, §6.4)
  if (locked_ && !force) return lockedFor(remaining(), owner_, owner_length_, out, capacity);
  if (locked_) releaseLock();   // force: the old session is released first (core §6.4, §9)
  if (owner) memcpy(owner_, owner, owner_len);
  owner_length_ = owner ? static_cast<uint8_t>(owner_len) : 0;
  // a new session (another id): the resend state starts again from this open (core §5.1)
  for (size_t k = 0; k < resendEntries(); ++k) dedup_[k].used = false;
  have_newest_ = false;
  fresh_session_ = true;
  locked_ = true;
  holder_ = last_ = session;
  have_last_ = true;
  lease_ms_ = asked;
  expires_ms_ = millis() + lease_ms_;
  putU32(out, lease_ms_);
  putU32(out + 4, bootId());
  return completed(8);
}

// oep.probe.plan plan_apply (oep-if-plan §2.1): role assignments as TLVs 0x10 = fn(u16) role(u8) channel(u16). The plan
// is per fn: the fns the request names are replaced, every other fn keeps its plan. An unknown critical TLV refuses the
// plan (unsupported), an unknown non-critical one is ignored. A session's plan goes when its lock ends (end, a lapse, a
// takeover); a plan set through the settings (core §13) (replacePlan, persistent) stays.
Result Endpoint::planApply(const uint8_t *payload, size_t length, uint8_t *out, size_t capacity) {
  // Every check before anything changes (core §4.3, oep-if-plan §2.4): its form (every role_assignment 5 bytes, fn 0
  // malformed, at least one), the fns named inside it (unknown_function), an unknown critical tag and a fn with no plan
  // role (unsupported, the role_assignment's tag as received), then the count against plan_roles (unavailable cause 2).
  static const uint8_t kKnown[] = {kTagRoleAssignment};
  Tail tail;
  Result unknown_critical;
  const Result parsed = tail.parse(payload, length, kKnown, out, capacity, &unknown_critical);
  if (refused(parsed)) return parsed;
  size_t total = 0, at = 0;
  uint8_t raw = 0;
  size_t len = 0;
  const uint8_t *v = nullptr;
  while (tail.next(at, raw, v, len)) {
    if ((raw & ~kTagCritical) != (kTagRoleAssignment & ~kTagCritical)) continue;
    if (len != 5 || getU16(v) == 0) return rejected(kRejectMalformed);
    ++total;
  }
  if (!total) return rejected(kRejectMalformed);
  for (at = 0; tail.next(at, raw, v, len);)
    if ((raw & ~kTagCritical) == (kTagRoleAssignment & ~kTagCritical) && getU16(v) > count_)
      return rejected(kRejectUnknownFunction);
  if (refused(unknown_critical)) return unknown_critical;
  // a fn whose interface has no plan role (oep.probe.plan itself, a wire, ...): no role of it is a plan role
  for (at = 0; tail.next(at, raw, v, len);)
    if ((raw & ~kTagCritical) == (kTagRoleAssignment & ~kTagCritical) && !interfaces_[getU16(v) - 1]->planRoles())
      return unsupportedTag(out, capacity, raw);
  if (total > kMaxRoles) return unavailable(out, capacity, reg::core::kUnavailableCauseLimit);   // over plan_roles (oep-if-plan §2.1)
  RoleAssignment roles[kMaxRoles];
  size_t count = 0;
  for (at = 0; tail.next(at, raw, v, len);)
    if ((raw & ~kTagCritical) == (kTagRoleAssignment & ~kTagCritical)) roles[count++] = {getU16(v), v[2], getU16(v + 3)};
  uint16_t *fns = fn_list_;
  size_t nfns = 0;
  for (size_t r = 0; r < count; ++r) {
    bool seen = false;
    for (size_t k = 0; k < nfns; ++k) seen |= fns[k] == roles[r].function;
    if (!seen) fns[nfns++] = roles[r].function;
  }
  // a fn whose plan the settings put in is the settings' to change (oep-if-plan §2.3)
  for (size_t k = 0; k < nfns; ++k)
    if (fn_[fns[k] - 1].persistent)
      return unavailable(out, capacity, reg::core::kUnavailableCauseHeldBySettings);
  for (size_t r = 0; r < count; ++r)   // a channel the settings disable (core §13.8)
    if (disabled(roles[r].channel))
      return unavailable(out, capacity, reg::core::kUnavailableCauseHeldBySettings, roles[r].channel);
  const uint16_t reason = replaceFns(roles, count, fns, nfns, false);
  if (reason > 0xff) return failed();
  // another plan's channel, a wire connection's, the interface's own state: what it met (core §4.3)
  if (reason == kRejectUnavailable) return planUnavailable(out, capacity);
  // a role, channel or combination the interface does not declare: unsupported, the first role_assignment's tag as
  // received (oep-if-plan §2.4)
  if (reason == kRejectUnsupported) {
    for (at = 0; tail.next(at, raw, v, len);)
      if ((raw & ~kTagCritical) == (kTagRoleAssignment & ~kTagCritical)) return unsupportedTag(out, capacity, raw);
  }
  if (reason) return rejected(static_cast<uint8_t>(reason));
  return completed();
}

// Replaces the plan of the fns listed (a listed fn with no role is released). All or nothing: the old plans of those
// fns are taken off first (so a replacement may reuse its own pins), every interface checks without side effects, then
// all apply; a refusal or a failed apply puts the old plans back. 0 = done; a reject reason; or
// kRejectUnavailable + 0x100 when an interface accepted the check and then failed to apply (completed failed).
uint16_t Endpoint::replaceFns(const RoleAssignment *roles, size_t count, const uint16_t *fns, size_t nfns,
                              bool persistent) {
  if (!seal()) return kRejectUnavailable;   // the saved settings' plan may come before the first poll
  // The old plans are released and the new ones applied as one change: a channel in both keeps its state and drive
  // (a power line through a gpio plan does not blink off), one leaving goes to its idle state at the end, a new one
  // stays in its idle state until its first set (oep-core §8, oep-if-fixture §1). The undo path settles the same way.
  for (size_t k = 0; k < nfns; ++k) {   // a track bound into a capture-group: the group's (oep-if-capture §4.1)
    const uint16_t group = fns[k] >= 1 && fns[k] <= count_ ? interfaces_[fns[k] - 1]->boundTo() : 0;
    if (group) {
      plan_refusal_ = {reg::core::kUnavailableCauseBoundInGroup, 0xffff};
      return kRejectUnavailable;
    }
  }
  struct Settle {
    PinTable *pins;
    explicit Settle(PinTable *p) : pins(p) { if (pins) pins->deferIdle(); }
    ~Settle() { if (pins) pins->settleIdle(); }
  } settle(pins_);
  for (size_t i = 0; i < count_; ++i) fn_[i].mark_a = false;   // the fns listed
  for (size_t k = 0; k < nfns; ++k) if (fns[k] >= 1 && fns[k] <= count_) fn_[fns[k] - 1].mark_a = true;
  // oep-if-plan §2.1: a fn whose set of (role, channel) does not change is left alone (nothing released or taken again);
  // every other one is checked against what runs now - its own channels counted as its own - before anything is
  // released, so that a refusal changes nothing (a configured UART, a running capture keep their state and data).
  for (size_t i = 0; i < count_; ++i) {
    if (!fn_[i].mark_a) continue;
    RoleAssignment *const mine = plan_mine_;
    size_t m = 0, had = 0, kept = 0;
    for (size_t r = 0; r < count; ++r) if (roles[r].function == i + 1 && m < kMaxRoles) mine[m++] = roles[r];
    for (size_t r = 0; r < plan_count_; ++r) {
      if (plan_roles_[r].function != i + 1) continue;
      ++had;
      for (size_t q = 0; q < m; ++q)
        if (mine[q].role == plan_roles_[r].role && mine[q].channel == plan_roles_[r].channel) { ++kept; break; }
    }
    if (had == m && kept == m && (m || !fn_[i].planned)) { fn_[i].mark_a = false; continue; }   // the same set: nothing to do
    if (!m) continue;
    if (const uint8_t reason = interfaces_[i]->planCheck(mine, m)) {
      if (reason == kRejectUnavailable) {
        plan_refusal_ = {interfaces_[i]->planRefusalCause(), 0xffff};
        interfaces_[i]->planRefusalDetail(plan_refusal_.channel);
        for (size_t r = 0; r < m && pins_; ++r) {   // a channel another fn holds: cause 1, that channel
          const uint16_t ch = mine[r].channel;
          const uint8_t owner = pins_->owner(ch);
          if (!owner || owner == 0xff || pins_->freeFor(ch, owner) == false) continue;
          bool own = false;
          for (size_t q = 0; q < plan_count_; ++q) own |= plan_roles_[q].function == i + 1 && plan_roles_[q].channel == ch;
          if (own) continue;
          plan_refusal_ = {reg::core::kUnavailableCausePinInUse, ch};
          break;
        }
      }
      return reason;
    }
  }
  RoleAssignment *const old = plan_old_;   // kept until the change is done (undo puts them back)
  size_t old_count = 0;
  for (size_t i = 0; i < count_; ++i) fn_[i].mark_b = false;   // the old persistent
  size_t keep = 0;
  for (size_t r = 0; r < plan_count_; ++r) {   // the listed fns' old roles come out of the table
    const uint16_t f = plan_roles_[r].function;
    if (fn_[f - 1].mark_a) old[old_count++] = plan_roles_[r];
    else plan_roles_[keep++] = plan_roles_[r];
  }
  plan_count_ = keep;
  for (size_t i = 0; i < count_; ++i) {
    if (!fn_[i].mark_a) continue;
    fn_[i].mark_b = fn_[i].persistent;
    if (fn_[i].planned) { interfaces_[i]->planRelease(); fn_[i].planned = false; }
  }
  plan_refusal_ = {reg::core::kUnavailableCausePinInUse, 0xffff};
  auto applyAll = [this](const RoleAssignment *set, size_t n, bool check) -> uint16_t {
    for (size_t i = 0; i < count_; ++i) {
      if (!fn_[i].mark_a) continue;
      RoleAssignment *const mine = plan_mine_;   // one fn at a time (not the old set: plan_old_)
      size_t m = 0;
      for (size_t r = 0; r < n; ++r) if (set[r].function == i + 1) mine[m++] = set[r];
      if (!m) continue;
      if (check) {
        if (const uint8_t reason = interfaces_[i]->planCheck(mine, m)) {
          if (reason == kRejectUnavailable) {   // a channel held now (a wire's connection, a resource), else its state
            plan_refusal_ = {interfaces_[i]->planRefusalCause(), 0xffff};
            interfaces_[i]->planRefusalDetail(plan_refusal_.channel);
            for (size_t r = 0; r < m && pins_; ++r) {
              const uint16_t ch = mine[r].channel;
              if (!pins_->owner(ch) || pins_->owner(ch) == 0xff) continue;
              plan_refusal_ = {reg::core::kUnavailableCausePinInUse, ch};
              break;
            }
          }
          return reason;
        }
      } else {
        if (!interfaces_[i]->planApply(mine, m)) return kRejectUnavailable + 0x100;
        fn_[i].planned = true;
      }
    }
    return 0;
  };
  auto undo = [&]() {   // the new ones off, the old ones back (they fitted before)
    for (size_t i = 0; i < count_; ++i)
      if (fn_[i].mark_a && fn_[i].planned) { interfaces_[i]->planRelease(); fn_[i].planned = false; }
    applyAll(old, old_count, false);
    for (size_t r = 0; r < old_count && plan_count_ < kMaxRoles; ++r) plan_roles_[plan_count_++] = old[r];
    for (size_t i = 0; i < count_; ++i) if (fn_[i].mark_a) fn_[i].persistent = fn_[i].mark_b;
  };
  if (plan_count_ + count > kMaxRoles) {   // over plan_roles (core §8)
    plan_refusal_ = {reg::core::kUnavailableCauseLimit, 0xffff};
    undo();
    return kRejectUnavailable;
  }
  // a channel of an interface that shares none may be in no other fn's plan, old (kept) or new (core §8.1)
  for (size_t r = 0; r < count; ++r) {
    const uint16_t f = roles[r].function;
    if (f < 1 || f > count_) continue;
    const bool shares = interfaces_[f - 1]->planShares();
    auto clash = [&](const RoleAssignment &o) {
      return o.function != f && o.channel == roles[r].channel &&
             (!shares || (o.function >= 1 && o.function <= count_ && !interfaces_[o.function - 1]->planShares()));
    };
    for (size_t k = 0; k < plan_count_; ++k)
      if (clash(plan_roles_[k])) {   // another fn's plan
        plan_refusal_ = {reg::core::kUnavailableCausePinInUse, roles[r].channel};
        undo();
        return kRejectUnavailable;
      }
    for (size_t k = 0; k < count; ++k)
      if (clash(roles[k])) {   // two fns of this very replacement
        plan_refusal_ = {reg::core::kUnavailableCausePinInUse, roles[r].channel};
        undo();
        return kRejectUnavailable;
      }
  }
  if (const uint16_t reason = applyAll(roles, count, true)) { undo(); return reason; }
  if (const uint16_t reason = applyAll(roles, count, false)) { undo(); return reason; }
  for (size_t r = 0; r < count; ++r) plan_roles_[plan_count_++] = roles[r];
  for (size_t i = 0; i < count_; ++i) if (fn_[i].mark_a) fn_[i].persistent = persistent && fn_[i].planned;
  return 0;
}

// plan_release: the fns listed (none = every fn); a fn with no plan is left alone.
void Endpoint::planRelease(const uint16_t *fns, size_t nfns) {
  for (size_t i = 0; i < count_; ++i) {
    bool hit = nfns == 0;
    for (size_t k = 0; k < nfns; ++k) hit |= fns[k] == i + 1;
    if (!hit) continue;
    if (fn_[i].planned) interfaces_[i]->planRelease();
    fn_[i].planned = fn_[i].persistent = false;
  }
  size_t keep = 0;
  for (size_t r = 0; r < plan_count_; ++r)
    if (fn_[plan_roles_[r].function - 1].planned) plan_roles_[keep++] = plan_roles_[r];
  plan_count_ = keep;
}

size_t Endpoint::plan(RoleAssignment *out, size_t max, bool persistent_only) const {
  size_t n = 0;
  for (size_t r = 0; r < plan_count_ && n < max; ++r)
    if (!persistent_only || fn_[plan_roles_[r].function - 1].persistent) out[n++] = plan_roles_[r];
  return n;
}

uint8_t Endpoint::replacePlan(const RoleAssignment *roles, size_t count, const uint16_t *fns, size_t nfns) {
  const uint16_t reason = replaceFns(roles, count, fns, nfns, true);
  return reason > 0xff ? static_cast<uint8_t>(kRejectUnavailable) : static_cast<uint8_t>(reason);
}

Result Endpoint::list(const uint8_t *payload, size_t length, uint8_t *out, size_t capacity) {
  // first(u16) [TLV]  ->  total(u16) count(u8) count x entry (core §7.2)
  // entry: fn(u16) instance(u16) revision(u8) name_len(u8) name; fn 0 (the core) has no name and is never an entry - a
  // probe with no interface lists nothing. total: the interfaces; first past them: count 0.
  Tail tail;
  const Result parsed = plainTail(tail, payload, length, 2, out, capacity);
  if (refused(parsed)) return parsed;
  if (capacity < 3) return failed();
  const uint16_t first = getU16(payload);
  uint8_t count = 0;
  size_t used = 3;
  for (size_t i = first; i < count_; ++i) {
    Interface &it = *interfaces_[i];
    const size_t name_len = strlen(it.name());
    if (used + 6 + name_len > capacity || count == 255) break;
    uint8_t *e = out + used;
    putU16(e, static_cast<uint16_t>(i + 1));
    putU16(e + 2, instanceOf(static_cast<uint16_t>(i + 1)));
    e[4] = it.revision();
    e[5] = static_cast<uint8_t>(name_len);
    memcpy(e + 6, it.name(), name_len);
    used += 6 + name_len;
    ++count;
  }
  putU16(out, static_cast<uint16_t>(count_));
  out[2] = count;
  return completed(used);
}

Result Endpoint::describe(const uint8_t *payload, size_t length, uint8_t *out, size_t capacity) {
  // fn(u16) first(u16)  ->  more(u8) TLVs (first = the index of the first TLV); the request's TLVs as core §2.3 says.
  Tail tail;
  const Result parsed = plainTail(tail, payload, length, 4, out, capacity);
  if (refused(parsed)) return parsed;
  if (capacity < 1) return failed();
  const uint16_t fn = getU16(payload);
  const uint16_t first = getU16(payload + 2);
  if (fn > count_) return rejected(kRejectUnknownFunction);
  TlvPager page(out + 1, capacity - 1, first);
  // every fn's describe starts with its ops (core §1.2, §7.4)
  page.raw(scratch_, opsTlv(fn, scratch_, sizeof scratch_));
  if (fn == 0) {   // the sketch's part, the channels' names, the settings, then the transports and max_op_ms (core §7.5)
    page.raw(probe_tlv_, probe_tlv_length_);
    size_t at = 0, vlen = 0, next = 0;
    uint8_t tag = 0;
    const uint8_t *v = nullptr;
    uint16_t channels = 0;
    while (tlvAt(probe_tlv_, probe_tlv_length_, at, tag, v, vlen, next)) {
      if (tag == kCoreChannels && vlen == 2) channels = getU16(v);
      at = next;
    }
    for (uint16_t ch = 0; ch < channels; ++ch) {   // channel_name, one a channel (core §7.5)
      uint8_t name[2 + 8];
      putU16(name, ch);
      page.put(reg::core::kTlvDescribeChannelName, name, 2 + platformChannelName(ch, reinterpret_cast<char *>(name + 2)));
    }
    if (settings_) settings_->describe(0, page);
    for (size_t i = 0; i < transport_count_; ++i) {
      if (i && tr(i).index == tr(i - 1).index) continue;   // a listener's slots: one entry
      const uint8_t t[3] = {tr(i).index, tr(i).kind, tr(i).usb_interface};
      page.put(reg::core::kTlvDescribeTransport, t, sizeof t);
    }
    uint8_t ms[4];
    putU32(ms, max_op_ms_);
    page.put(reg::core::kTlvDescribeMaxOpMs, ms, sizeof ms);
  } else {
    page.raw(scratch_, interfaces_[fn - 1]->describe(scratch_, sizeof scratch_));
    if (settings_) settings_->describe(fn, page);   // the items the interface owns (core §13.2)
  }
  out[0] = page.more();
  return completed(1 + page.length());
}

// oep.probe.link source / sink / port_speed (oep-if-link §2, §3).
Result Link::handle(uint8_t op, const uint8_t *payload, size_t length, uint8_t *out, size_t capacity) {
  Tail tail;
  switch (op) {
    case reg::probe_link::kOpSource: {   // length(u32) [TLV]  ->  len(u16) data [TLV]
      const Result parsed = plainTail(tail, payload, length, 4, out, capacity);
      if (refused(parsed)) return parsed;
      // at most what one answer on this route holds: max_frame - 7 (the header 5 and len 2), less where the answer
      // buffer is shorter than max_frame (capacity is the smaller of the two)
      if (capacity < 2) return failed();
      const size_t most = capacity - 2;
      size_t n = getU32(payload);
      if (n > most) n = most;
      putU16(out, static_cast<uint16_t>(n));
      for (size_t k = 0; k < n; ++k) out[2 + k] = static_cast<uint8_t>(k);
      return completed(2 + n);
    }
    case reg::probe_link::kOpSink: {   // count(u16) data [TLV]  ->  (empty); a count past the bytes that follow is malformed
      if (length < 2) return rejected(kRejectMalformed);
      const Result parsed = plainTail(tail, payload, length, 2u + getU16(payload), out, capacity);
      if (refused(parsed)) return parsed;
      return completed();
    }
    case reg::probe_link::kOpPortSpeed:   // a serial port's with port_speed (useSerialSpeed): unknown without
      return endpoint_.serial_ && endpoint_.serial_->portSpeed
                 ? endpoint_.serial_->portSpeed(endpoint_, payload, length, out, capacity)
                 : rejected(kRejectUnknownOperation);
    case reg::probe_link::kOpPortState:
      return endpoint_.serial_ && endpoint_.serial_->portState
                 ? endpoint_.serial_->portState(endpoint_, payload, length, out, capacity)
                 : rejected(kRejectUnknownOperation);
    default: return rejected(kRejectUnknownOperation);
  }
}

}  // namespace oep
