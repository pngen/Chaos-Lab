#include "test_harness.h"
#include "chaoslab/process.h"
#include <chrono>
#include <thread>
#include "chaoslab/tcp.h"
#include <cstdlib>
#include <string>
#include <vector>
#include <shellapi.h>
#pragma comment(lib, "Shell32.lib")
using namespace chaoslab;

namespace {
// This program as its own child: does one thing and exits before main().
const int child_mode = [] {
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  const std::wstring mode = argc > 1 ? argv[1] : L"";
  if (mode == L"--echo-args") {
    for (int i = 2; i < argc; ++i) std::printf("[%ls]", argv[i]);
  } else if (mode == L"--echo-env") {
    wchar_t v[256] = L"";
    GetEnvironmentVariableW(L"CHAOSLAB_TEST_NAME", v, 256);
    std::printf("[%ls]", v);
  } else if (mode == L"--flood") {
    for (int i = 0; i < 2000; ++i) std::printf("%0100d", i);
  } else if (mode == L"--sleep") {
    Sleep(60000);
  } else {
    LocalFree(argv);
    return 0;
  }
  std::fflush(stdout);
  std::_Exit(0);
}();

std::string self() {
  char path[MAX_PATH] = "";
  GetModuleFileNameA(nullptr, path, MAX_PATH);
  return path;
}
std::string output_of(const std::vector<std::string>& args, const std::map<std::string, std::string>& env = {}) {
  Process p;
  if (Process::launch(self(), args, "", env, p).failed()) return "launch failed";
  p.wait(INFINITE);
  return p.read_stdout();
}
} // namespace

TEST(process_exit_code) {
  Process p;
  Status s = Process::launch("cmd.exe", {"/c", "exit", "7"}, "", {}, p);
  EXPECT_TRUE(s.okay());
  EXPECT_TRUE(p.alive() || p.exited()); // could exit very fast
  p.wait(5000);
  EXPECT_TRUE(p.exited());
  EXPECT_EQ(p.exit_code(), 7);
  p.close();
}

TEST(process_kill) {
  Process p;
  // A process that sleeps for a long time; then kill it.
  Status s = Process::launch("cmd.exe", {"/c", "timeout", "/t", "20", "/nobreak", ">nul"}, "", {}, p);
  EXPECT_TRUE(s.okay());
  EXPECT_TRUE(p.alive());
  Status k = p.terminate(false);
  EXPECT_TRUE(k.okay());
  p.wait(3000);
  EXPECT_TRUE(p.exited());
  EXPECT_NE(p.exit_code(), 0); // terminated
  p.close();
}
// Backslashes before a quote were not escaped, so "C:\\a dir\\" swallowed the
// arguments behind it.
TEST(regression_arguments_arrive_unchanged) {
  EXPECT_EQ(output_of({"--echo-args", "C:\\a dir\\", "next", "say \"hi\"", "x\\\"y z", "", "plain\\"}),
            std::string("[C:\\a dir\\][next][say \"hi\"][x\\\"y z][][plain\\]"));
}

// An override written with other letter case was added next to the inherited
// variable, and the child kept the inherited value.
TEST(regression_environment_override_ignores_case) {
  SetEnvironmentVariableA("CHAOSLAB_TEST_NAME", "inherited");
  EXPECT_EQ(output_of({"--echo-env"}, {{"ChaosLab_Test_Name", "override"}}), std::string("[override]"));
  EXPECT_EQ(output_of({"--echo-env"}), std::string("[inherited]"));
}

// Exit code 259 means "still active" to GetExitCodeProcess: such a process
// stayed alive for ever.
TEST(regression_exit_code_259_is_an_exit) {
  Process p;
  EXPECT_TRUE(Process::launch("cmd.exe", {"/c", "exit", "259"}, "", {}, p).okay());
  EXPECT_TRUE(p.wait(INFINITE).okay());
  EXPECT_FALSE(p.alive());
  EXPECT_EQ(p.exit_code(), 259);
}

// Killing a process that had already ended was reported as a failure, and a
// kill that had only been requested as an exit with code 0.
TEST(regression_terminate_reports_what_happened) {
  Process done;
  EXPECT_TRUE(Process::launch("cmd.exe", {"/c", "exit", "7"}, "", {}, done).okay());
  while (done.alive()) Sleep(5);
  EXPECT_TRUE(done.terminate(false).okay());
  EXPECT_EQ(done.exit_code(), 7);
  Process running;
  EXPECT_TRUE(Process::launch(self(), {"--sleep"}, "", {}, running).okay());
  EXPECT_TRUE(running.terminate(false).okay());
  EXPECT_FALSE(running.exited() && running.exit_code() == 0);
  EXPECT_TRUE(running.wait(INFINITE).okay());
  EXPECT_EQ(running.exit_code(), 1);
}

// A target whose output nobody reads stopped after 4 KiB of it.
TEST(regression_unread_output_does_not_stop_a_target) {
  Process p;
  EXPECT_TRUE(Process::launch(self(), {"--flood"}, "", {}, p).okay());
  EXPECT_TRUE(p.wait(20000).okay());
  EXPECT_EQ(p.read_stdout().size(), static_cast<std::size_t>(200000));
  p.terminate(false);
}

// Children inherited every socket of the laboratory: a closed listener went on
// accepting connections for as long as a child lived.
TEST(regression_children_do_not_inherit_sockets) {
  EXPECT_TRUE(tcp_init().okay());
  int srv = -1;
  std::uint16_t port = 0;
  EXPECT_TRUE(tcp_listen(0, srv, port).okay());
  Process p;
  EXPECT_TRUE(Process::launch(self(), {"--sleep"}, "", {}, p).okay());
  tcp_close(srv);
  int fd = -1;
  EXPECT_TRUE(tcp_connect("127.0.0.1", port, fd).failed());
  tcp_close(fd);
  p.terminate(false);
  p.wait(INFINITE);
  tcp_shutdown();
}
RUN_ALL
