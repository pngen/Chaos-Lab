// Regression tests for evidence encoding, assertion evaluation, the safety
// envelope path guard and state-transition scheduling.
// Copyright 2026 Summon Software Labs. SPDX-License-Identifier: Apache-2.0
#include "test_harness.h"
#include "chaoslab/assertions.h"
#include "chaoslab/campaign.h"
#include "chaoslab/evidence.h"
#include "chaoslab/safety.h"
#include "chaoslab/scheduler.h"

#include <filesystem>
#include <string>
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
RUN_ALL
