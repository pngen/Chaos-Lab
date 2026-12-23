// Regression tests for evidence encoding, assertion evaluation, the safety
// envelope path guard and state-transition scheduling.
// Copyright 2026 Summon Software Labs. SPDX-License-Identifier: Apache-2.0
#include "test_harness.h"
#include "chaoslab/assertions.h"
#include "chaoslab/campaign.h"
#include "chaoslab/evidence.h"
#include "chaoslab/fuzz.h"
#include "chaoslab/persistence.h"
#include "chaoslab/random.h"
#include "chaoslab/replay.h"
#include "chaoslab/resource.h"
#include "chaoslab/safety.h"
#include "chaoslab/scheduler.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>
using namespace chaoslab;

// Evidence text must round-trip exactly, including the characters the encoding
// itself uses as separators ('|', ',', '='), backslashes and trailing blanks.
TEST(regression_evidence_roundtrip_with_separators) {
  EvidenceRecorder r;
  r.record(EvidenceKind::STATE_SNAPSHOT, "phase|x",
           {{"state", "epoch=1;a=b,c"}, {"k,1", "v=2"}, {"path", "C:\\new\\x"}},
           "pay|load,=\\n end ");
  std::vector<EvidenceRecord> out;
  EXPECT_TRUE(EvidenceRecorder::parse_text(r.serialize_text(), out));
  EXPECT_EQ(out.size(), 1u);
  if (out.size() == 1) {
    EXPECT_EQ(out[0].phase, std::string("phase|x"));
    EXPECT_EQ(out[0].field_or("state", ""), std::string("epoch=1;a=b,c"));
    EXPECT_EQ(out[0].field_or("k,1", ""), std::string("v=2"));
    EXPECT_EQ(out[0].field_or("path", ""), std::string("C:\\new\\x"));
    EXPECT_EQ(out[0].payload, std::string("pay|load,=\\n end "));
    EvidenceRecorder again;
    for (auto& e : out) again.record_raw(e);
    EXPECT_EQ(again.digest().hex(), r.digest().hex());
  }
}

// Different evidence must never serialize, and so digest, identically.
TEST(regression_evidence_digest_keeps_field_boundaries) {
  EvidenceRecorder a, b;
  a.record(EvidenceKind::MISC, "p", {{"a", "1,b=2"}}, "");
  b.record(EvidenceKind::MISC, "p", {{"a", "1"}, {"b", "2"}}, "");
  EXPECT_NE(a.digest().hex(), b.digest().hex());
}

// An assertion must check the value it reports, not only a caller-set flag
// that defaults to passing.
TEST(regression_assertions_check_observed_values) {
  AssertionSpec acc;
  acc.kind = AssertionKind::ASSERT_ACCOUNTING_ZERO;
  acc.id = AssertionId(1);
  RunFacts f;
  f.accounting = 3;  // accounting_zero keeps its default
  EXPECT_FALSE(evaluate_assertion(acc, f).passed());
  f.accounting = 0;
  EXPECT_TRUE(evaluate_assertion(acc, f).passed());

  AssertionSpec rb;
  rb.kind = AssertionKind::ASSERT_RESOURCE_BASELINE;
  rb.id = AssertionId(2);
  RunFacts g;
  g.resource_baseline = 1;
  g.resource_after = 4;  // resource_baseline_ok keeps its default
  EXPECT_FALSE(evaluate_assertion(rb, g).passed());
  g.resource_after = 1;
  EXPECT_TRUE(evaluate_assertion(rb, g).passed());
}

// allow_path must contain the path in the allowed root, not merely share a
// string prefix with it.
TEST(regression_allow_path_contains_path) {
  namespace fs = std::filesystem;
  const fs::path root = fs::temp_directory_path() / "chaoslab_root";
  ResourceEnvelope env;
  env.allowed_temp_root = root.string();
  SafetyEnvelope se(env);
  EXPECT_TRUE(se.allow_path((root / "run" / "state.bin").string()).okay());
  EXPECT_TRUE(se.allow_path(root.string()).okay());
  EXPECT_FALSE(se.allow_path(root.string() + "-evil\\x.bin").okay());
  EXPECT_FALSE(se.allow_path((root / ".." / ".." / "Windows" / "x.bin").string()).okay());
}

// A state-transition trigger fires for the target it was scheduled against,
// not when another target reaches the same state.
TEST(regression_state_trigger_respects_target) {
  ChaosCampaign c;
  c.seed = 0x5151;
  const TargetId a((1ULL << 63) | 1);
  const TargetId b((1ULL << 63) | 2);
  FaultSpec f;
  f.id = FaultId(1);
  f.category = FaultCategory::SHUTDOWN_RACE;  // default trigger: state transition
  f.target = a;
  f.targets = {a};
  f.set_param("trigger_name", "registered");
  c.fault_schedule.push_back(f);
  FaultScheduler sc(c.seed);
  sc.plan(c);
  EXPECT_TRUE(sc.observe_state(b, "registered").empty());
  EXPECT_EQ(sc.observe_state(a, "registered").size(), 1u);
}
namespace {
AssertionSpec assertion(AssertionKind k) {
  AssertionSpec a;
  a.kind = k;
  a.id = AssertionId(1);
  return a;
}
std::string temp_file(const char* name) {
  return (std::filesystem::temp_directory_path() / (std::string("chaoslab_") + name)).string();
}
std::string content_of(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
} // namespace

// The state an assertion declares was ignored: only the facts were compared
// with each other, so an unobserved state satisfied every state assertion. Two
// missing digests were equal, and a missing one was different.
TEST(regression_assertions_need_what_they_declare) {
  AssertionSpec s = assertion(AssertionKind::ASSERT_STATE);
  s.set_param("state", "registered");
  RunFacts f;
  EXPECT_FALSE(evaluate_assertion(s, f).passed());
  f.state = "registered";
  EXPECT_TRUE(evaluate_assertion(s, f).passed());
  const RunFacts none;
  EXPECT_FALSE(evaluate_assertion(assertion(AssertionKind::ASSERT_DIGEST_EQUAL), none).passed());
  RunFacts one;
  one.digest_actual = "aa";
  EXPECT_FALSE(evaluate_assertion(assertion(AssertionKind::ASSERT_DIGEST_DIFFERENT), one).passed());
  EXPECT_EQ(evaluate_assertion(assertion(AssertionKind::ASSERT_REJECTED), none).observed, std::string("no_answer"));
}

// A campaign without a host allocation cap is validate-only, but its governor
// allowed any amount; and a request near 2^64 wrapped below the cap.
TEST(regression_governor_enforces_its_cap) {
  std::size_t got = 1;
  ResourceGovernor validate_only;
  EXPECT_FALSE(validate_only.try_allocate(4096, got).okay());
  EXPECT_EQ(got, static_cast<std::size_t>(0));
  EXPECT_FALSE(validate_only.reserve(1).okay());
  ResourceEnvelope env;
  env.max_host_allocation_bytes = 100;
  ResourceGovernor g(env);
  EXPECT_TRUE(g.reserve(60).okay());
  EXPECT_FALSE(g.reserve(~0ull - 10).okay());
  EXPECT_EQ(g.reserved_units(), static_cast<std::uint64_t>(60));
}

// Mutations reported success for ranges they had not touched, accepted offsets
// that wrapped, and did nothing at all for a partial temp file. Copying a file
// onto itself emptied it.
TEST(regression_persistence_mutations_do_what_they_say) {
  const std::string p = temp_file("mutate.bin");
  { std::ofstream(p, std::ios::binary) << std::string(200, 'a'); }
  PersistenceMutation m;
  m.kind = MutationKind::CORRUPT_BYTES;
  m.offset = 10;
  m.length = 150;
  EXPECT_TRUE(apply_mutation(p, m).okay());
  const std::string s = content_of(p);
  std::size_t changed = 0;
  for (char c : s) if (c != 'a') ++changed;
  EXPECT_EQ(changed, static_cast<std::size_t>(150));
  m.kind = MutationKind::OVERWRITE_VERSION;
  m.offset = ~0ull - 1;
  EXPECT_FALSE(apply_mutation(p, m).okay());
  m.kind = MutationKind::WRITE_PARTIAL_TEMP;
  m.offset = 0;
  m.length = 8;
  std::remove((p + ".tmp").c_str());
  EXPECT_TRUE(apply_mutation(p, m).okay());
  EXPECT_EQ(content_of(p + ".tmp"), s.substr(0, 8));
  EXPECT_EQ(content_of(p), s);
  EXPECT_FALSE(copy_file(p, p).okay());
  EXPECT_EQ(content_of(p), s);
  std::remove((p + ".tmp").c_str());
  std::remove(p.c_str());
}

// Identities with too many digits were cut to their last 16, the full 64-bit
// range divided by zero, and evidence of an unknown kind became "misc".
TEST(regression_malformed_values_are_refused) {
  CampaignId id;
  EXPECT_FALSE(CampaignId::parse("1ffffffffffffffff", id));
  std::vector<EvidenceRecord> out;
  EXPECT_FALSE(EvidenceRecorder::parse_text("0000000000000001:0000000000000000|no_such_kind|p||\n", out));
}
TEST(regression_random_covers_the_full_range) {
  SplitMix64 rng(1);
  EXPECT_NE(rng.uniform(0, ~0ull), rng.uniform(0, ~0ull));
}

// Generated campaigns had faults against workers they did not have, and
// coordinator deaths against workers.
TEST(regression_fuzzed_campaigns_are_valid) {
  for (std::uint64_t seed = 1; seed <= 200; ++seed) {
    const ChaosCampaign c = CampaignFuzzer(seed).generate();
    std::string error;
    EXPECT_TRUE(c.validate(error));
    for (auto& f : c.fault_schedule) {
      for (auto& t : c.targets) {
        if (t.id == f.target) EXPECT_EQ(f.category == FaultCategory::COORDINATOR_DEATH, t.kind == TargetKind::COORDINATOR);
      }
      EXPECT_EQ(f.scope, fault_default_scope(f.category));
    }
  }
}

// A reduced campaign still cleaned up targets it no longer had, and kept faults
// that a later removal had made redundant.
TEST(regression_reduction_is_minimal_and_consistent) {
  ChaosCampaign c;
  for (std::uint64_t seed = 1; c.targets.size() < 4 || c.fault_schedule.size() < 4; ++seed) c = CampaignFuzzer(seed).generate();
  const std::size_t total = c.fault_schedule.size();
  // Fails with all faults, and with any one or none of them removed first when
  // the last one is gone.
  const FaultId last = c.fault_schedule.back().id;
  const ChaosCampaign r = reduce_campaign(c, [&](const ChaosCampaign& t) {
    bool has_last = false;
    for (auto& f : t.fault_schedule) has_last = has_last || f.id == last;
    return !has_last || t.fault_schedule.size() == total;
  });
  EXPECT_EQ(r.fault_schedule.size(), static_cast<std::size_t>(0));
  EXPECT_LT(r.targets.size(), c.targets.size());
  for (auto& a : r.cleanup_actions) {
    bool exists = false;
    for (auto& t : r.targets) exists = exists || t.id == a.target;
    EXPECT_TRUE(exists);
  }
}

// The primary target of a fault was never checked for ownership.
TEST(regression_primary_fault_target_must_be_owned) {
  ChaosCampaign c = CampaignFuzzer(3).generate();
  std::string error;
  EXPECT_TRUE(c.validate(error));
  c.fault_schedule[0].target = TargetId(0xBAD);
  c.fault_schedule[0].targets.clear();
  EXPECT_FALSE(c.validate(error));
}

// at_count was read as hexadecimal: "10" fired at the 16th event.
TEST(regression_at_count_is_decimal) {
  for (const char* text : {"10", "0x0A"}) {
    ChaosCampaign c;
    c.seed = 5;
    FaultSpec f;
    f.id = FaultId(1);
    f.set_param("trigger", "event_count");
    f.set_param("trigger_name", "e");
    f.set_param("at_count", text);
    c.fault_schedule.push_back(f);
    FaultScheduler s(c.seed);
    s.plan(c);
    std::size_t at = 0;
    for (std::size_t i = 1; i <= 20 && at == 0; ++i) if (!s.observe_event("e").empty()) at = i;
    EXPECT_EQ(at, static_cast<std::size_t>(10));
  }
}

// Runs with the same number of different injections, or with different assertion
// outcomes, compared as the same; a "complete" run with a failed assertion
// replayed without a word.
TEST(regression_comparison_reads_injections_and_outcomes) {
  auto run = [](const char* fault, const char* status) {
    EvidenceRecorder r;
    r.record(EvidenceKind::INJECTION, "injecting", {{"fault", fault}});
    r.record(EvidenceKind::ASSERTION, "verifying", {{"assertion", "no_leak"}, {"status", status}});
    r.record(EvidenceKind::FINAL_RESULT, "complete", {{"phase", "complete"}});
    return r.snapshot();
  };
  EXPECT_TRUE(compare_runs(run("a", "passed"), run("a", "passed")).all_same());
  EXPECT_FALSE(compare_runs(run("a", "passed"), run("b", "passed")).same_injections);
  EXPECT_FALSE(compare_runs(run("a", "passed"), run("a", "failed")).same_assertions);
  EvidenceRecorder r;
  for (auto& e : run("a", "failed")) r.record_raw(e);
  EXPECT_FALSE(replay_evidence(r.snapshot(), r.digest()).all_same());
}

// Every record said it was observed at time 0.
TEST(regression_evidence_has_its_observed_time) {
  EvidenceRecorder a, b;
  a.record(EvidenceKind::MISC, "p");
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  b.record(EvidenceKind::MISC, "p");
  EXPECT_GT(a.records()[0].timestamp_ns, 0ull);
  EXPECT_GT(b.records()[0].timestamp_ns, a.records()[0].timestamp_ns);
  EXPECT_EQ(a.digest().hex(), b.digest().hex());  // the digest stays reproducible
}
RUN_ALL
