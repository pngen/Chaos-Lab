#include "chaoslab/digest.h"
#include "chaoslab/runtime_protocol.h"
#include "chaoslab/tcp.h"
#include "chaoslab/text.h"

#include <windows.h>
#include <io.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

using namespace chaoslab;

namespace {

struct Worker {
  std::uint64_t id{0};
  std::uint64_t boot{0};
  std::string name;
  int fd{-1};
  bool alive{false};
  std::mutex send_mtx;
};

struct CoordState {
  std::uint64_t epoch{1};
  std::uint64_t next_attempt{0};
  std::uint64_t next_gen{0};
  std::uint64_t next_dispatch{0};
  std::uint64_t cur_attempt{0};
  std::uint64_t cur_gen{0};
  std::uint64_t cur_dispatch{0};
  std::uint64_t cur_boot{0};
  std::uint64_t cur_worker{0};
  bool has_submitted{false};
  std::string state_file;
  std::map<std::uint64_t, Worker> workers;
  std::map<int, std::uint64_t> fd_to_worker;
  std::set<std::string> committed;
  std::map<std::string, std::string> sig_result;
  bool shutting_down{false};
  std::set<int> open_fds;
};

CoordState g_state;
std::mutex g_mtx;
std::atomic<int> g_listener{-1};

// Parses a decimal u64 field. Malformed input is rejected instead of throwing
// (std::stoull threw and terminated the coordinator).
bool parse_u64(const std::string& s, std::uint64_t& out) {
  if (s.empty()) return false;
  std::uint64_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    const std::uint64_t d = static_cast<std::uint64_t>(c - '0');
    if (v > (std::numeric_limits<std::uint64_t>::max() - d) / 10) return false;
    v = v * 10 + d;
  }
  out = v;
  return true;
}

std::string authority_text_locked() {
  return "epoch=" + std::to_string(g_state.epoch) +
         ";attempt=" + std::to_string(g_state.cur_attempt) +
         ";gen=" + std::to_string(g_state.cur_gen) +
         ";dispatch=" + std::to_string(g_state.cur_dispatch) +
         ";boot=" + std::to_string(g_state.cur_boot) +
         ";worker=" + std::to_string(g_state.cur_worker);
}

void report(const char* tag, const std::string& detail) {
  printf("%s|%s\n", tag, detail.c_str());
  fflush(stdout);
}

std::string state_checksum(const std::string& body) { return "sha256=" + Digest256::sha256(body).hex(); }

// Persists the current authority to the --state-file (with g_mtx held). It is
// written to a temporary file, brought to the disk, and then replaces the state
// file (std::rename cannot replace an existing file on Windows). Without a state
// file there is nothing to do.
bool save_state_locked() {
  if (g_state.state_file.empty()) return true;
  std::string s = authority_text_locked();
  s += "\ncommitted=" + std::to_string(g_state.committed.size());
  s += "\n" + state_checksum(s);
  std::string tmp = g_state.state_file + ".tmp";
  FILE* f = nullptr;
  if (fopen_s(&f, tmp.c_str(), "wb") != 0 || !f) return false;
  bool ok = std::fwrite(s.data(), 1, s.size(), f) == s.size() && std::fflush(f) == 0 && _commit(_fileno(f)) == 0;
  ok = std::fclose(f) == 0 && ok;
  // Somebody who is reading the previous file delays its replacement.
  for (int attempt = 0; ok; ++attempt) {
    std::error_code ec;
    std::filesystem::rename(tmp, g_state.state_file, ec);
    if (!ec) return true;
    ok = attempt < 200 && (ec.value() == ERROR_SHARING_VIOLATION || ec.value() == ERROR_ACCESS_DENIED);
    if (ok) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  std::remove(tmp.c_str());
  return false;
}

// Restores authority from a previous incarnation's --state-file (with g_mtx
// held): this coordinator runs at a newer epoch and continues the attempt,
// generation and dispatch counters, so nothing issued before the restart can
// be current again. Returns false for a file that is damaged: starting without
// it would hand out authority that has been used before.
bool load_state_locked() {
  if (g_state.state_file.empty()) return true;
  std::error_code ec;
  if (!std::filesystem::exists(g_state.state_file, ec) && !ec) return true;
  std::ifstream in(g_state.state_file, std::ios::binary);
  if (!in) return false;
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const std::vector<std::string> lines = split(text, '\n');
  std::uint64_t committed = 0;
  // The checksum line was added later; files without it end after "committed".
  if (lines.size() != 2 && lines.size() != 3) return false;
  if (!starts_with(lines[1], "committed=") || !parse_u64(lines[1].substr(10), committed)) return false;
  if (lines.size() == 3 && lines[2] != state_checksum(lines[0] + "\n" + lines[1])) return false;
  const char* keys[6] = {"epoch", "attempt", "gen", "dispatch", "boot", "worker"};
  std::uint64_t v[6] = {0};
  const std::vector<std::string> fields = split(lines[0], ';');
  if (fields.size() != 6) return false;
  for (std::size_t i = 0; i < 6; ++i) {
    const std::string prefix = std::string(keys[i]) + "=";
    if (!starts_with(fields[i], prefix) || !parse_u64(fields[i].substr(prefix.size()), v[i])) return false;
  }
  if (v[0] == 0) return false;
  g_state.epoch = std::max(g_state.epoch, v[0] + 1);
  g_state.next_attempt = std::max(g_state.next_attempt, v[1]);
  g_state.next_gen = std::max(g_state.next_gen, v[2]);
  g_state.next_dispatch = std::max(g_state.next_dispatch, v[3]);
  return true;
}

bool current_authority(std::uint64_t epoch, std::uint64_t boot, std::uint64_t attempt,
                       std::uint64_t gen, std::uint64_t dispatch) {
  return g_state.has_submitted && epoch == g_state.epoch && boot == g_state.cur_boot &&
         attempt == g_state.cur_attempt && gen == g_state.cur_gen && dispatch == g_state.cur_dispatch;
}

void handle_register(const std::string& payload, int fd) {
  auto parts = split(payload, '|');
  std::uint64_t id = 0, boot = 0;
  if (parts.size() != 3 || !parse_u64(parts[1], id) || !parse_u64(parts[2], boot)) {
    report("REJECTED", "malformed_registration");
    proto::send_frame(fd, proto::MsgType::COMPLETE_REJECTED, "malformed");
    return;
  }
  std::uint64_t epoch;
  bool fresh = false;
  bool stale = false;
  bool other = false;
  {
    std::lock_guard<std::mutex> lk(g_mtx);
    const auto mine = g_state.fd_to_worker.find(fd);
    other = mine != g_state.fd_to_worker.end() && mine->second != id;
    auto& w = g_state.workers[other ? mine->second : id];
    if (other) {
      // A connection speaks for one worker: the loss of the one it registered
      // first would go unnoticed.
    } else if (boot < w.boot) {
      // An older boot (a replayed registration) never takes the worker back
      // from its current boot.
      stale = true;
    } else {
      fresh = (w.fd < 0) || (w.boot != boot);
      // The worker's previous connection no longer speaks for it, so its
      // later close must not mark the worker dead.
      auto old = g_state.fd_to_worker.find(w.fd);
      if (w.fd != fd && old != g_state.fd_to_worker.end() && old->second == id) g_state.fd_to_worker.erase(old);
      w.id = id; w.boot = boot; w.name = parts[0]; w.fd = fd; w.alive = true;
      g_state.fd_to_worker[fd] = id;
    }
    epoch = g_state.epoch;
  }
  if (other) {
    report("REJECTED", "connection_has_a_worker");
    proto::send_frame(fd, proto::MsgType::COMPLETE_REJECTED, "connection_has_a_worker");
    return;
  }
  if (stale) {
    report("REJECTED", "stale_registration");
    proto::send_frame(fd, proto::MsgType::COMPLETE_REJECTED, "stale_boot");
    return;
  }
  if (fresh) report("BOOT", "worker=" + std::to_string(id) + ";boot=" + std::to_string(boot) + ";fresh=1");
  proto::send_frame(fd, proto::MsgType::REGISTERED, std::to_string(epoch));
}

void handle_complete(const std::string& payload, int fd) {
  auto parts = split(payload, '|');
  std::uint64_t req_epoch = 0, req_attempt = 0, req_gen = 0, req_dispatch = 0, req_worker = 0, req_boot = 0;
  if (parts.size() != 7 || !parse_u64(parts[0], req_epoch) || !parse_u64(parts[1], req_attempt) ||
      !parse_u64(parts[2], req_gen) || !parse_u64(parts[3], req_dispatch) ||
      !parse_u64(parts[4], req_worker) || !parse_u64(parts[5], req_boot)) {
    report("REJECTED", "malformed_complete");
    proto::send_frame(fd, proto::MsgType::COMPLETE_REJECTED, "malformed");
    return;
  }
  std::string result = parts[6];

  std::string reject = "";
  {
    std::lock_guard<std::mutex> lk(g_mtx);
    const auto w = g_state.workers.find(g_state.cur_worker);
    // The attempt ends with the boot it was dispatched to: once the worker has
    // registered again, its earlier incarnation has no authority left.
    const bool superseded = w != g_state.workers.end() && w->second.boot != g_state.cur_boot;
    if (req_epoch != g_state.epoch) reject = "stale_epoch";
    else if (!g_state.has_submitted) reject = "not_current_authority";
    else if (req_worker != g_state.cur_worker) reject = "wrong_worker";
    else if (req_boot != g_state.cur_boot || superseded) reject = "stale_boot";
    else if (req_attempt != g_state.cur_attempt) reject = "stale_attempt";
    else if (req_gen != g_state.cur_gen) reject = "stale_generation";
    else if (req_dispatch != g_state.cur_dispatch) reject = "stale_dispatch";
    else if (!current_authority(req_epoch, req_boot, req_attempt, req_gen, req_dispatch)) reject = "not_current_authority";

    std::string sig = std::to_string(req_epoch) + ":" + std::to_string(req_attempt) + ":" +
                      std::to_string(req_gen) + ":" + std::to_string(req_dispatch) + ":" +
                      std::to_string(req_worker) + ":" + std::to_string(req_boot);
    if (reject.empty() && g_state.committed.count(sig)) {
      bool conflict = g_state.sig_result[sig] != result;
      reject = conflict ? "conflicting_duplicate" : "duplicate_current_completion";
    }
    if (reject.empty()) {
      g_state.committed.insert(sig);
      if (save_state_locked()) {
        g_state.sig_result[sig] = result;
        // has_submitted stays true so a repeat of the current authority is
        // detected as a duplicate/conflict rather than "not_current_authority".
        report("ACCEPTED", "epoch=" + std::to_string(g_state.epoch) + ";attempt=" + std::to_string(g_state.cur_attempt) +
                           ";gen=" + std::to_string(g_state.cur_gen) + ";dispatch=" + std::to_string(g_state.cur_dispatch) +
                           ";result=" + result);
      } else {
        g_state.committed.erase(sig);
        reject = "state_not_persisted";
      }
    }
  }
  // Answer without the lock: a peer that does not read must not stop the others.
  if (!reject.empty()) {
    report("REJECTED", reject);
    proto::send_frame(fd, proto::MsgType::COMPLETE_REJECTED, reject);
    return;
  }
  proto::send_frame(fd, proto::MsgType::COMPLETE_ACK, "committed");
}

void handle_submit(const std::string& payload, int fd) {
  auto parts = split(payload, '|');
  std::uint64_t target_worker = 0;
  if (parts.size() != 2 || !parse_u64(parts[0], target_worker)) {
    proto::send_frame(fd, proto::MsgType::COMPLETE_REJECTED, "bad_submit");
    return;
  }
  std::string work = parts[1];

  int worker_fd = -1;
  std::mutex* wm = nullptr;
  std::string authority;
  std::uint64_t attempt = 0;
  const char* refusal = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_state.workers.find(target_worker);
    if (it == g_state.workers.end() || !it->second.alive) {
      refusal = "worker_not_alive";
    } else {
    g_state.next_attempt += 1;
    g_state.next_gen += 1;
    g_state.next_dispatch += 1;
    g_state.cur_attempt = g_state.next_attempt;
    g_state.cur_gen = g_state.next_gen;
    g_state.cur_dispatch = g_state.next_dispatch;
    g_state.cur_boot = it->second.boot;
    g_state.cur_worker = target_worker;
    g_state.has_submitted = true;
    attempt = g_state.cur_attempt;
    // Authority a restart would not know about must not be handed out.
    if (!save_state_locked()) { g_state.has_submitted = false; refusal = "state_not_persisted"; }
    worker_fd = it->second.fd;
    wm = &it->second.send_mtx;
    // Read the authority just assigned while still holding the lock.
    authority = std::to_string(g_state.epoch) + "|" + std::to_string(g_state.cur_attempt) + "|" +
                std::to_string(g_state.cur_gen) + "|" + std::to_string(g_state.cur_dispatch);
    }
  }
  if (!refusal) {
    std::string dispatch_payload = authority + "|" + work;
    // The worker's socket is closed under its send lock only, so it cannot be
    // closed (and its number reused) between this check and the send.
    std::lock_guard<std::mutex> send_lock(*wm);
    bool connected = false;
    {
      std::lock_guard<std::mutex> lk(g_mtx);
      const Worker& w = g_state.workers[target_worker];
      connected = w.alive && w.fd == worker_fd;
    }
    if (!connected || proto::send_frame(worker_fd, proto::MsgType::DISPATCH, dispatch_payload).failed()) {
      // Nobody runs this attempt, so nobody may complete it.
      std::lock_guard<std::mutex> lk(g_mtx);
      if (g_state.cur_attempt == attempt) g_state.has_submitted = false;
      refusal = "dispatch_failed";
    }
  }
  if (refusal) {
    report("REJECTED", refusal);
    proto::send_frame(fd, proto::MsgType::COMPLETE_REJECTED, refusal);
    return;
  }
  proto::send_frame(fd, proto::MsgType::SUBMIT_RESPONSE, authority);
}

void handle_get_state(int fd) {
  std::string s;
  {
    std::lock_guard<std::mutex> lk(g_mtx);
    s = authority_text_locked();
    s += "\ncommitted=" + std::to_string(g_state.committed.size());
    s += "\nworkers=" + std::to_string(g_state.workers.size());
  }
  proto::send_frame(fd, proto::MsgType::STATE, s);
}

void connection_thread(int fd) {
  bool running = true;
  while (running) {
    std::uint32_t type = 0;
    std::string payload;
    Status s = proto::recv_frame(fd, type, payload);
    if (s.failed()) break;
    switch (type) {
      case proto::MsgType::REGISTER: handle_register(payload, fd); break;
      case proto::MsgType::SUBMIT: handle_submit(payload, fd); break;
      case proto::MsgType::COMPLETE: handle_complete(payload, fd); break;
      case proto::MsgType::GET_STATE: handle_get_state(fd); break;
      case proto::MsgType::WORK_STARTED: report("WORK_STARTED", payload); break;
      case proto::MsgType::PING: proto::send_frame(fd, proto::MsgType::PONG, "pong"); break;
      case proto::MsgType::SHUTDOWN:
        { std::lock_guard<std::mutex> lk(g_mtx); g_state.shutting_down = true; }
        proto::send_frame(fd, proto::MsgType::PONG, "bye");
        // Wakes the accept loop, which ends the other connections.
        { int listener = g_listener.exchange(-1); tcp_close(listener); }
        running = false;
        break;
      default: break;
    }
  }
  std::mutex* sending = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_state.fd_to_worker.find(fd);
    if (it != g_state.fd_to_worker.end()) {
      auto wit = g_state.workers.find(it->second);
      // Only the worker's current connection speaks for it.
      if (wit != g_state.workers.end() && wit->second.fd == fd) {
        wit->second.alive = false;
        sending = &wit->second.send_mtx;
        report("DEAD", "worker=" + std::to_string(it->second) + ";boot=" + std::to_string(wit->second.boot));
      }
      g_state.fd_to_worker.erase(it);
    }
  }
  std::unique_lock<std::mutex> send_lock;
  if (sending) send_lock = std::unique_lock<std::mutex>(*sending);
  std::lock_guard<std::mutex> lk(g_mtx);
  g_state.open_fds.erase(fd);
  tcp_close(fd);
}

} // namespace

int main(int argc, char** argv) {
  std::uint16_t port = 0;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--port" && i + 1 < argc) port = static_cast<std::uint16_t>(std::atoi(argv[++i]));
    else if (a == "--state-file" && i + 1 < argc) { std::lock_guard<std::mutex> lk(g_mtx); g_state.state_file = argv[++i]; }
    else if (a == "--epoch" && i + 1 < argc) { std::lock_guard<std::mutex> lk(g_mtx); if (!parse_u64(argv[++i], g_state.epoch) || g_state.epoch == 0) { printf("ERR|epoch\n"); return 2; } }
  }
  {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (!load_state_locked()) { printf("ERR|state_damaged\n"); return 4; }
    // This incarnation's epoch is taken before any work.
    if (!save_state_locked()) { printf("ERR|state_not_writable\n"); return 4; }
  }
  if (tcp_init().failed()) { printf("ERR|tcp_init\n"); return 2; }
  int srv = -1; std::uint16_t bound = 0;
  if (tcp_listen(port, srv, bound).failed()) { printf("ERR|listen\n"); return 3; }
  printf("LISTEN|port=%u\n", (unsigned)bound); fflush(stdout);

  g_listener.store(srv);
  struct Connection {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
  };
  std::vector<Connection> connections;
  while (true) {
    int fd = -1; TcpEndpoint peer;
    Status as = tcp_accept(srv, fd, peer);
    {
      std::lock_guard<std::mutex> lk(g_mtx);
      if (g_state.shutting_down) { tcp_close(fd); break; }
      if (as.okay()) g_state.open_fds.insert(fd);
    }
    if (as.failed()) {  // a connection that was reset before it was accepted
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      continue;
    }
    auto done = std::make_shared<std::atomic<bool>>(false);
    connections.push_back({std::thread([fd, done] { connection_thread(fd); done->store(true); }), done});
    // Reap connections that have finished, without waiting for live ones:
    // joining them all (and leaving the accept loop) once 65 had been
    // accepted stopped the coordinator.
    for (auto it = connections.begin(); it != connections.end();) {
      if (it->done->load()) {
        it->thread.join();
        it = connections.erase(it);
      } else {
        ++it;
      }
    }
  }
  {
    std::lock_guard<std::mutex> lk(g_mtx);
    for (int fd : g_state.open_fds) tcp_interrupt(fd);
  }
  for (auto& c : connections) c.thread.join();
  tcp_shutdown();
  return 0;
}
