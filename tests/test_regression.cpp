// Regression tests: stale preparation attempts, replacement cutover/retirement
// authority, fenced incarnations, and serving-use accounting on fence.
#include "testutil.hpp"
#include "engine_residency/clock.hpp"
#include "engine_residency/runtime.hpp"

#include <cstdio>
#include <string>

using namespace engine_residency;

namespace {
SteadyClock g_clock;

template <typename F> bool ok(F f) {
  try { f(); return true; } catch (const DomainError&) { return false; }
}

ServingUseToken want(EngineResidency& rt, EngineIncarnationId inc, ReadinessProfileId prof) {
  ServingUseToken t;
  t.incarnation_id = inc; t.engine_id = EngineId(1); t.engine_generation = EngineGeneration(1);
  t.profile_id = prof; t.readiness_generation = rt.current_readiness_generation(inc);
  t.activation_generation = ActivationGeneration(1); t.execution_id = ExecutionId(1); t.workload_id = WorkloadId(1);
  return t;
}

ReplacementPlan plan_for(EngineResidency& rt, EngineIncarnationId oldi, EngineIncarnationId cand) {
  ReplacementPlan p;
  p.engine_id = EngineId(1); p.engine_generation = EngineGeneration(1);
  p.old_incarnation = oldi; p.old_incarnation_generation = EngineIncarnationGeneration(1);
  p.candidate_incarnation = cand; p.candidate_incarnation_generation = EngineIncarnationGeneration(1);
  p.epoch = rt.current_epoch(); p.authority = rt.current_authority();
  return p;
}

bool is_current(EngineResidency& rt, EngineIncarnationId id) {
  for (const auto& i : rt.incarnations()) if (i.incarnation_id == id) return i.is_current;
  return false;
}

// Old (worker 1, boot 1) and candidate (worker 2, boot 2), both RUNNING; the
// candidate is ready unless cand_ready is false (warmup evidence withheld).
void two_incarnations(EngineResidency& rt, ReadinessProfileId& p, EngineIncarnationId& oldi, EngineIncarnationId& cand, bool cand_ready = true) {
  ReadinessProfile pf;
  er_test::seed_engine(rt, p, pf);
  oldi = er_test::register_worker(rt, 1, 1);
  er_test::publish_reference_evidence(rt, oldi, rt.current_epoch());
  rt.mark_running(oldi);
  cand = er_test::register_worker(rt, 2, 2);
  er_test::publish_reference_evidence(rt, cand, rt.current_epoch(), cand_ready);
  rt.mark_running(cand);
}
}  // namespace

int main() {
  // 1. Only the incarnation's active preparation attempt progresses.
  {
    EngineResidency rt(g_clock);
    ReadinessProfileId p; ReadinessProfile pf;
    er_test::seed_engine(rt, p, pf);
    EngineIncarnationId inc = er_test::register_worker(rt, 1, 1);
    er_test::publish_reference_evidence(rt, inc, rt.current_epoch());
    PreparationAttempt a1 = rt.begin_preparation(rt.create_preparation_plan(inc, p, DesiredResidency::WARM));
    CHECK(rt.complete_preparation(a1.attempt_id).published_ready, "attempt 1 publishes READY");
    const ReadinessGeneration rg = rt.current_readiness_generation(inc);
    PreparationAttempt a2 = rt.begin_preparation(rt.create_preparation_plan(inc, p, DesiredResidency::WARM));
    CHECK(!ok([&] { rt.complete_preparation(a1.attempt_id); }), "completed attempt 1 cannot complete again");
    CHECK(rt.current_readiness_generation(inc) == rg, "stale completion leaves the readiness generation unchanged");
    CHECK(!ok([&] { rt.rollback_preparation(a1.attempt_id, "stale"); }), "completed attempt 1 cannot be rolled back");
    CHECK(!ok([&] { rt.cancel_preparation(a1.attempt_id, "stale"); }), "completed attempt 1 cannot be cancelled");
    CHECK(!ok([&] { rt.begin_preparation(rt.create_preparation_plan(inc, p, DesiredResidency::WARM)); }),
          "attempt 2 is still the active attempt after stale operations on attempt 1");
    CHECK(ok([&] { rt.rollback_preparation(a2.attempt_id, "rolled back"); }), "active attempt 2 rolls back");
    CHECK(!ok([&] { rt.complete_preparation(a2.attempt_id); }), "rolled-back attempt 2 cannot publish READY");
    CHECK(!ok([&] { rt.step_preparation(a2.attempt_id); }), "rolled-back attempt 2 cannot step");
    CHECK(ok([&] {
      PreparationAttempt a3 = rt.begin_preparation(rt.create_preparation_plan(inc, p, DesiredResidency::WARM));
      if (!rt.complete_preparation(a3.attempt_id).published_ready) throw_error(ErrorCode::InvalidState, "not ready");
    }), "a fresh attempt runs to completion");
  }

  // 2. Finished preparations do not count against the pending-plan bound.
  {
    RuntimeOptions o; o.max_pending_preparation_attempts = 2;
    EngineResidency rt(g_clock, o);
    ReadinessProfileId p; ReadinessProfile pf;
    er_test::seed_engine(rt, p, pf);
    EngineIncarnationId inc = er_test::register_worker(rt, 1, 1);
    er_test::publish_reference_evidence(rt, inc, rt.current_epoch());
    int finished = 0;
    for (int i = 0; i < 4; ++i) {
      if (ok([&] { PreparationAttempt a = rt.begin_preparation(rt.create_preparation_plan(inc, p, DesiredResidency::WARM)); rt.complete_preparation(a.attempt_id); })) ++finished;
    }
    CHECK(finished == 4, "four sequential preparations complete under a pending bound of two");
    CHECK(ok([&] { rt.create_preparation_plan(inc, p, DesiredResidency::WARM); rt.create_preparation_plan(inc, p, DesiredResidency::WARM); }),
          "two pending plans fit the bound");
    CHECK(!ok([&] { rt.create_preparation_plan(inc, p, DesiredResidency::WARM); }), "a third pending plan exceeds the bound");
  }

  // 3a. Cutover requires a candidate that is ready to serve; the old keeps authority otherwise.
  {
    EngineResidency rt(g_clock);
    ReadinessProfileId p; EngineIncarnationId oldi, cand;
    two_incarnations(rt, p, oldi, cand, /*cand_ready=*/false);
    ReplacementPlan r = rt.begin_replacement(plan_for(rt, oldi, cand));
    CHECK(!ok([&] { rt.commit_cutover(r.replacement_id); }), "cutover to a candidate that is not ready is rejected");
    CHECK(is_current(rt, oldi), "old incarnation keeps serving authority");
    CHECK(ok([&] { rt.release_serving_use(rt.acquire_serving_use(want(rt, oldi, p), "t"), WorkOutcome::COMPLETED, "ok"); }),
          "old incarnation still serves");
  }

  // 3b. A replacement plan begun under an older epoch cannot cut over.
  {
    EngineResidency rt(g_clock);
    ReadinessProfileId p; EngineIncarnationId oldi, cand;
    two_incarnations(rt, p, oldi, cand);
    ReplacementPlan r = rt.begin_replacement(plan_for(rt, oldi, cand));
    rt.advance_epoch();
    CHECK(!ok([&] { rt.commit_cutover(r.replacement_id); }), "cutover under a stale-epoch replacement plan is rejected");
  }

  // 3c. A candidate awaiting revalidation cannot take authority until it revalidates.
  {
    EngineResidency rt(g_clock);
    ReadinessProfileId p; EngineIncarnationId oldi, cand;
    two_incarnations(rt, p, oldi, cand);
    rt.advance_epoch();
    er_test::publish_reference_evidence(rt, cand, rt.current_epoch());
    ReplacementPlan r = rt.begin_replacement(plan_for(rt, oldi, cand));
    CHECK(!ok([&] { rt.commit_cutover(r.replacement_id); }), "cutover to a candidate awaiting revalidation is rejected");
    rt.revalidate(cand);
    CHECK(ok([&] { rt.commit_cutover(r.replacement_id); }), "cutover after the candidate revalidated is accepted");
  }

  // 4. The old incarnation retires only after the cutover and once its admitted uses closed.
  {
    EngineResidency rt(g_clock);
    ReadinessProfileId p; EngineIncarnationId oldi, cand;
    two_incarnations(rt, p, oldi, cand);
    ServingUseToken held = rt.acquire_serving_use(want(rt, oldi, p), "t");
    ReplacementPlan r = rt.begin_replacement(plan_for(rt, oldi, cand));
    CHECK(!ok([&] { rt.retire_old(r.replacement_id); }), "retire before the cutover is rejected");
    CHECK(is_current(rt, oldi), "old incarnation keeps serving authority until the cutover");
    CHECK(ok([&] { rt.commit_cutover(r.replacement_id); }), "cutover accepted");
    CHECK(!ok([&] { rt.retire_old(r.replacement_id); }), "retire with an admitted use outstanding is rejected");
    CHECK(ok([&] { rt.release_serving_use(held, WorkOutcome::COMPLETED, "done"); }), "admitted use completes after the cutover");
    CHECK(ok([&] { rt.retire_old(r.replacement_id); }), "retire after the old drained is accepted");
  }

  // 5. Fencing a worker closes the uses admitted on its incarnation.
  {
    EngineResidency rt(g_clock);
    ReadinessProfileId p; ReadinessProfile pf;
    er_test::seed_engine(rt, p, pf);
    EngineIncarnationId inc = er_test::register_worker(rt, 1, 1);
    er_test::publish_reference_evidence(rt, inc, rt.current_epoch());
    ServingUseToken held = rt.acquire_serving_use(want(rt, inc, p), "t");
    CHECK(rt.active_use_count() == 1, "one use admitted");
    rt.fence_worker(WorkerId(1), WorkerBootId(1), "worker died");
    CHECK(rt.active_use_count() == 0, "fenced worker's admitted use leaves the active-use count");
    CHECK(!ok([&] { rt.release_serving_use(held, WorkOutcome::COMPLETED, "late"); }), "late release of the closed use has no effect");
  }

  // 6. A fenced incarnation is never brought back to serving authority.
  {
    EngineResidency rt(g_clock);
    ReadinessProfileId p; ReadinessProfile pf;
    er_test::seed_engine(rt, p, pf);
    EngineIncarnationId inc = er_test::register_worker(rt, 1, 1);
    er_test::publish_reference_evidence(rt, inc, rt.current_epoch());
    rt.fence_worker(WorkerId(1), WorkerBootId(1), "worker died");
    CHECK(!ok([&] { rt.mark_running(inc); }), "fenced incarnation cannot be marked running");
    CHECK(!ok([&] { rt.revalidate(inc); }), "fenced incarnation cannot be revalidated");
    CHECK(!ok([&] { rt.acquire_serving_use(want(rt, inc, p), "t"); }), "fenced incarnation admits no serving use");
    CHECK(rt.incarnation_is_fenced(inc), "incarnation stays fenced");
  }

  std::printf("regression tests failures=%d\n", er_test::g_failures);
  return er_test::return_code();
}
