// Host test for app/src/main/cpp/fakeinput_pacing.h: the production report loop (run_paced_loop) on a fake clock,
// compared against the old fixed-rate loop. Build: g++ -std=c++17 -I app/src/main/cpp this.cpp
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "fakeinput_pacing.h"

using fakepad::Pacer;

static int g_checks = 0, g_failed = 0;
#define CHECK(cond, ...)                                                                  \
  do {                                                                                    \
    g_checks++;                                                                           \
    if (!(cond)) {                                                                        \
      g_failed++;                                                                         \
      printf("FAIL %s:%d %s: ", __FILE__, __LINE__, #cond);                               \
      printf(__VA_ARGS__);                                                                \
      printf("\n");                                                                       \
    }                                                                                     \
  } while (0)

struct Sent {
  uint64_t t;
  int state;
  uint32_t packet;
  bool operator==(const Sent &o) const { return t == o.t && state == o.state && packet == o.packet; }
};
struct Event {
  uint64_t t;
  int state;
  bool wake;  // the app bumps the wake word after publishing (false: a writer that cannot wake)
};

struct Sim {
  uint64_t now = 0, end;
  uint64_t interval;
  bool waitable = true;
  std::vector<Event> events;
  size_t next_event = 0;
  int state = 0, last_read = -1;
  uint32_t wake = 0, packet = 0;
  std::vector<Sent> log;
  // lost-wake probe: after the n-th read, publish `inject` right then
  long inject_after_read = -1;
  Event inject{0, 0, true};
  long reads = 0;

  Sim(uint64_t end_us, uint64_t interval_us) : end(end_us), interval(interval_us) {}

  void advance_to(uint64_t t) {
    while (next_event < events.size() && events[next_event].t <= t) {
      state = events[next_event].state;
      if (events[next_event].wake) wake++;
      next_event++;
    }
    now = t;
  }
  bool alive() { return now < end; }
  uint32_t wake_word() { return wake; }
  bool read() {
    int cur = state;
    bool changed = cur != last_read;
    last_read = cur;
    if (++reads == inject_after_read) {
      state = inject.state;
      wake++;
    }
    return changed;
  }
  bool send() {
    log.push_back({now, last_read, ++packet});
    return true;
  }
  uint64_t now_us() { return now; }
  uint64_t interval_us() { return interval; }
  void sleep_us(uint64_t us) { advance_to(now + us); }
  bool can_wait() { return waitable; }
  void wait_wake(uint32_t expected, uint64_t timeout) {
    if (wake != expected) return;
    uint64_t deadline = now + timeout;
    for (size_t i = next_event; i < events.size(); i++) {
      if (events[i].t > deadline) break;
      if (events[i].t > now && events[i].wake) {
        advance_to(events[i].t);
        return;
      }
    }
    advance_to(deadline);
  }
};

// the loop as it was before: read, send, sleep one interval, whatever happened
static std::vector<Sent> legacy(Sim env) {
  while (env.alive()) {
    env.read();
    env.send();
    env.sleep_us(env.interval_us());
  }
  return env.log;
}

static std::vector<Sent> paced(Sim env, uint64_t hz = 250) {
  fakepad::run_paced_loop(env, Pacer(hz));
  return env.log;
}

static bool same(const std::vector<Sent> &a, const std::vector<Sent> &b) { return a == b; }

static uint64_t rnd_state = 12345;
static uint64_t rnd() {
  rnd_state = rnd_state * 6364136223846793005ULL + 1442695040888963407ULL;
  return rnd_state >> 33;
}

static void test_idle_is_quiet() {
  for (uint64_t interval : {1000, 4000}) {
    Sim env(2000000, interval);
    auto old = legacy(env), now = paced(env);
    uint64_t budget = 2 * 250 + fakepad::kHoldUs / interval + 2;
    CHECK(old.size() >= 2000000 / interval - 2, "legacy idle sends %zu at %llu us", old.size(), (unsigned long long)interval);
    CHECK(now.size() <= budget, "idle sent %zu reports in 2 s at interval %llu (budget %llu)", now.size(),
          (unsigned long long)interval, (unsigned long long)budget);
    CHECK(now.size() >= 400, "heartbeat stopped: %zu", now.size());
    // heartbeats are spaced exactly one heartbeat apart, bytes (state) unchanged, packet counter continuous
    for (size_t i = 1; i < now.size(); i++) {
      if (now[i].t > fakepad::kHoldUs + 8000) {
        CHECK(now[i].t - now[i - 1].t == std::max<uint64_t>(4000, interval), "gap %llu",
              (unsigned long long)(now[i].t - now[i - 1].t));
      }
      CHECK(now[i].packet == now[i - 1].packet + 1, "packet");
    }
  }
}

static void test_changing_input_is_identical_to_today() {
  for (uint64_t interval : {1000, 4000, 8000}) {
    // a new value every tick for one second
    Sim env(1000000, interval);
    for (uint64_t t = 0, i = 1; t < 1000000; t += interval, i++) env.events.push_back({t, (int)i, true});
    CHECK(same(legacy(env), paced(env)), "every-tick changes differ at interval %llu", (unsigned long long)interval);
    // events at arbitrary instants with gaps below the hold (a gyro every ~4 ms, fingers, sticks)
    for (int round = 0; round < 200; round++) {
      Sim e2(600000, interval);
      uint64_t t = rnd() % 3000;
      int v = 1;
      while (t < 600000) {
        e2.events.push_back({t, v++, true});
        t += 1 + rnd() % (fakepad::kHoldUs - 1);
      }
      CHECK(same(legacy(e2), paced(e2)), "random gaps below the hold differ (round %d, interval %llu)", round,
            (unsigned long long)interval);
    }
  }
}

static void test_first_change_after_idle_is_never_later_than_today() {
  for (uint64_t interval : {1000, 4000}) {
    for (int round = 0; round < 300; round++) {
      Sim e(3000000, interval);
      // changes spaced > hold + heartbeat apart so every one hits an idle loop
      uint64_t t = 500000 + rnd() % 200000;
      int v = 1;
      while (t < 2900000) {
        e.events.push_back({t, v++, true});
        t += 300000 + rnd() % 200000;
      }
      auto old = legacy(e), now = paced(e);
      for (const Event &ev : e.events) {
        auto first = [&](const std::vector<Sent> &s) {
          for (const Sent &x : s)
            if (x.state == ev.state) return x.t;
          return (uint64_t)-1;
        };
        uint64_t told = first(old), tnew = first(now);
        CHECK(tnew != (uint64_t)-1 && tnew <= told, "change %d at %llu: new %llu old %llu", ev.state,
              (unsigned long long)ev.t, (unsigned long long)tnew, (unsigned long long)told);
        CHECK(tnew == ev.t, "change %d at %llu answered at %llu", ev.state, (unsigned long long)ev.t,
              (unsigned long long)tnew);
      }
      // low latency (1 kHz) idles at the 250 Hz heartbeat; the 4 ms normal mode already is that rate: no change, no saving
      if (interval == 1000) CHECK(now.size() < old.size() / 2, "no saving: %zu vs %zu", now.size(), old.size());
      else CHECK(now.size() <= old.size() + e.events.size(), "normal mode sends more than one extra report per change: %zu vs %zu", now.size(), old.size());
    }
  }
}

static void test_a_write_between_the_read_and_the_wait_is_not_lost() {
  // idle loop; the app publishes right after the thread's state read, before it blocks
  for (int round = 0; round < 3000; round++) {
    Sim e(1500000, round % 2 ? 1000 : 4000);
    e.inject_after_read = 150 + rnd() % 200;  // well after the hold (100 reads at 1 ms): the loop is idle
    e.inject = {0, 7, true};
    fakepad::Pacer p(250);
    // run by hand to know the instant of the injection
    uint64_t injected_at = 0;
    long seen_reads = 0;
    while (e.alive()) {
      uint32_t word = e.wake_word();
      bool changed = e.read();
      if (e.reads == e.inject_after_read) injected_at = e.now;
      uint64_t now = e.now_us(), interval = e.interval_us();
      if (p.step(now, changed, interval)) {
        e.send();
        p.sent(e.now_us());
      }
      auto w = p.next_wait(e.now_us(), interval);
      if (w.futex) e.wait_wake(word, w.us);
      else e.sleep_us(w.us);
      seen_reads++;
    }
    uint64_t answered = (uint64_t)-1;
    for (const Sent &s : e.log)
      if (s.state == 7) {
        answered = s.t;
        break;
      }
    CHECK(injected_at && answered == injected_at, "round %d: injected %llu answered %llu", round,
          (unsigned long long)injected_at, (unsigned long long)answered);
  }
}

static void test_without_a_wake_word_it_is_the_old_loop() {
  for (uint64_t interval : {1000, 4000}) {
    Sim e(1000000, interval);
    e.waitable = false;
    e.events.push_back({123456, 3, false});
    CHECK(same(legacy(e), paced(e)), "no wake word must behave as before");
  }
}

static void test_heartbeat_is_never_faster_than_the_interval() {
  Pacer p(250);
  CHECK(p.heartbeat(8000) == 8000, "touch interval");
  CHECK(p.heartbeat(4000) == 4000, "deck interval");
  CHECK(p.heartbeat(1000) == 4000, "low latency idles at the heartbeat");
  Pacer slow(50);
  CHECK(slow.heartbeat(1000) == 20000, "50 Hz");
  Pacer off(0);
  Sim e(500000, 1000);
  fakepad::run_paced_loop(e, off);
  CHECK(e.log.size() == 500, "heartbeat 0 = always send, got %zu", e.log.size());
}


// (1) IMU/gyro streaming: a new sample every 2 ms / 4 ms / 4.3 ms (off the report grid) must give today's stream exactly
static void test_imu_streaming_keeps_the_old_rate_and_bytes() {
  for (uint64_t interval : {1000, 4000}) {
    for (uint64_t period : {2000, 4000, 4300, 9000}) {
      Sim e(2000000, interval);
      int v = 1;
      for (uint64_t t = 333; t < 2000000; t += period) e.events.push_back({t, v++, true});
      auto old = legacy(e), now = paced(e);
      CHECK(same(old, now), "IMU every %llu us at interval %llu: %zu vs %zu reports", (unsigned long long)period,
            (unsigned long long)interval, old.size(), now.size());
      // sensitivity of the test: a pacer without the hold (drop as soon as nothing changed) does differ at 1 kHz
      if (interval == 1000 && period >= 2000) {
        Sim m = e;
        fakepad::run_paced_loop(m, Pacer(250, 0 + 1));
        CHECK(!same(old, m.log), "mutant (no hold) still equals the old stream");
      }
    }
  }
}

// (2) a change landing in the middle of a heartbeat gap goes out at that instant, not at the next heartbeat
static void test_a_change_mid_heartbeat_is_answered_at_once() {
  int mid = 0;
  for (uint64_t interval : {1000, 4000}) {
    for (int round = 0; round < 400; round++) {
      Sim e(1500000, interval);
      uint64_t t = 400000 + 777 + rnd() % 4000;
      e.events.push_back({t, 5, true});
      auto now = paced(e);
      uint64_t before = 0, answered = (uint64_t)-1;
      for (const Sent &x : now) {
        if (x.t < t) before = x.t;
        if (x.state == 5 && answered == (uint64_t)-1) answered = x.t;
      }
      uint64_t phase = t - before;
      if (phase >= 1500 && phase <= 2500) mid++;
      CHECK(answered == t, "change at %llu (%llu into the gap) answered at %llu", (unsigned long long)t,
            (unsigned long long)phase, (unsigned long long)answered);
    }
  }
  CHECK(mid > 20, "only %d changes landed 1.5-2.5 ms into a heartbeat gap", mid);
}

// (3) ten minutes idle: no gap longer than the heartbeat, packet counter gapless, state bytes unchanged
static void test_ten_minutes_idle_has_no_gap_and_no_counter_hole() {
  for (uint64_t interval : {1000, 4000}) {
    Sim e(600ULL * 1000000, interval);
    e.events.push_back({50000, 9, true});  // one touch at the start so the hold is exercised too
    auto s = paced(e);
    uint64_t worst = 0;
    bool counters = true;
    for (size_t i = 1; i < s.size(); i++) {
      worst = std::max(worst, s[i].t - s[i - 1].t);
      counters = counters && s[i].packet == s[i - 1].packet + 1;
    }
    CHECK(worst <= 4000, "longest gap %llu us (heartbeat 4000)", (unsigned long long)worst);
    CHECK(counters, "packet counter hole");
    CHECK(s.back().state == 9 && s.back().t >= 600ULL * 1000000 - 4000, "stream ended at %llu", (unsigned long long)s.back().t);
    CHECK(s.size() >= 600 * 250 - 10 && s.size() <= 600 * 250 + 400, "%zu reports in 600 s", s.size());
  }
}

int main() {
  test_idle_is_quiet();
  test_changing_input_is_identical_to_today();
  test_first_change_after_idle_is_never_later_than_today();
  test_a_write_between_the_read_and_the_wait_is_not_lost();
  test_without_a_wake_word_it_is_the_old_loop();
  test_heartbeat_is_never_faster_than_the_interval();
  test_imu_streaming_keeps_the_old_rate_and_bytes();
  test_a_change_mid_heartbeat_is_answered_at_once();
  test_ten_minutes_idle_has_no_gap_and_no_counter_hole();
  printf("checks: %d passed, %d failed\n", g_checks - g_failed, g_failed);
  return g_failed ? 1 : 0;
}
