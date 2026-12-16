// Report pacing for the fake pad report threads (deck, sony, triton, touch).
//
// Pure scheduling logic with no I/O, shared by libfakeinput and the host tests (tools/tests/test_fakeinput_pacing.py).
//
// Rule: while the input is changing, every interval sends exactly the report the old fixed-rate loop sent (same bytes,
// same cadence). Once the input has been unchanged for `hold`, the loop stops sending every interval and only sends a
// heartbeat, blocked on a futex word that the writer bumps after it publishes, so a change wakes the loop at once.
#pragma once

#include <stdint.h>

namespace fakepad {

static constexpr uint64_t kDefaultHeartbeatHz = 250;
// How long after the last change the loop keeps its normal cadence. Longer than any gap inside a continuous gesture
// (a gyro sample every 4 ms, a finger on a stick), so a moving input never sees a dropped report.
static constexpr uint64_t kHoldUs = 100000;

struct Wait {
  bool futex;       // false: plain sleep of `us` (the old loop's sleep); true: futex wait with timeout `us`
  uint64_t us;
};

class Pacer {
 public:
  Pacer(uint64_t heartbeat_hz, uint64_t hold_us = kHoldUs)
      : heartbeat_us_(heartbeat_hz ? 1000000 / heartbeat_hz : 0), hold_us_(hold_us) {}

  // One call per loop pass, after the state was read. Returns true when a report goes out now.
  bool step(uint64_t now_us, bool changed, uint64_t interval_us) {
    if (!sent_ || changed) last_change_ = now_us;
    if (!sent_ || active(now_us)) return true;
    return now_us - last_send_ >= heartbeat(interval_us);
  }

  void sent(uint64_t now_us) {
    sent_ = true;
    last_send_ = now_us;
  }

  Wait next_wait(uint64_t now_us, uint64_t interval_us) const {
    if (active(now_us)) return {false, interval_us};
    uint64_t hb = heartbeat(interval_us), since = now_us - last_send_;
    return {true, since >= hb ? 1 : hb - since};
  }

  uint64_t heartbeat(uint64_t interval_us) const { return heartbeat_us_ > interval_us ? heartbeat_us_ : interval_us; }

 private:
  bool active(uint64_t now_us) const { return heartbeat_us_ == 0 || now_us - last_change_ < hold_us_; }

  uint64_t heartbeat_us_, hold_us_;
  uint64_t last_change_ = 0, last_send_ = 0;
  bool sent_ = false;
};

// The loop all four report threads run. Env supplies:
//   bool alive();                 uint32_t wake_word();      (read BEFORE the state, see below)
//   bool read();                  true when the state differs from the previous read
//   bool send();                  false ends the loop (peer gone)
//   uint64_t now_us();            uint64_t interval_us();
//   void sleep_us(uint64_t);      void wait_wake(uint32_t expected, uint64_t timeout_us);
//   bool can_wait();              false: no wake word, behave exactly like the old fixed-rate loop
// A writer publishes its state and then bumps the wake word and wakes it. Reading the word before the state means a
// write that lands between the state read and the wait changes the word, so the wait returns at once (no lost wake).
template <class Env> void run_paced_loop(Env &env, Pacer pacer) {
  const bool waitable = env.can_wait();
  while (env.alive()) {
    uint32_t word = env.wake_word();
    bool changed = env.read();
    uint64_t now = env.now_us(), interval = env.interval_us();
    if (!waitable ? true : pacer.step(now, changed, interval)) {
      if (!env.send()) break;
      pacer.sent(env.now_us());
    }
    interval = env.interval_us();  // the old loop read the switch after the send
    Wait wait = waitable ? pacer.next_wait(env.now_us(), interval) : Wait{false, interval};
    if (wait.futex) env.wait_wake(word, wait.us);
    else env.sleep_us(wait.us);
  }
}

}  // namespace fakepad
