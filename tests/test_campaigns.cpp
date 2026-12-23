// Regression tests that drive the built chaos CLI campaigns as OS processes.
// Copyright 2026 Summon Software Labs. SPDX-License-Identifier: Apache-2.0
#include "test_harness.h"
#include "chaoslab/process.h"

#include <tlhelp32.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>
using namespace chaoslab;

namespace {

std::string chaos_exe() {
  std::string exe = "chaos.exe";
  char* v = nullptr;
  std::size_t n = 0;
  if (_dupenv_s(&v, &n, "CHAOSLAB_BIN") == 0 && v) {
    exe = v;
    std::free(v);
  }
  return exe;
}

// Runs one chaos command to completion and returns its output.
std::string run_chaos(const std::vector<std::string>& args, int& rc, std::uint64_t& pid) {
  Process p;
  rc = -1;
  pid = 0;
  if (Process::launch(chaos_exe(), args, "", {}, p).failed()) return {};
  pid = p.pid();
  std::string out;
  while (p.alive()) {
    out += p.read_stdout();
    out += p.read_stderr();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  p.wait(INFINITE);
  out += p.read_stdout();
  out += p.read_stderr();
  rc = p.exit_code();
  p.close();
  return out;
}

// Target processes that were started by `parent` and are still running.
std::vector<DWORD> running_targets_of(std::uint64_t parent) {
  std::vector<DWORD> out;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return out;
  PROCESSENTRY32W e{};
  e.dwSize = sizeof e;
  for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
    const std::wstring name = e.szExeFile;
    if (e.th32ParentProcessID == parent &&
        (name == L"target_worker.exe" || name == L"target_coordinator.exe")) {
      out.push_back(e.th32ProcessID);
    }
  }
  CloseHandle(snap);
  return out;
}

void terminate_all(const std::vector<DWORD>& pids) {
  for (DWORD pid : pids) {
    HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
    if (!h) continue;
    TerminateProcess(h, 1);
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
  }
}

} // namespace

// race epoch-roll-vs-arrival / failover-vs-old-completion never killed their
// first worker, and persistence-recovery relaunched into the first worker's
// Process (dropping its handle): those workers kept running for minutes in
// their reconnect loop while the campaigns reported no leak.
TEST(regression_campaigns_leave_no_targets_running) {
  const std::vector<std::vector<std::string>> campaigns = {
      {"race", "epoch-roll-vs-arrival"},
      {"race", "failover-vs-old-completion"},
      {"persistence-recovery"},
      {"multiprocess", "--count", "1"}};
  for (const auto& args : campaigns) {
    int rc = 0;
    std::uint64_t pid = 0;
    const std::string out = run_chaos(args, rc, pid);
    std::printf("%s rc=%d %s", args[0].c_str(), rc, out.c_str());
    EXPECT_EQ(rc, 0);
    const std::vector<DWORD> left = running_targets_of(pid);
    EXPECT_TRUE(left.empty());
    terminate_all(left);
  }
}

// Seeds given in hex (EXAMPLES.md: chaos fuzz 0xABCD) were parsed as decimal,
// so every hex seed silently became seed 0.
TEST(regression_cli_parses_hex_seeds) {
  int rc = 0;
  std::uint64_t pid = 0;
  std::string out = run_chaos({"fuzz", "0xABCD"}, rc, pid);
  EXPECT_TRUE(out.find("seed=43981 ") != std::string::npos);
  out = run_chaos({"reduce", "0x1234"}, rc, pid);
  EXPECT_TRUE(out.find("seed=4660 ") != std::string::npos);
}
// `chaos run` printed the campaign and reported success without running it, for
// any name; `repeat` ran the worker-death campaign whatever it was asked for.
TEST(regression_run_runs_the_named_campaign) {
  int rc = 0;
  std::uint64_t pid = 0;
  std::string out = run_chaos({"run", "worker-death"}, rc, pid);
  EXPECT_EQ(rc, 0);
  EXPECT_TRUE(out.find("run_0|PASS") != std::string::npos);
  out = run_chaos({"run", "persistence-corruption"}, rc, pid);
  std::printf("%s", out.c_str());
  EXPECT_EQ(rc, 0);
  EXPECT_TRUE(out.find("persistence rejects=7/7") != std::string::npos);
  out = run_chaos({"repeat", "resource-pressure", "--count", "2"}, rc, pid);
  EXPECT_EQ(rc, 0);
  EXPECT_TRUE(out.find("resource target=") != std::string::npos);
  out = run_chaos({"run", "transport-cut"}, rc, pid);
  std::printf("%s", out.c_str());
  EXPECT_EQ(rc, 0);
  for (const char* unknown : {"run", "repeat", "scenario", "inspect", "race"}) {
    run_chaos({unknown, "no-such-campaign"}, rc, pid);
    EXPECT_NE(rc, 0);
  }
}

// Zero runs passed: --count 0, or a count that is no number.
TEST(regression_a_campaign_needs_a_run) {
  int rc = 0;
  std::uint64_t pid = 0;
  for (const char* count : {"0", "-3", "many"}) {
    run_chaos({"multiprocess", "--count", count}, rc, pid);
    EXPECT_NE(rc, 0);
  }
}

// The assertions of a run were neither evaluated by the engine nor recorded with
// their outcome, and missing evidence compared as equal.
TEST(regression_run_records_its_assertions) {
  int rc = 0;
  std::uint64_t pid = 0;
  run_chaos({"multiprocess", "--count", "1"}, rc, pid);
  EXPECT_EQ(rc, 0);
  std::ifstream f("evidence/run_0/evidence.txt", std::ios::binary);
  const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  for (const char* fact : {"|seed|", "|target_version|", "|process_exit|", "status=passed", "superseded boot"})
    EXPECT_TRUE(text.find(fact) != std::string::npos);
  run_chaos({"replay", "evidence/run_0"}, rc, pid);
  EXPECT_EQ(rc, 0);
  run_chaos({"compare", "evidence/run_0", "evidence/run_0"}, rc, pid);
  EXPECT_EQ(rc, 0);
  run_chaos({"compare", "evidence/none", "evidence/none"}, rc, pid);
  EXPECT_NE(rc, 0);
  run_chaos({"evidence", "evidence/none"}, rc, pid);
  EXPECT_NE(rc, 0);
}

// The targets of a controller that was killed went on running.
TEST(regression_targets_die_with_their_controller) {
  Process p;
  EXPECT_TRUE(Process::launch(chaos_exe(), {"storm-worker", "--count", "100000"}, "", {}, p).okay());
  std::vector<DWORD> targets;
  while (targets.size() < 2 && p.alive()) targets = running_targets_of(p.pid());
  EXPECT_TRUE(targets.size() >= 2);
  const std::uint64_t pid = p.pid();
  p.terminate(false);
  p.wait(INFINITE);
  std::vector<DWORD> left = running_targets_of(pid);
  for (int i = 0; i < 100 && !left.empty(); ++i) {  // they are being ended by the system
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    left = running_targets_of(pid);
  }
  EXPECT_TRUE(left.empty());
  terminate_all(left);
}
RUN_ALL
