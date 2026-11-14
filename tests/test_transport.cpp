#include "test_harness.h"
#include "chaoslab/runtime_protocol.h"
#include "chaoslab/transport.h"
#include "chaoslab/tcp.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
using namespace chaoslab;

namespace {

// Upstream echo server for the proxy tests: records every frame it receives
// and echoes it back (one client connection).
struct EchoServer {
  int srv = -1;
  std::uint16_t port = 0;
  std::thread thread;
  std::mutex mu;
  std::condition_variable cv;
  std::vector<std::pair<std::uint32_t, std::string>> got;

  bool start() {
    if (tcp_listen(0, srv, port).failed()) return false;
    thread = std::thread([this] {
      int c = -1;
      TcpEndpoint peer;
      if (tcp_accept(srv, c, peer).failed()) return;
      for (;;) {
        std::uint32_t type = 0;
        std::string payload;
        if (proto::recv_frame(c, type, payload).failed()) break;
        {
          std::lock_guard<std::mutex> lk(mu);
          got.emplace_back(type, payload);
        }
        cv.notify_all();
        proto::send_frame(c, type, payload);
      }
      tcp_close(c);
    });
    return true;
  }
  // Waits, without a time limit, until a frame of `type` has arrived and
  // returns everything received so far.
  std::vector<std::pair<std::uint32_t, std::string>> wait_for_type(std::uint32_t type) {
    std::unique_lock<std::mutex> lk(mu);
    cv.wait(lk, [&] {
      for (auto& f : got) if (f.first == type) return true;
      return false;
    });
    return got;
  }
  void stop() {
    tcp_close(srv);
    if (thread.joinable()) thread.join();
  }
};

} // namespace

TEST(frame_codec_roundtrip) {
  Frame f;
  f.type = 0x1234;
  f.payload = {1,2,3,4,5};
  std::vector<std::uint8_t> b = f.encode();
  Frame out; std::size_t consumed = 0;
  EXPECT_TRUE(Frame::decode(b.data(), b.size(), out, consumed));
  EXPECT_EQ(out.type, 0x1234u);
  EXPECT_EQ(out.payload.size(), 5u);
  EXPECT_EQ(out.payload[0], 1);
  EXPECT_EQ(consumed, b.size());
}

TEST(transport_drop_frame) {
  EXPECT_TRUE(tcp_init().okay());
  // Echo server upstream.
  int srv = -1; std::uint16_t srv_port = 0;
  EXPECT_TRUE(tcp_listen(0, srv, srv_port).okay());
  std::atomic<int> received{0};
  std::atomic<bool> stop{false};
  std::thread server([&] {
    int cfd = -1; TcpEndpoint peer;
    if (tcp_accept(srv, cfd, peer).failed()) return;
    while (!stop.load()) {
      std::uint32_t type = 0; std::string payload;
      Status s = proto::recv_frame(cfd, type, payload);
      if (s.failed()) break;
      ++received;
      proto::send_frame(cfd, type, payload); // echo
    }
    tcp_close(cfd);
  });

  // Proxy in between.
  FaultyTransport proxy;
  EXPECT_TRUE(proxy.start(0, "127.0.0.1", srv_port).okay());
  std::uint16_t proxy_port = proxy.listen_port();
  TransportFault drop;
  drop.kind = TransportFaultKind::TF_DROP;
  drop.direction = Direction::C2S;
  drop.at_sequence = 2; // drop the 2nd client->server frame
  proxy.enqueue_fault(drop);

  // Client connects through the proxy and sends 3 frames.
  int cfd = -1;
  EXPECT_TRUE(tcp_connect("127.0.0.1", proxy_port, cfd).okay());
  for (int i = 0; i < 3; ++i) proto::send_frame(cfd, 0x0100 + static_cast<std::uint32_t>(i), "f" + std::to_string(i));
  // Let the proxy/echo settle.
  std::this_thread::sleep_for(std::chrono::milliseconds(300));

  EXPECT_EQ(received.load(), 2); // 2nd frame dropped
  EXPECT_EQ(proxy.stats().dropped, 1ull);
  EXPECT_EQ(proxy.stats().faults_applied, 1ull);
  EXPECT_GE(proxy.stats().frames_forwarded, 2ull);

  tcp_close(cfd);
  proxy.stop();
  stop.store(true);
  if (server.joinable()) server.join();
  tcp_close(srv);
  tcp_shutdown();
}

// A receive timeout counted as a failure, so the proxy tore down any
// connection that had been idle for 50 ms.
TEST(regression_proxy_keeps_idle_connection) {
  EXPECT_TRUE(tcp_init().okay());
  EchoServer server;
  EXPECT_TRUE(server.start());
  FaultyTransport proxy;
  EXPECT_TRUE(proxy.start(0, "127.0.0.1", server.port).okay());
  int cfd = -1;
  EXPECT_TRUE(tcp_connect("127.0.0.1", proxy.listen_port(), cfd).okay());
  std::uint32_t type = 0;
  std::string payload;
  EXPECT_TRUE(proto::send_frame(cfd, 0x0110, "first").okay());
  EXPECT_TRUE(proto::recv_frame(cfd, type, payload).okay());
  EXPECT_EQ(payload, std::string("first"));
  std::this_thread::sleep_for(std::chrono::milliseconds(200));  // the connection idles
  proto::send_frame(cfd, 0x0111, "second");
  EXPECT_TRUE(proto::recv_frame(cfd, type, payload).okay());
  EXPECT_EQ(payload, std::string("second"));
  tcp_close(cfd);
  proxy.stop();
  server.stop();
  tcp_shutdown();
}

// Statistics were published only when a connection ended, from a counter set
// both forwarding threads incremented without synchronization: they read zero
// while the connection was open.
TEST(regression_proxy_stats_visible_while_connected) {
  EXPECT_TRUE(tcp_init().okay());
  EchoServer server;
  EXPECT_TRUE(server.start());
  FaultyTransport proxy;
  EXPECT_TRUE(proxy.start(0, "127.0.0.1", server.port).okay());
  TransportFault drop;
  drop.kind = TransportFaultKind::TF_DROP;
  drop.direction = Direction::C2S;
  drop.at_sequence = 2;
  proxy.enqueue_fault(drop);
  int cfd = -1;
  EXPECT_TRUE(tcp_connect("127.0.0.1", proxy.listen_port(), cfd).okay());
  for (int i = 0; i < 3; ++i) proto::send_frame(cfd, 0x0120 + static_cast<std::uint32_t>(i), "f" + std::to_string(i));
  std::uint32_t type = 0;
  std::string payload;
  EXPECT_TRUE(proto::recv_frame(cfd, type, payload).okay());  // echo of frame 1
  EXPECT_TRUE(proto::recv_frame(cfd, type, payload).okay());  // echo of frame 3
  const TransportStats s = proxy.stats();
  EXPECT_EQ(s.dropped, 1ull);
  EXPECT_EQ(s.faults_applied, 1ull);
  EXPECT_EQ(s.frames_forwarded, 4ull);
  tcp_close(cfd);
  proxy.stop();
  server.stop();
  tcp_shutdown();
}

// A corruption at an offset the proxy does not modify (inside the frame
// header) was still counted as a corruption.
TEST(regression_proxy_counts_only_applied_corruption) {
  EXPECT_TRUE(tcp_init().okay());
  EchoServer server;
  EXPECT_TRUE(server.start());
  FaultyTransport proxy;
  EXPECT_TRUE(proxy.start(0, "127.0.0.1", server.port).okay());
  TransportFault header;
  header.kind = TransportFaultKind::TF_CORRUPT;
  header.direction = Direction::C2S;
  header.at_sequence = 1;
  header.offset = 4;
  TransportFault body = header;
  body.at_sequence = 2;
  body.offset = static_cast<int>(Frame::HEADER);
  proxy.enqueue_fault(header);
  proxy.enqueue_fault(body);
  int cfd = -1;
  EXPECT_TRUE(tcp_connect("127.0.0.1", proxy.listen_port(), cfd).okay());
  proto::send_frame(cfd, 0x0130, "aaaa");
  proto::send_frame(cfd, 0x0131, "bbbb");
  auto got = server.wait_for_type(0x0131);
  tcp_close(cfd);
  proxy.stop();
  server.stop();
  EXPECT_EQ(got.size(), 2u);
  if (got.size() == 2) {
    EXPECT_EQ(got[0].second, std::string("aaaa"));
    EXPECT_NE(got[1].second, std::string("bbbb"));
  }
  EXPECT_EQ(proxy.stats().corrupted, 1ull);
  EXPECT_EQ(proxy.stats().faults_applied, 2ull);
  tcp_shutdown();
}

// A frame held for reordering was released only by a later frame matching the
// same fault, so a single reorder fault never delivered it.
TEST(regression_proxy_reorder_delivers_held_frame) {
  EXPECT_TRUE(tcp_init().okay());
  EchoServer server;
  EXPECT_TRUE(server.start());
  FaultyTransport proxy;
  EXPECT_TRUE(proxy.start(0, "127.0.0.1", server.port).okay());
  TransportFault reorder;
  reorder.kind = TransportFaultKind::TF_REORDER;
  reorder.direction = Direction::C2S;
  reorder.at_sequence = 1;
  proxy.enqueue_fault(reorder);
  int cfd = -1;
  EXPECT_TRUE(tcp_connect("127.0.0.1", proxy.listen_port(), cfd).okay());
  for (std::uint32_t i = 1; i <= 4; ++i) proto::send_frame(cfd, 0x0140 + i, "r" + std::to_string(i));
  auto got = server.wait_for_type(0x0144);
  tcp_close(cfd);
  proxy.stop();
  server.stop();
  std::vector<std::uint32_t> order;
  for (auto& f : got) order.push_back(f.first);
  const std::vector<std::uint32_t> expected = {0x0142, 0x0141, 0x0143, 0x0144};
  EXPECT_TRUE(order == expected);
  tcp_shutdown();
}
RUN_ALL
