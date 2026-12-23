// Regression tests against the target coordinator process, driven over its
// framed TCP protocol. The tests only connect; they never listen.
// Copyright 2026 Summon Software Labs. SPDX-License-Identifier: Apache-2.0
#include "test_harness.h"
#include "chaoslab/process.h"
#include "chaoslab/runtime_protocol.h"
#include "chaoslab/tcp.h"

#include <winsock2.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>
#include <vector>
using namespace chaoslab;

namespace {

std::string coordinator_exe() {
  std::string exe = "target_coordinator.exe";
  char* v = nullptr;
  std::size_t n = 0;
  if (_dupenv_s(&v, &n, "CHAOSLAB_TARGET_COORDINATOR") == 0 && v) {
    exe = v;
    std::free(v);
  }
  return exe;
}

// A target coordinator process on an ephemeral port.
struct Coordinator {
  Process proc;
  std::string out;
  std::uint16_t port = 0;

  bool start(const std::vector<std::string>& extra = {}) {
    std::vector<std::string> args = {"--port", "0"};
    args.insert(args.end(), extra.begin(), extra.end());
    if (Process::launch(coordinator_exe(), args, "", {}, proc).failed()) return false;
    const std::string needle = "LISTEN|port=";
    while (port == 0) {
      out += proc.read_stdout();
      const std::size_t pos = out.find(needle);
      if (pos != std::string::npos) {
        port = static_cast<std::uint16_t>(std::atoi(out.c_str() + pos + needle.size()));
        break;
      }
      if (!proc.alive()) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return port != 0;
  }
  // Keeps the coordinator's stdout pipe from filling up.
  void drain() { out += proc.read_stdout(); }
  void kill() {
    if (proc.valid()) {
      proc.terminate(false);
      proc.wait(INFINITE);
      proc.close();
    }
  }
  ~Coordinator() { kill(); }
};

int connect_to(std::uint16_t port) {
  int fd = -1;
  EXPECT_TRUE(tcp_connect("127.0.0.1", port, fd).okay());
  return fd;
}

bool request(int fd, std::uint32_t type, const std::string& payload, std::uint32_t& rtype,
             std::string& rpayload) {
  if (proto::send_frame(fd, type, payload).failed()) return false;
  return proto::recv_frame(fd, rtype, rpayload).okay();
}

// Half-closes fd and reads until the coordinator closes its end: by then it
// has finished handling this connection's close.
void close_and_drain(int& fd) {
  ::shutdown(static_cast<SOCKET>(fd), SD_SEND);
  std::uint32_t t = 0;
  std::string p;
  while (proto::recv_frame(fd, t, p).okay()) {
  }
  tcp_close(fd);
}

struct Authority {
  std::uint64_t epoch = 0, attempt = 0, gen = 0, dispatch = 0;
};

bool parse_authority(const std::string& s, Authority& a) {
  std::uint64_t v[4] = {0, 0, 0, 0};
  std::size_t start = 0;
  for (int i = 0; i < 4; ++i) {
    const std::size_t bar = s.find('|', start);
    const std::string part = s.substr(start, bar == std::string::npos ? std::string::npos : bar - start);
    if (part.empty()) return false;
    v[i] = std::strtoull(part.c_str(), nullptr, 10);
    if (bar == std::string::npos && i < 3) return false;
    start = bar + 1;
  }
  a.epoch = v[0];
  a.attempt = v[1];
  a.gen = v[2];
  a.dispatch = v[3];
  return true;
}

std::string complete_payload(const Authority& a, std::uint64_t worker, std::uint64_t boot,
                             const std::string& result) {
  return std::to_string(a.epoch) + "|" + std::to_string(a.attempt) + "|" + std::to_string(a.gen) + "|" +
         std::to_string(a.dispatch) + "|" + std::to_string(worker) + "|" + std::to_string(boot) + "|" + result;
}

} // namespace

// A worker that re-registered with a fresh boot on a new connection was marked
// dead when its superseded old connection closed afterwards.
TEST(regression_superseded_connection_close_keeps_worker) {
  EXPECT_TRUE(tcp_init().okay());
  {
    Coordinator c;
    EXPECT_TRUE(c.start());
    int old_conn = connect_to(c.port);
    int new_conn = connect_to(c.port);
    int ctl = connect_to(c.port);
    std::uint32_t t = 0;
    std::string p;
    EXPECT_TRUE(request(old_conn, proto::REGISTER, "A|1|100", t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::REGISTERED));
    EXPECT_TRUE(request(new_conn, proto::REGISTER, "A|1|101", t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::REGISTERED));
    close_and_drain(old_conn);
    EXPECT_TRUE(request(ctl, proto::SUBMIT, "1|op", t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::SUBMIT_RESPONSE));
    if (t == proto::SUBMIT_RESPONSE) {
      EXPECT_TRUE(proto::recv_frame(new_conn, t, p).okay());
      EXPECT_EQ(t, static_cast<std::uint32_t>(proto::DISPATCH));
    }
    c.drain();
    tcp_close(new_conn);
    tcp_close(ctl);
  }
  tcp_shutdown();
}

// The accept loop joined every connection thread once it had accepted its 65th
// connection and then stopped accepting: the coordinator exited.
TEST(regression_coordinator_serves_beyond_64_connections) {
  EXPECT_TRUE(tcp_init().okay());
  {
    Coordinator c;
    EXPECT_TRUE(c.start());
    bool all_served = true;
    for (int i = 0; i < 70 && all_served; ++i) {
      int fd = -1;
      if (tcp_connect("127.0.0.1", c.port, fd).failed()) {
        all_served = false;
        break;
      }
      std::uint32_t t = 0;
      std::string p;
      all_served = request(fd, proto::GET_STATE, "", t, p) && t == proto::STATE;
      close_and_drain(fd);
    }
    EXPECT_TRUE(all_served);
    EXPECT_TRUE(c.proc.alive());
  }
  tcp_shutdown();
}

// A replayed registration of an older boot took the worker back from its
// current boot, so the old boot's completions were accepted.
TEST(regression_stale_boot_registration_rejected) {
  EXPECT_TRUE(tcp_init().okay());
  {
    Coordinator c;
    EXPECT_TRUE(c.start());
    int fresh = connect_to(c.port);
    int stale = connect_to(c.port);
    int ctl = connect_to(c.port);
    std::uint32_t t = 0;
    std::string p;
    EXPECT_TRUE(request(fresh, proto::REGISTER, "A|1|101", t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::REGISTERED));
    EXPECT_TRUE(request(stale, proto::REGISTER, "A|1|100", t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::COMPLETE_REJECTED));
    EXPECT_TRUE(request(ctl, proto::SUBMIT, "1|op", t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::SUBMIT_RESPONSE));
    Authority a;
    EXPECT_TRUE(parse_authority(p, a));
    EXPECT_TRUE(request(ctl, proto::COMPLETE, complete_payload(a, 1, 100, "old"), t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::COMPLETE_REJECTED));
    EXPECT_TRUE(request(ctl, proto::COMPLETE, complete_payload(a, 1, 101, "new"), t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::COMPLETE_ACK));
    c.drain();
    tcp_close(fresh);
    tcp_close(stale);
    tcp_close(ctl);
  }
  tcp_shutdown();
}

// Numeric fields were parsed with std::stoull, so a non-numeric field threw
// and terminated the coordinator.
TEST(regression_malformed_numbers_rejected_without_crash) {
  EXPECT_TRUE(tcp_init().okay());
  {
    Coordinator c;
    EXPECT_TRUE(c.start());
    int ctl = connect_to(c.port);
    std::uint32_t t = 0;
    std::string p;
    EXPECT_TRUE(request(ctl, proto::COMPLETE, "x|1|1|1|1|1|r", t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::COMPLETE_REJECTED));
    EXPECT_TRUE(request(ctl, proto::SUBMIT, "x|op", t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::COMPLETE_REJECTED));
    int reg = connect_to(c.port);
    proto::send_frame(reg, proto::REGISTER, "A|x|1");
    close_and_drain(reg);
    int probe = connect_to(c.port);
    EXPECT_TRUE(request(probe, proto::GET_STATE, "", t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::STATE));
    EXPECT_TRUE(c.proc.alive());
    c.drain();
    tcp_close(ctl);
    tcp_close(probe);
  }
  tcp_shutdown();
}

// The coordinator never wrote its --state-file and restarted with the same
// epoch and authority counters, so a completion from before the restart was
// accepted as the new attempt's result when the worker kept its boot.
TEST(regression_restart_from_state_file_advances_authority) {
  EXPECT_TRUE(tcp_init().okay());
  const std::string state = "test_targets_recovery_" + std::to_string(GetCurrentProcessId()) + ".state";
  std::remove(state.c_str());
  std::remove((state + ".tmp").c_str());
  Authority before;
  {
    Coordinator c;
    EXPECT_TRUE(c.start({"--state-file", state}));
    int w = connect_to(c.port);
    int ctl = connect_to(c.port);
    std::uint32_t t = 0;
    std::string p;
    EXPECT_TRUE(request(w, proto::REGISTER, "A|1|400", t, p));
    EXPECT_TRUE(request(ctl, proto::SUBMIT, "1|op", t, p));
    EXPECT_TRUE(parse_authority(p, before));
    EXPECT_TRUE(request(ctl, proto::COMPLETE, complete_payload(before, 1, 400, "r1"), t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::COMPLETE_ACK));
    c.drain();
    tcp_close(w);
    tcp_close(ctl);
    c.kill();  // dies without a clean shutdown
  }
  {
    Coordinator c;
    EXPECT_TRUE(c.start({"--state-file", state}));
    int w = connect_to(c.port);
    int ctl = connect_to(c.port);
    std::uint32_t t = 0;
    std::string p;
    EXPECT_TRUE(request(w, proto::REGISTER, "A|1|400", t, p));  // same boot reconnects
    EXPECT_TRUE(request(ctl, proto::GET_STATE, "", t, p));
    const std::size_t e = p.find("epoch=");
    const std::uint64_t epoch = e == std::string::npos ? 0 : std::strtoull(p.c_str() + e + 6, nullptr, 10);
    EXPECT_GT(epoch, before.epoch);
    EXPECT_TRUE(request(ctl, proto::SUBMIT, "1|op2", t, p));
    Authority after;
    EXPECT_TRUE(parse_authority(p, after));
    EXPECT_GT(after.epoch, before.epoch);
    EXPECT_GT(after.attempt, before.attempt);
    EXPECT_GT(after.gen, before.gen);
    EXPECT_GT(after.dispatch, before.dispatch);
    EXPECT_TRUE(request(ctl, proto::COMPLETE, complete_payload(before, 1, 400, "r1"), t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::COMPLETE_REJECTED));
    c.drain();
    tcp_close(w);
    tcp_close(ctl);
  }
  std::remove(state.c_str());
  std::remove((state + ".tmp").c_str());
  tcp_shutdown();
}
// The worker of a completion was not checked: under another worker's id the
// same attempt was committed a second time.
TEST(regression_attempt_commits_once) {
  EXPECT_TRUE(tcp_init().okay());
  {
    Coordinator c;
    EXPECT_TRUE(c.start());
    int w = connect_to(c.port);
    int ctl = connect_to(c.port);
    std::uint32_t t = 0;
    std::string p;
    EXPECT_TRUE(request(w, proto::REGISTER, "A|1|100", t, p));
    EXPECT_TRUE(request(ctl, proto::SUBMIT, "1|op", t, p));
    Authority a;
    EXPECT_TRUE(parse_authority(p, a));
    EXPECT_TRUE(request(ctl, proto::COMPLETE, complete_payload(a, 1, 100, "r"), t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::COMPLETE_ACK));
    EXPECT_TRUE(request(ctl, proto::COMPLETE, complete_payload(a, 2, 100, "r"), t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::COMPLETE_REJECTED));
    EXPECT_TRUE(request(ctl, proto::GET_STATE, "", t, p));
    EXPECT_TRUE(p.find("committed=1\n") != std::string::npos);
    tcp_close(w);
    tcp_close(ctl);
  }
  tcp_shutdown();
}

// After a worker had registered with a fresh boot, a completion of its earlier
// incarnation was still accepted.
TEST(regression_superseded_boot_cannot_complete) {
  EXPECT_TRUE(tcp_init().okay());
  {
    Coordinator c;
    EXPECT_TRUE(c.start());
    int old_boot = connect_to(c.port);
    int new_boot = connect_to(c.port);
    std::uint32_t t = 0;
    std::string p;
    int ctl = connect_to(c.port);
    EXPECT_TRUE(request(old_boot, proto::REGISTER, "A|1|100", t, p));
    EXPECT_TRUE(request(ctl, proto::SUBMIT, "1|op", t, p));
    Authority a;
    EXPECT_TRUE(parse_authority(p, a));
    EXPECT_TRUE(request(new_boot, proto::REGISTER, "A|1|101", t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::REGISTERED));
    EXPECT_TRUE(request(ctl, proto::COMPLETE, complete_payload(a, 1, 100, "late"), t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::COMPLETE_REJECTED));
    EXPECT_EQ(p, std::string("stale_boot"));
    tcp_close(old_boot);
    tcp_close(new_boot);
    tcp_close(ctl);
  }
  tcp_shutdown();
}

// A connection could register a second worker (the loss of the first one then
// went unnoticed), and a malformed registration got no answer at all.
TEST(regression_registration_is_answered_and_single) {
  EXPECT_TRUE(tcp_init().okay());
  {
    Coordinator c;
    EXPECT_TRUE(c.start());
    int w = connect_to(c.port);
    int bad = connect_to(c.port);
    std::uint32_t t = 0;
    std::string p;
    EXPECT_TRUE(request(w, proto::REGISTER, "A|1|100", t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::REGISTERED));
    EXPECT_TRUE(request(w, proto::REGISTER, "B|2|200", t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::COMPLETE_REJECTED));
    EXPECT_TRUE(request(bad, proto::REGISTER, "A|x|1", t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::COMPLETE_REJECTED));
    tcp_close(w);
    tcp_close(bad);
  }
  tcp_shutdown();
}

// SHUTDOWN was acknowledged, but the coordinator went on running.
TEST(regression_coordinator_shuts_down_when_asked) {
  EXPECT_TRUE(tcp_init().okay());
  {
    Coordinator c;
    EXPECT_TRUE(c.start());
    int w = connect_to(c.port);  // an idle worker must not hold it up
    int ctl = connect_to(c.port);
    std::uint32_t t = 0;
    std::string p;
    EXPECT_TRUE(request(w, proto::REGISTER, "A|1|100", t, p));
    EXPECT_TRUE(request(ctl, proto::SHUTDOWN, "", t, p));
    EXPECT_EQ(t, static_cast<std::uint32_t>(proto::PONG));
    EXPECT_TRUE(c.proc.wait(INFINITE).okay());
    EXPECT_EQ(c.proc.exit_code(), 0);
    tcp_close(w);
    tcp_close(ctl);
  }
  tcp_shutdown();
}

// A damaged state file was read as far as it went, or ignored: the coordinator
// started again with authority it had already handed out.
TEST(regression_damaged_state_is_refused) {
  const std::string state = "test_targets_damaged_" + std::to_string(GetCurrentProcessId()) + ".state";
  const std::string good = "epoch=15;attempt=12;gen=12;dispatch=12;boot=4;worker=1\ncommitted=11";
  auto started = [&](const std::string& content) {
    { std::ofstream(state, std::ios::binary) << content; }
    Coordinator c;
    return c.start({"--state-file", state});
  };
  EXPECT_TRUE(tcp_init().okay());
  EXPECT_TRUE(started(good));  // written before the checksum was added
  EXPECT_FALSE(started("epoch=1"));
  EXPECT_FALSE(started(good.substr(0, 20)));
  EXPECT_FALSE(started("epoch=x" + good.substr(8)));
  EXPECT_FALSE(started(good + "\nsha256=0000"));
  std::remove(state.c_str());
  std::remove((state + ".tmp").c_str());
  tcp_shutdown();
}
RUN_ALL
