#include "chaoslab/transport.h"

#include "chaoslab/tcp.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

namespace chaoslab {

std::vector<std::uint8_t> Frame::encode() const {
  std::vector<std::uint8_t> out;
  out.reserve(HEADER + payload.size());
  auto put32 = [&](std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xff));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xff));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xff));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xff));
  };
  put32(MAGIC);
  put32(type);
  put32(static_cast<std::uint32_t>(payload.size()));
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

bool Frame::decode_header(const std::uint8_t* src, std::size_t n, std::uint32_t& type, std::uint32_t& len) {
  if (n < HEADER) return false;
  auto get32 = [&](std::size_t off) {
    return static_cast<std::uint32_t>(src[off]) |
           (static_cast<std::uint32_t>(src[off + 1]) << 8) |
           (static_cast<std::uint32_t>(src[off + 2]) << 16) |
           (static_cast<std::uint32_t>(src[off + 3]) << 24);
  };
  if (get32(0) != MAGIC) return false;
  type = get32(4);
  len = get32(8);
  return true;
}

bool Frame::decode(const std::uint8_t* src, std::size_t n, Frame& out, std::size_t& consumed) {
  consumed = 0;
  if (n < HEADER) return false;
  auto get32 = [&](std::size_t off) {
    return static_cast<std::uint32_t>(src[off]) |
           (static_cast<std::uint32_t>(src[off + 1]) << 8) |
           (static_cast<std::uint32_t>(src[off + 2]) << 16) |
           (static_cast<std::uint32_t>(src[off + 3]) << 24);
  };
  if (get32(0) != MAGIC) return false;
  out.type = get32(4);
  std::uint32_t len = get32(8);
  if (n < HEADER + len) return false;
  out.payload.assign(src + HEADER, src + HEADER + len);
  consumed = HEADER + len;
  return true;
}

const char* direction_name(Direction d) noexcept {
  return d == Direction::C2S ? "c2s" : "s2c";
}

const char* transport_fault_name(TransportFaultKind k) noexcept {
  switch (k) {
    case TransportFaultKind::TF_DROP: return "drop";
    case TransportFaultKind::TF_DUPLICATE: return "duplicate";
    case TransportFaultKind::TF_TRUNCATE: return "truncate";
    case TransportFaultKind::TF_CORRUPT: return "corrupt";
    case TransportFaultKind::TF_REORDER: return "reorder";
    case TransportFaultKind::TF_DELAY: return "delay";
    case TransportFaultKind::TF_HALF_CLOSE: return "half_close";
    case TransportFaultKind::TF_CLOSE: return "close";
  }
  return "unknown";
}

FaultyTransport::~FaultyTransport() { stop(); }

Status FaultyTransport::start(std::uint16_t listen_port, const std::string& target_host, std::uint16_t target_port) {
  if (running_.load()) return Status::error(StatusCode::already_exists, "transport already running");
  target_host_ = target_host;
  target_port_ = target_port;
  std::uint16_t bound = 0;
  int fd = -1;
  Status s = tcp_listen(listen_port, fd, bound);
  if (s.failed()) return s;
  server_fd_.store(fd);
  listen_port_ = bound;
  running_.store(true);
  accept_thread_ = std::thread([this] { accept_loop(); });
  return Status::ok();
}

void FaultyTransport::stop() noexcept {
  bool was = running_.exchange(false);
  int fd = server_fd_.exchange(-1);
  if (fd >= 0) tcp_close(fd);
  {
    // A forwarder may be blocked sending to a peer that does not read.
    std::lock_guard<std::mutex> lk(conn_mu_);
    tcp_interrupt(conn_client_);
    tcp_interrupt(conn_target_);
  }
  if (accept_thread_.joinable()) accept_thread_.join();
  (void)was;
}

void FaultyTransport::enqueue_fault(TransportFault f) {
  std::lock_guard<std::mutex> lk(faults_mu_);
  faults_.push_back(std::move(f));
}

TransportStats FaultyTransport::stats() const noexcept {
  TransportStats s;
  s.frames_forwarded = stats_.frames_forwarded.load();
  s.faults_applied = stats_.faults_applied.load();
  s.dropped = stats_.dropped.load();
  s.truncated = stats_.truncated.load();
  s.corrupted = stats_.corrupted.load();
  s.duplicated = stats_.duplicated.load();
  s.delayed = stats_.delayed.load();
  s.reordered = stats_.reordered.load();
  return s;
}

// Reads exactly n bytes. A receive timeout only means the connection is idle,
// so reading goes on; it ends when the peer closes, on an error, when the
// other direction aborted the connection, or when the proxy is stopping.
FaultyTransport::ReadResult FaultyTransport::read_exact(int fd, std::uint8_t* buf, std::size_t n,
                                                        const std::atomic<bool>& aborted) const {
  std::size_t got = 0;
  while (got < n) {
    if (aborted.load() || !running_.load()) return ReadResult::failed;
    std::size_t recvd = 0;
    if (tcp_recv_some(fd, buf + got, n - got, recvd).failed()) {
      if (tcp_last_recv_timed_out()) continue;
      return ReadResult::failed;
    }
    if (recvd == 0) return ReadResult::closed;
    got += recvd;
  }
  return ReadResult::complete;
}

void FaultyTransport::forward_frames(int in_fd, int out_fd, Direction dir,
                                     const std::vector<TransportFault>& local_faults,
                                     std::atomic<bool>& aborted) {
  // The receive timeout bounds how long a stop() or the other direction's
  // close goes unnoticed; it does not end an idle connection.
  tcp_set_recv_timeout(in_fd, 50);
  std::uint64_t seq = 0;
  std::vector<std::uint8_t> pending;  // a frame held back by TF_REORDER
  std::uint8_t header[Frame::HEADER];

  bool half_closed = false;  // TF_HALF_CLOSE: later frames of this direction are discarded

  auto end_connection = [&] {
    aborted.store(true);
    // The other direction may be blocked sending to a peer that does not read.
    tcp_interrupt(in_fd);
    tcp_interrupt(out_fd);
  };
  auto forward = [&](const std::vector<std::uint8_t>& data, int count) {
    for (int i = 0; i < count; ++i) {
      ++stats_.frames_forwarded;  // counted before the peer can see the frame
      std::size_t sent = 0;
      tcp_send_all(out_fd, data.data(), data.size(), sent);
    }
  };

  ReadResult read = ReadResult::failed;
  while (true) {
    read = read_exact(in_fd, header, Frame::HEADER, aborted);
    if (read != ReadResult::complete) break;

    std::uint32_t mtype = 0;
    std::uint32_t payload_len = 0;
    if (!Frame::decode_header(header, Frame::HEADER, mtype, payload_len) || payload_len > Frame::MAX_PAYLOAD) {
      read = ReadResult::failed;
      break;
    }
    std::vector<std::uint8_t> bytes(Frame::HEADER + payload_len);
    std::memcpy(bytes.data(), header, Frame::HEADER);
    if (payload_len > 0) {
      read = read_exact(in_fd, &bytes[Frame::HEADER], payload_len, aborted);
      if (read != ReadResult::complete) break;
    }
    ++seq;
    if (half_closed) continue;

    const TransportFault* applied = nullptr;
    for (auto& tf : local_faults) {
      if (tf.direction != dir) continue;
      if (tf.message_type != 0 && tf.message_type != mtype) continue;
      if (tf.at_sequence != 0 && tf.at_sequence != seq) continue;
      applied = &tf;
      break;
    }

    int copies = 1;
    bool hold = false;
    if (applied) {
      ++stats_.faults_applied;
      switch (applied->kind) {
        case TransportFaultKind::TF_DROP:
          ++stats_.dropped;
          copies = 0;
          break;
        case TransportFaultKind::TF_DUPLICATE:
          ++stats_.duplicated;
          copies = 2;
          break;
        case TransportFaultKind::TF_TRUNCATE: {
          ++stats_.truncated;
          std::size_t cut = static_cast<std::size_t>(applied->offset);
          if (cut < Frame::HEADER) cut = Frame::HEADER;
          if (cut > bytes.size()) cut = bytes.size();
          std::uint32_t newlen = static_cast<std::uint32_t>(cut - Frame::HEADER);
          bytes[8] = static_cast<std::uint8_t>(newlen & 0xff);
          bytes[9] = static_cast<std::uint8_t>((newlen >> 8) & 0xff);
          bytes[10] = static_cast<std::uint8_t>((newlen >> 16) & 0xff);
          bytes[11] = static_cast<std::uint8_t>((newlen >> 24) & 0xff);
          bytes.resize(cut);
          break;
        }
        case TransportFaultKind::TF_CORRUPT: {
          // Only payload bytes are corrupted; an offset in the header (or past
          // the frame) leaves the frame intact and is not counted.
          int off = applied->offset;
          if (off >= static_cast<int>(Frame::HEADER) && off < static_cast<int>(bytes.size())) {
            bytes[static_cast<std::size_t>(off)] ^= 0xa5;
            ++stats_.corrupted;
          }
          break;
        }
        case TransportFaultKind::TF_REORDER:
          ++stats_.reordered;
          hold = true;
          break;
        case TransportFaultKind::TF_DELAY:
          ++stats_.delayed;
          std::this_thread::sleep_for(std::chrono::milliseconds(40));
          break;
        case TransportFaultKind::TF_HALF_CLOSE:
          // Only this direction ends; answers still pass the other way.
          if (!pending.empty()) forward(pending, 1);
          pending.clear();
          tcp_half_close(out_fd);
          half_closed = true;
          copies = 0;
          break;
        case TransportFaultKind::TF_CLOSE:
          end_connection();
          return;
      }
    }
    if (hold) {
      // Hold this frame back; a frame already held goes out in its place.
      if (!pending.empty()) forward(pending, 1);
      pending = std::move(bytes);
      continue;
    }
    forward(bytes, copies);
    // A held frame goes out right after the next delivered frame.
    if (copies > 0 && !pending.empty()) {
      forward(pending, 1);
      pending.clear();
    }
  }
  // A frame still held when the stream ends is delivered last, not dropped.
  if (!pending.empty()) forward(pending, 1);
  if (read == ReadResult::closed) {
    // The peer has finished sending, not receiving: pass that on and leave the
    // other direction open, so that answers under way still arrive.
    tcp_half_close(out_fd);
  } else {
    end_connection();
  }
}

void FaultyTransport::accept_loop() {
  while (running_.load()) {
    int client_fd = -1;
    TcpEndpoint peer;
    Status s = tcp_accept(server_fd_.load(), client_fd, peer);
    if (s.failed()) {
      if (running_.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
      else break;
      continue;
    }
    int target_fd = -1;
    Status cs = tcp_connect(target_host_, target_port_, target_fd);
    if (cs.failed()) { tcp_close(client_fd); continue; }
    run_connection(client_fd, target_fd);
  }
}

void FaultyTransport::run_connection(int client_fd, int target_fd) {
  std::vector<TransportFault> local_faults;
  {
    std::lock_guard<std::mutex> lk(faults_mu_);
    local_faults = faults_;
  }
  // Statistics describe this connection from its start, live.
  stats_.frames_forwarded = 0;
  stats_.faults_applied = 0;
  stats_.dropped = 0;
  stats_.truncated = 0;
  stats_.corrupted = 0;
  stats_.duplicated = 0;
  stats_.delayed = 0;
  stats_.reordered = 0;
  std::atomic<bool> aborted{false};
  {
    std::lock_guard<std::mutex> lk(conn_mu_);
    conn_client_ = client_fd;
    conn_target_ = target_fd;
    if (!running_.load()) aborted.store(true);  // stop() came first
  }
  std::thread c2s([&] { forward_frames(client_fd, target_fd, Direction::C2S, local_faults, aborted); });
  std::thread s2c([&] { forward_frames(target_fd, client_fd, Direction::S2C, local_faults, aborted); });
  c2s.join();
  s2c.join();
  {
    std::lock_guard<std::mutex> lk(conn_mu_);
    conn_client_ = conn_target_ = -1;
  }
  tcp_close(client_fd);
  tcp_close(target_fd);
}

} // namespace chaoslab
