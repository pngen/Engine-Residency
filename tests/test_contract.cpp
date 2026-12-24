// Contract tests: what the runtime, its store and the coordinator promise.
// Usage: er_test_contract [--only CASE]
#include "child_process.hpp"
#include "coordinator_client.hpp"
#include "testutil.hpp"

#include "engine_residency/clock.hpp"
#include "engine_residency/persistence.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#undef CHECK
using namespace er_proc;

namespace {

int failures = 0;
void check(bool ok, const char* what, int line) {
  if (!ok) { std::printf("FAIL line %d: %s\n", line, what); ++failures; }
}
#define CHECK(x) check((x), #x, __LINE__)
#define REQUIRE(x) do { if (!(x)) { check(false, #x, __LINE__); return; } } while (0)

struct Case { const char* name; void (*run)(); };
std::vector<Case>& cases() { static std::vector<Case> c; return c; }
struct Register { Register(const char* n, void (*f)()) { cases().push_back({n, f}); } };
#define CASE(name) void name(); const Register reg_##name(#name, name); void name()

bool refuses(const std::function<void()>& f) {
  try { f(); } catch (const DomainError&) { return true; }
  return false;
}

// The reference engine with a clock that stands still.
struct Stand {
  explicit Stand(const RuntimeOptions& o = {}) : rt(clock, o) { er_test::seed_engine(rt, profile, seeded); }
  EngineIncarnationId worker(std::uint64_t id, std::uint64_t boot = 1) { return er_test::register_worker(rt, id, boot); }
  void prove(EngineIncarnationId inc) { er_test::publish_reference_evidence(rt, inc, rt.current_epoch()); }
  EngineIncarnationId ready(std::uint64_t id, std::uint64_t boot = 1) { const auto inc = worker(id, boot); prove(inc); return inc; }
  EngineIncarnation of(EngineIncarnationId id) { for (const auto& i : rt.incarnations()) if (i.incarnation_id == id) return i; return {}; }
  ReadinessOutcome outcome(EngineIncarnationId inc) { return rt.evaluate_readiness(inc, profile).outcome; }
  ActivationRecord activate(EngineIncarnationId inc, std::uint64_t slot = 1) {
    ActivationRequest r;
    r.incarnation_id = inc; r.engine_id = EngineId(1); r.profile_id = profile; r.slot_id = EngineSlotId(slot);
    r.readiness_generation = rt.current_readiness_generation(inc); r.caller_authority = rt.current_authority();
    return rt.activate(r);
  }
  ServingUseToken acquire(EngineIncarnationId inc, std::uint64_t activation = 0) {
    ServingUseToken t;
    t.incarnation_id = inc; t.profile_id = profile; t.readiness_generation = rt.current_readiness_generation(inc);
    t.activation_generation = ActivationGeneration(activation);
    return rt.acquire_serving_use(t, "test");
  }
  void release(const ServingUseToken& t) { rt.release_serving_use(t, WorkOutcome::COMPLETED, "done"); }
  ReplacementPlan replacement(EngineIncarnationId old, EngineIncarnationId cand) {
    ReplacementPlan p;
    p.engine_id = EngineId(1); p.old_incarnation = old; p.candidate_incarnation = cand;
    p.epoch = rt.current_epoch(); p.authority = rt.current_authority();
    return rt.begin_replacement(p);
  }
  ComponentEvidence evidence(EngineIncarnationId inc, ComponentCategory c, ComponentState s, const std::string& subject) {
    ComponentEvidence e;
    e.incarnation_id = inc; e.category = c; e.state = s; e.subject = subject; e.namespace_ = "er"; e.provenance = Provenance::MEASURED;
    e.model_generation = ModelGeneration(1); e.kv_capacity_generation = KvCapacityGeneration(1); e.kernel_generation = KernelGeneration(1);
    e.graph_generation = GraphGeneration(1); e.compatibility = CompatibilityKey::with_namespace("ref/v1"); e.coordinator_epoch = rt.current_epoch();
    return e;
  }
  std::uint32_t standby() { StandbyPoolPolicy p; p.engine_id = EngineId(1); p.target_standby = 4; return rt.reconcile_standby(p).eligible; }

  ManualClock clock{1000};
  EngineResidency rt;
  ReadinessProfileId profile;
  ReadinessProfile seeded;
};

}  // namespace

// ------------------------------------------------------------------ authority
CASE(an_old_epoch_activates_nothing) {
  Stand s;
  const auto a = s.ready(1);
  s.rt.advance_epoch();
  CHECK(refuses([&] { s.activate(a); }));
}
CASE(a_replaced_incarnation_does_not_come_back) {
  Stand s;
  const auto a = s.ready(1), b = s.ready(2);
  s.rt.commit_cutover(s.replacement(a, b).replacement_id);
  CHECK(refuses([&] { s.activate(a); }));
  CHECK(!s.of(a).is_current);
}
CASE(revalidation_needs_fresh_evidence) {
  Stand s;
  const auto a = s.ready(1);
  s.rt.advance_epoch();
  CHECK(refuses([&] { s.rt.revalidate(a); }));
  CHECK(s.outcome(a) != ReadinessOutcome::READY);
  s.prove(a);
  s.rt.revalidate(a);
  CHECK(s.outcome(a) == ReadinessOutcome::READY);
}
CASE(a_survivor_does_not_displace_the_current) {
  Stand s;
  const auto a = s.ready(1), b = s.ready(2);
  s.rt.advance_epoch();
  s.prove(a);
  s.prove(b);
  s.rt.revalidate(a);
  s.rt.revalidate(b);
  CHECK(s.of(a).is_current && !s.of(b).is_current);
}
CASE(a_new_configuration_needs_revalidation) {
  Stand s;
  const auto a = s.ready(1);
  s.rt.update_engine_config(EngineId(1), EngineConfigGeneration(2), "test");
  CHECK(s.outcome(a) != ReadinessOutcome::READY);
  CHECK(refuses([&] { s.acquire(a); }));
}
CASE(a_newer_boot_ends_the_older_one) {
  Stand s;
  const auto old = s.ready(1, 1);
  s.worker(1, 2);
  CHECK(s.rt.incarnation_is_fenced(old));
  CHECK(refuses([&] { s.rt.issue_registration_permit(WorkerId(1), WorkerBootId(1), SourceId(1), SourceBootId(1)); }));
}
CASE(a_registration_starts_with_its_own_state) {
  Stand s;
  EngineIncarnation inc;
  inc.engine_id = EngineId(1); inc.worker_id = WorkerId(1); inc.worker_boot = WorkerBootId(1);
  inc.state.activation = ActivationState::ACTIVE;
  const auto r = s.rt.register_incarnation(inc, s.rt.issue_registration_permit(WorkerId(1), WorkerBootId(1), SourceId(1), SourceBootId(1)));
  CHECK(r.state.activation == ActivationState::INACTIVE);
}
CASE(a_definition_does_not_go_back) {
  Stand s;
  EngineDefinition d = s.rt.engines()[0];
  d.config_generation = EngineConfigGeneration(3);
  s.rt.define_engine(d);
  d.config_generation = EngineConfigGeneration(2);
  CHECK(refuses([&] { s.rt.define_engine(d); }));
}
CASE(a_chosen_profile_id_is_free) {
  Stand s;
  ReadinessProfile p = s.seeded;
  p.profile_id = ReadinessProfileId(2); p.name = "explicit";
  s.rt.define_profile(p);
  p.profile_id = ReadinessProfileId(); p.profile_generation = ReadinessProfileGeneration(); p.name = "chosen";
  CHECK(s.rt.define_profile(p).profile_id != ReadinessProfileId(2));
  CHECK(s.rt.profiles().size() == 3);
}

// ------------------------------------------------------------------ evidence
CASE(newer_evidence_counts_at_the_same_instant) {
  Stand s;
  const auto a = s.ready(1);
  s.rt.publish_component(s.evidence(a, ComponentCategory::MODEL, ComponentState::FAILED, "reference-model"));
  CHECK(s.outcome(a) == ReadinessOutcome::BLOCKED);
}
CASE(evidence_does_not_run_out) {
  RuntimeOptions o;
  o.max_component_evidence = 10;
  Stand s(o);
  const auto a = s.ready(1);
  for (int i = 0; i < 50; ++i) s.rt.publish_component(s.evidence(a, ComponentCategory::WARMUP, ComponentState::VERIFIED, "warmup"));
  CHECK(s.outcome(a) == ReadinessOutcome::READY);
}
CASE(evidence_names_its_own_worker) {
  Stand s;
  const auto a = s.ready(1, 3);
  auto e = s.evidence(a, ComponentCategory::WARMUP, ComponentState::VERIFIED, "warmup");
  e.worker_boot = WorkerBootId(2);
  CHECK(refuses([&] { s.rt.publish_component(e); }));
}
CASE(unknown_enumerators_are_refused) {
  Stand s;
  const auto a = s.ready(1);
  CHECK(refuses([&] { s.rt.publish_component(s.evidence(a, static_cast<ComponentCategory>(99), ComponentState::VERIFIED, "x")); }));
}
CASE(a_profile_flag_is_a_requirement) {
  Stand s;
  ReadinessProfile p;
  p.profile_id = ReadinessProfileId(5); p.engine_id = EngineId(1); p.warmup_required = true;
  ProfileRequirement r;
  r.category = ComponentCategory::MODEL; r.min_state = ComponentState::VERIFIED;
  p.requirements = {r};
  s.rt.define_profile(p);
  const auto a = s.worker(1);
  er_test::publish_reference_evidence(s.rt, a, s.rt.current_epoch(), /*warmup=*/false);
  CHECK(s.rt.evaluate_readiness(a, p.profile_id).outcome == ReadinessOutcome::BLOCKED);
}
CASE(a_warmup_for_another_profile_does_not_count) {
  Stand s;
  const auto a = s.worker(1);
  er_test::publish_reference_evidence(s.rt, a, s.rt.current_epoch(), /*warmup=*/false);
  auto e = s.evidence(a, ComponentCategory::WARMUP, ComponentState::VERIFIED, "warmup");
  e.profile_id = ReadinessProfileId(77);
  s.rt.publish_component(e);
  CHECK(s.outcome(a) == ReadinessOutcome::BLOCKED);
}
CASE(known_capacity_must_be_enough) {
  Stand s;
  const auto a = s.ready(1);
  auto e = s.evidence(a, ComponentCategory::KV_CAPACITY, ComponentState::BOUND, "kv-main");
  e.size_bytes = 10;  // entries; the profile needs 1024
  s.rt.publish_component(e);
  CHECK(s.outcome(a) == ReadinessOutcome::BLOCKED);
}
CASE(an_optional_misfit_does_not_block) {
  Stand s;
  ReadinessProfile p = s.seeded;
  ProfileRequirement r;
  r.category = ComponentCategory::ADAPTER; r.kind = RequirementKind::OPTIONAL; r.generation_family = GenerationFamily::ADAPTER;
  p.requirements.push_back(r);
  p.profile_generation = ReadinessProfileGeneration(2);
  s.rt.define_profile(p);
  const auto a = s.ready(1);
  auto e = s.evidence(a, ComponentCategory::ADAPTER, ComponentState::VERIFIED, "adapter");
  e.adapter_generation = AdapterGeneration(9);
  s.rt.publish_component(e);
  CHECK(s.outcome(a) == ReadinessOutcome::READY);
}

// ------------------------------------------------------------------ bounds
CASE(permits_do_not_run_out) {
  RuntimeOptions o;
  o.max_registration_permits = 2;
  Stand s(o);
  for (std::uint64_t b = 1; b <= 5; ++b) s.worker(1, b);
  CHECK(s.rt.incarnations().size() == 5);
}
CASE(ended_incarnations_do_not_fill_the_bound) {
  RuntimeOptions o;
  o.max_incarnations = 2;
  Stand s(o);
  for (std::uint64_t b = 1; b <= 5; ++b) { s.worker(1, b); s.rt.fence_worker(WorkerId(1), WorkerBootId(b), "ended"); }
  s.worker(2);
}
CASE(cost_samples_do_not_run_out) {
  RuntimeOptions o;
  o.max_cost_samples = 4;
  Stand s(o);
  CostComponent c;
  c.name = "warmup"; c.measured_ns = 5; c.provenance = Provenance::MEASURED;
  for (int i = 0; i < 10; ++i) CHECK(s.rt.aggregate_recovery_cost({c}, RecoveryAction::WARM_COLD, "SEQUENTIAL").total_ns == 5);
}

// ------------------------------------------------------------------ serving use, drain, slots
CASE(concurrency_is_limited_as_defined) {
  Stand s;
  EngineDefinition d = s.rt.engines()[0];
  d.max_concurrency = 1;
  s.rt.define_engine(d);
  const auto a = s.ready(1);
  const auto t = s.acquire(a);
  CHECK(refuses([&] { s.acquire(a); }));
  s.release(t);
  s.release(s.acquire(a));
}
CASE(a_stale_activation_generation_admits_nothing) {
  Stand s;
  const auto a = s.ready(1);
  const auto first = s.activate(a).activation_generation.raw();
  s.activate(a);
  CHECK(refuses([&] { s.acquire(a, first); }));
}
CASE(an_old_use_generation_releases_nothing) {
  Stand s;
  const auto a = s.ready(1);
  auto t = s.acquire(a);
  t.use_generation = ServingUseGeneration(t.use_generation.raw() + 1);
  CHECK(refuses([&] { s.release(t); }));
  CHECK(s.rt.active_use_count() == 1);
}
CASE(a_drain_reports_its_open_uses) {
  Stand s;
  const auto a = s.ready(1);
  const auto t = s.acquire(a);
  s.rt.request_drain(a);
  CHECK(s.rt.drain_state(a).active_use == 1);
  CHECK(refuses([&] { s.rt.acknowledge_backend_cleanup(a); }));
  s.release(t);
  s.rt.acknowledge_backend_cleanup(a);
  CHECK(s.rt.drain_state(a).phase == DrainPhase::DRAINED);
}
CASE(a_completed_drain_stays_complete) {
  Stand s;
  const auto a = s.ready(1);
  s.rt.request_drain(a);
  s.rt.acknowledge_backend_cleanup(a);
  s.rt.request_drain(a);
  CHECK(s.rt.drain_state(a).phase == DrainPhase::DRAINED);
  CHECK(refuses([&] { s.rt.mark_running(a); }));
  CHECK(refuses([&] { s.rt.revalidate(a); }));
}
CASE(a_retired_incarnation_is_not_drained_back) {
  Stand s;
  const auto a = s.ready(1), b = s.ready(2);
  const auto r = s.replacement(a, b);
  s.rt.commit_cutover(r.replacement_id);
  s.rt.retire_old(r.replacement_id);
  CHECK(refuses([&] { s.rt.request_drain(a); }));
  CHECK(s.of(a).state.lifecycle == ProcessLifecycle::RETIRED);
}
CASE(a_slot_is_free_after_its_holder_drained) {
  Stand s;
  const auto a = s.ready(1), b = s.ready(2);
  s.activate(a);
  CHECK(refuses([&] { s.activate(b); }));
  s.rt.request_drain(a);
  s.rt.acknowledge_backend_cleanup(a);
  CHECK(s.activate(b).current);
}
CASE(only_validated_incarnations_stand_by) {
  Stand s;
  const auto a = s.ready(1), b = s.ready(2);
  CHECK(s.standby() == 2);
  s.rt.commit_cutover(s.replacement(a, b).replacement_id);
  CHECK(s.standby() == 1);  // the replaced one serves no more
  s.rt.advance_epoch();
  CHECK(s.standby() == 0);
}

// ------------------------------------------------------------------ preparation and replacement
CASE(a_plan_is_used_as_it_was_made) {
  Stand s;
  const auto a = s.ready(1);
  auto plan = s.rt.create_preparation_plan(a, s.profile, DesiredResidency::WARM);
  plan.profile_id = ReadinessProfileId(99);
  CHECK(s.rt.begin_preparation(plan).profile_id == s.profile);
}
CASE(a_plan_names_what_is_missing) {
  Stand s;
  const auto a = s.ready(1);
  s.rt.publish_component(s.evidence(a, ComponentCategory::KERNEL, ComponentState::FAILED, "er-reference-kernel"));
  const auto plan = s.rt.create_preparation_plan(a, s.profile, DesiredResidency::WARM);
  REQUIRE(plan.steps.size() == 1);
  CHECK(plan.steps[0].action == PreparationAction::BIND_KERNEL && plan.steps[0].category == ComponentCategory::KERNEL);
}
CASE(an_attempt_ends_with_its_epoch) {
  Stand s;
  const auto a = s.ready(1);
  s.rt.begin_preparation(s.rt.create_preparation_plan(a, s.profile, DesiredResidency::WARM));
  s.rt.advance_epoch();
  s.prove(a);
  s.rt.revalidate(a);
  const auto next = s.rt.begin_preparation(s.rt.create_preparation_plan(a, s.profile, DesiredResidency::WARM));
  CHECK(s.rt.complete_preparation(next.attempt_id).published_ready);
}
CASE(a_candidate_prepares_before_the_cutover) {
  Stand s;
  s.ready(1);
  const auto b = s.ready(2);
  CHECK(!s.of(b).is_current);
  const auto a = s.rt.begin_preparation(s.rt.create_preparation_plan(b, s.profile, DesiredResidency::WARM));
  CHECK(s.rt.complete_preparation(a.attempt_id).published_ready);
}
CASE(an_incarnation_is_replaced_once) {
  Stand s;
  const auto a = s.ready(1), b = s.ready(2), c = s.ready(3);
  const auto first = s.replacement(a, b), second = s.replacement(a, c);
  s.rt.commit_cutover(first.replacement_id);
  CHECK(refuses([&] { s.rt.commit_cutover(second.replacement_id); }));
  CHECK(s.of(b).is_current && !s.of(c).is_current);
}

// ------------------------------------------------------------------ economics
CASE(a_sum_is_as_known_as_its_parts) {
  Stand s;
  CostComponent measured, estimated, unknown;
  measured.measured_ns = 5; measured.provenance = Provenance::MEASURED;
  estimated.estimated_ns = 5; estimated.provenance = Provenance::ESTIMATED;
  const auto sum = [&](std::vector<CostComponent> c) { return s.rt.aggregate_recovery_cost(std::move(c), RecoveryAction::WARM_COLD, "SEQUENTIAL").provenance; };
  CHECK(sum({measured}) == Provenance::MEASURED);
  CHECK(sum({measured, estimated}) == Provenance::ESTIMATED);
  CHECK(sum({measured, unknown}) == Provenance::UNKNOWN);
}
CASE(an_unknown_cost_is_not_the_cheapest) {
  Stand s;
  CostComponent known;
  known.measured_ns = 5; known.provenance = Provenance::MEASURED;
  const auto a = s.rt.aggregate_recovery_cost({CostComponent{}}, RecoveryAction::REUSE_WARM, "SEQUENTIAL");
  const auto b = s.rt.aggregate_recovery_cost({known}, RecoveryAction::WARM_COLD, "SEQUENTIAL");
  CHECK(s.rt.compare_recovery_costs({a, b}).selected_index == 1);
}

// ------------------------------------------------------------------ store
CASE(fences_survive_a_restart) {
  Stand s;
  s.worker(1, 1);
  s.rt.fence_worker(WorkerId(1), WorkerBootId(1), "died");
  s.rt.fence_worker(WorkerId(8), WorkerBootId(8), "never registered");
  Stand next;
  next.rt.load(s.rt.serialize());
  for (std::uint64_t w : {1u, 8u})
    CHECK(refuses([&] { next.rt.issue_registration_permit(WorkerId(w), WorkerBootId(w), SourceId(1), SourceBootId(1)); }));
}
CASE(identities_do_not_return_after_restarts) {
  Stand a, b, c;
  a.worker(1);
  b.rt.load(a.rt.serialize());
  const auto second = b.worker(2);
  c.rt.load(b.rt.serialize());
  const auto third = c.worker(3);
  CHECK(second != third);
  CHECK(c.rt.incarnations().size() == 3);
}
CASE(the_epoch_does_not_go_back) {
  Stand s, old;
  s.rt.advance_epoch();
  s.rt.advance_epoch();
  s.rt.load(old.rt.serialize());
  CHECK(s.rt.current_epoch().raw() == 3);
}
CASE(a_load_leaves_no_live_state_behind) {
  Stand s, old;
  s.acquire(s.ready(1));
  s.rt.load(old.rt.serialize());
  CHECK(s.rt.active_use_count() == 0);
}
CASE(a_drain_survives_a_restart) {
  Stand s, next;
  const auto a = s.ready(1);
  s.rt.request_drain(a);
  next.rt.load(s.rt.serialize());
  CHECK(next.rt.drain_state(a).admission_fenced);
  next.prove(a);
  CHECK(refuses([&] { next.rt.revalidate(a); }));
}
CASE(an_inconsistent_store_is_refused) {
  Stand s;
  PersistentState st;
  std::string error;
  st.engines = {s.rt.engines()[0], s.rt.engines()[0]};
  PersistentState out;
  CHECK(!deserialize_persistent_state(serialize_persistent_state(st), out, error));
  st.engines.pop_back();
  CHECK(deserialize_persistent_state(serialize_persistent_state(st), out, error));
  EngineIncarnation orphan;
  orphan.incarnation_id = EngineIncarnationId(5); orphan.engine_id = EngineId(9);
  st.incarnations = {orphan};
  CHECK(!deserialize_persistent_state(serialize_persistent_state(st), out, error));
}
CASE(a_version_2_store_is_read) {
  Stand s, next;
  s.ready(1);
  std::string blob = s.rt.serialize();
  if (blob[4] != 2) {
    // Version 2 ends before the id high water and the (empty) list of fences.
    blob.resize(blob.size() - 8 - 12);
    blob[4] = 2;
    std::uint64_t h = 1469598103934665603ULL;
    for (const char c : blob) { h ^= static_cast<unsigned char>(c); h *= 1099511628211ULL; }
    for (int i = 0; i < 8; ++i) blob.push_back(static_cast<char>((h >> (8 * i)) & 0xFF));
  }
  next.rt.load(blob);
  CHECK(next.rt.incarnations().size() == 1);
}

// ------------------------------------------------------------------ coordinator
namespace {
const std::string kCoordinator = ER_COORDINATOR_LOCATION;
struct Service {
  explicit Service(const std::string& state = {}) : port(process.start_coordinator(kCoordinator, state)), up(port != 0 && ctl.connect(port)) {}
  // A registered worker with complete evidence.
  bool join(Client& w, const std::string& id, const std::string& boot = "1") { return w.connect(port) && w.enroll(id, boot).ok() && w.publish_all(); }
  Reply drain_state(const std::string& inc) { return ctl.call(MessageType::QUERY_DRAIN, {{"incarnation_id", inc}}); }
  // The answer to a command that the worker sees meanwhile.
  Reply during(MessageType t, Fields f, const std::function<void()>& worker) {
    auto r = std::async(std::launch::async, [&] { return ctl.call(t, f); });
    worker();
    return r.get();
  }
  Child process;
  int port;
  Client ctl;
  bool up;
};
std::string content(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
}  // namespace

CASE(no_client_chooses_the_file) {
  const StateFile victim("victim");
  std::ofstream(victim.path(), std::ios::binary) << "precious";
  Service s;
  REQUIRE(s.up);
  CHECK(!s.ctl.call(MessageType::SAVE, {{"path", victim.path()}}).ok());
  CHECK(content(victim.path()) == "precious");
}
CASE(a_damaged_state_is_not_replaced) {
  const StateFile f("damaged");
  std::ofstream(f.path(), std::ios::binary) << "not a state";
  Child c;
  CHECK(c.start_coordinator(kCoordinator, f.path()) == 0);
  CHECK(c.wait() == 1);
  CHECK(content(f.path()) == "not a state");
}
CASE(shutdown_ends_the_coordinator) {
  Service s;
  Client idle, w;
  REQUIRE(s.up && idle.connect(s.port) && s.join(w, "1") && w.call(MessageType::COMMAND_READY).ok());
  CHECK(s.ctl.call(MessageType::SHUTDOWN).ok());
  CHECK(s.process.wait() == 0);
}
CASE(a_crash_keeps_fences_and_starts_an_epoch) {
  const StateFile f("crash");
  std::string epoch;
  {
    Service s(f.path());
    Client w;
    REQUIRE(s.up && w.connect(s.port) && w.enroll("1", "1").ok());
    CHECK(s.ctl.call(MessageType::FENCE_WORKER, {{"worker_id", "1"}, {"worker_boot", "1"}}).ok());
    epoch = s.ctl.call(MessageType::HELLO)["epoch"];
    s.process.kill();  // nothing asked for a save
  }
  Service s(f.path());
  Client w;
  REQUIRE(s.up && w.connect(s.port));
  CHECK(!w.enroll("1", "1").ok());
  CHECK(s.ctl.call(MessageType::HELLO)["epoch"] > epoch);
}
CASE(a_lost_worker_serves_no_more) {
  Service s;
  auto w = std::make_unique<Client>();
  REQUIRE(s.up && s.join(*w, "1"));
  const std::string inc = w->incarnation;
  const Fields use{{"incarnation_id", inc}};
  Reply r = s.ctl.call(MessageType::ACQUIRE_USE, use);
  CHECK(r.ok());
  s.ctl.call(MessageType::RELEASE_USE, {{"use_id", r["use_id"]}});
  w.reset();
  while (s.ctl.call(MessageType::QUERY_READINESS, use)["outcome"] == "READY") ::Sleep(1);
  CHECK(!s.ctl.call(MessageType::ACQUIRE_USE, use).ok());
}
CASE(a_worker_comes_back_under_its_boot) {
  Service s;
  auto w = std::make_unique<Client>();
  REQUIRE(s.up && s.join(*w, "1"));
  const std::string inc = w->incarnation;
  w.reset();
  while (s.ctl.call(MessageType::QUERY_READINESS, {{"incarnation_id", inc}})["outcome"] == "READY") ::Sleep(1);
  Client again;
  REQUIRE(again.connect(s.port) && again.enroll("1", "1").ok());
  CHECK(again.incarnation == inc);
  CHECK(!again.call(MessageType::REVALIDATE).ok());  // nothing is verified yet
  CHECK(again.publish_all() && again.call(MessageType::REVALIDATE).ok());
  CHECK(again.call(MessageType::QUERY_READINESS)["outcome"] == "READY");
}
CASE(the_uses_of_a_lost_client_are_closed) {
  Service s;
  Client w;
  auto user = std::make_unique<Client>();
  REQUIRE(s.up && s.join(w, "1") && user->connect(s.port));
  CHECK(user->call(MessageType::ACQUIRE_USE, {{"incarnation_id", w.incarnation}}).ok());
  CHECK(s.drain_state(w.incarnation)["total_active_use"] == "1");
  user.reset();
  while (s.drain_state(w.incarnation)["total_active_use"] != "0") ::Sleep(1);
}
CASE(evidence_comes_from_its_worker) {
  Service s;
  Client w;
  REQUIRE(s.up && s.join(w, "1"));
  CHECK(!s.ctl.publish(ComponentCategory::WARMUP, ComponentState::FAILED, "warmup", {{"incarnation_id", w.incarnation}}).ok());
  CHECK(w.call(MessageType::QUERY_READINESS)["outcome"] == "READY");
}
CASE(a_failed_cleanup_is_no_drain) {
  Service s;
  Client w;
  REQUIRE(s.up && s.join(w, "1") && w.call(MessageType::COMMAND_READY).ok() && s.process.wait_line("WORKER_COMMAND_READY"));
  const Reply r = s.during(MessageType::DRAIN, {{"target_incarnation", w.incarnation}, {"cmd_id", "1"}}, [&] { w.answer(MessageType::DRAIN_RESULT, {{"ok", "0"}}); });
  CHECK(!r.ok());
  CHECK(s.drain_state(w.incarnation)["drain_phase"] == "BACKEND_CLEANUP_PENDING");
}
CASE(a_failed_execution_is_no_success) {
  Service s;
  Client w;
  REQUIRE(s.up && s.join(w, "1") && w.call(MessageType::COMMAND_READY).ok() && s.process.wait_line("WORKER_COMMAND_READY"));
  const Fields f{{"target_incarnation", w.incarnation}, {"cmd_id", "1"}};
  CHECK(s.during(MessageType::EXECUTE, f, [&] { w.answer(MessageType::EXECUTION_RESULT, {{"ok", "1"}, {"parity", "ok"}}); }).ok());
  CHECK(!s.during(MessageType::EXECUTE, f, [&] { w.answer(MessageType::EXECUTION_RESULT, {{"ok", "0"}, {"parity", "mismatch"}}); }).ok());
}
CASE(an_answer_to_another_command_is_no_answer) {
  Service s;
  Client w;
  REQUIRE(s.up && s.join(w, "1") && w.call(MessageType::COMMAND_READY).ok() && s.process.wait_line("WORKER_COMMAND_READY"));
  const Fields f{{"target_incarnation", w.incarnation}, {"cmd_id", "7"}};
  CHECK(!s.during(MessageType::EXECUTE, f, [&] { w.answer(MessageType::EXECUTION_RESULT, {{"cmd_id", "6"}, {"ok", "1"}}); }).ok());
  CHECK(s.drain_state(w.incarnation)["total_active_use"] == "0");
}
CASE(authority_is_not_assumed) {
  Service s;
  Client w;
  REQUIRE(s.up && w.connect(s.port));
  CHECK(!w.call(MessageType::REGISTER, {{"label", "anonymous"}}).ok());
  CHECK(!w.enroll("1x", "1").ok());
  CHECK(w.enroll("1", "1").ok());
  CHECK(!w.call(MessageType::PUBLISH_COMPONENT, {{"category", "99"}, {"state", "5"}}).ok());
  CHECK(!s.ctl.call(MessageType::FENCE_WORKER).ok());
  CHECK(w.call(MessageType::QUERY_READINESS).ok());
}
CASE(a_line_break_adds_no_field) {
  const auto f = detail::parse_payload(detail::make_payload({{"detail", "x\nok=true"}}));
  CHECK(f.count("ok") == 0);
}
CASE(a_port_serves_one_coordinator) {
  Service s;
  REQUIRE(s.up);
  Child second;
  CHECK(second.start(kCoordinator, std::to_string(s.port)) && !second.wait_line("COORDINATOR_READY"));
  CHECK(second.wait() == 3);
}
CASE(wrong_arguments_are_refused) {
  for (const char* args : {"12x", "70000", "0 --state"}) {
    Child c;
    CHECK(c.start(kCoordinator, args) && !c.wait_line("COORDINATOR_READY"));
    CHECK(c.wait() == 2);
  }
}

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  const std::string only = argc == 3 && std::strcmp(argv[1], "--only") == 0 ? argv[2] : "";
  if ((argc != 1 && only.empty()) || !net::init()) return 2;
  int ran = 0;
  for (const Case& c : cases()) {
    if (!only.empty() && only != c.name) continue;
    const int before = failures;
    try { c.run(); } catch (const std::exception& e) { check(false, e.what(), 0); }
    if (failures != before) std::printf("FAIL %s\n", c.name);
    ++ran;
  }
  net::shutdown();
  std::printf("contract test: cases=%d failures=%d\n", ran, failures);
  return ran > 0 && failures == 0 ? 0 : 1;
}
