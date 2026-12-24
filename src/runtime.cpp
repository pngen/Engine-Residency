#include "engine_residency/runtime.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "engine_residency/persistence.hpp"
#include "detail/internal.hpp"

namespace engine_residency {

class EngineResidencyImpl {
 public:
  EngineResidencyImpl(Clock& c, RuntimeOptions o) : clock(c), opts(o) {}

  Clock& clock;
  RuntimeOptions opts;
  mutable std::shared_mutex mtx;

  AuthorityState authority;
  bool epoch_started{false};

  std::unordered_map<EngineId, EngineDefinition> engines;
  std::unordered_map<ReadinessProfileId, ReadinessProfile> profiles;
  std::unordered_map<EngineIncarnationId, EngineIncarnation> incarnations;
  std::unordered_map<EngineId, EngineIncarnationId> current_by_engine;
  std::unordered_map<EngineIncarnationId, std::vector<ComponentEvidence>> evidence;
  std::unordered_map<EngineIncarnationId, PreparationAttemptId> active_attempt;
  std::map<PreparationAttemptId, PreparationAttempt> attempts;  // finished ones are history, oldest first
  std::unordered_map<PreparationPlanId, PreparationPlan> plans;
  std::map<ServingUseId, ActiveUse> active_uses;  // released ones are history, oldest first
  std::uint64_t active_use_count{0};
  std::unordered_map<EngineIncarnationId, std::uint32_t> open_uses;
  std::size_t evidence_count{0};
  std::unordered_map<EngineSlotId, StandbySlot> slots;
  std::unordered_map<EnginePoolId, StandbyPoolPolicy> pools;
  std::map<ActivationId, ActivationRecord> activations;
  std::unordered_map<EngineIncarnationId, ActivationGeneration> activation_generation;
  std::unordered_map<EngineIncarnationId, DrainState> drains;
  std::unordered_map<ReplacementId, ReplacementPlan> replacement_plans;
  std::unordered_map<RegistrationPermitId, RegistrationPermit> permits;
  std::unordered_map<WorkerId, std::unordered_set<WorkerBootId>> fenced;
  std::vector<CostComponent> cost_history;

  std::uint64_t id_engine{0}, id_profile{0}, id_inc{0}, id_evid{0}, id_use{0};
  std::uint64_t id_attempt{0}, id_plan{0}, id_activation{0}, id_slot{0}, id_repl{0}, id_permit{0};

  CoordinatorEpoch ensure_epoch() {
    if (!epoch_started) { authority.epoch = CoordinatorEpoch(1); authority.authority = AuthorityGeneration(1); epoch_started = true; }
    return authority.epoch;
  }

  const EngineIncarnation* find_incc(EngineIncarnationId id) const {
    auto it = incarnations.find(id); return it == incarnations.end() ? nullptr : &it->second;
  }
  EngineIncarnation* find_inc(EngineIncarnationId id) {
    auto it = incarnations.find(id); return it == incarnations.end() ? nullptr : &it->second;
  }

  // A fenced, lost, failed or retired incarnation never regains serving authority.
  bool is_dead(const EngineIncarnation& inc) const {
    auto fi = fenced.find(inc.worker_id);
    return (fi != fenced.end() && fi->second.count(inc.worker_boot)) ||
           inc.state.health == HealthState::FENCED || inc.state.registration == RegistrationState::FENCED ||
           inc.state.lifecycle == ProcessLifecycle::LOST || inc.state.lifecycle == ProcessLifecycle::FAILED ||
           inc.state.lifecycle == ProcessLifecycle::RETIRED;
  }

  const std::vector<ComponentEvidence>& evidence_of(EngineIncarnationId id) const {
    static const std::vector<ComponentEvidence> kNone;
    auto it = evidence.find(id); return it == evidence.end() ? kNone : it->second;
  }
  std::uint32_t uses_of(EngineIncarnationId id) const {
    auto it = open_uses.find(id); return it == open_uses.end() ? 0 : it->second;
  }
  bool admission_fenced(EngineIncarnationId id) const {
    auto it = drains.find(id); return it != drains.end() && it->second.admission_fenced;
  }

  // Readiness as authority sees it: evidence counts only for an incarnation that
  // is live, not draining and validated under the current epoch and configuration.
  ReadinessResult readiness(const EngineIncarnation& inc, const ReadinessProfile& prof) const {
    if (prof.engine_id != inc.engine_id) throw_error(ErrorCode::IncompatibleProfile, "profile belongs to another engine");
    auto eit = engines.find(inc.engine_id);
    if (eit == engines.end()) throw_error(ErrorCode::UnknownEngine, "unknown engine");
    const bool stopped = is_dead(inc) || admission_fenced(inc.incarnation_id) || inc.state.lifecycle == ProcessLifecycle::DRAINING ||
                         inc.state.lifecycle == ProcessLifecycle::STOPPING || inc.state.lifecycle == ProcessLifecycle::STOPPED;
    ReadinessResult r;
    if (stopped || inc.state.recovery != RecoveryState::NOMINAL) {
      r.engine_id = inc.engine_id; r.engine_generation = inc.engine_generation;
      r.incarnation_id = inc.incarnation_id; r.incarnation_generation = inc.incarnation_generation;
      r.profile_id = prof.profile_id; r.profile_generation = prof.profile_generation;
      r.readiness_generation = inc.readiness_generation;
      r.outcome = stopped ? ReadinessOutcome::BLOCKED : ReadinessOutcome::REVALIDATION_REQUIRED;
      r.coherent_snapshot = false;
      r.detail = stopped ? "incarnation has ended or is draining" : "incarnation requires revalidation under current authority";
    } else {
      r = detail::evaluate_readiness(eit->second, prof, inc, evidence_of(inc.incarnation_id), clock.now_ns());
    }
    auto ag = activation_generation.find(inc.incarnation_id);
    if (ag != activation_generation.end()) r.activation_generation = ag->second;
    return r;
  }
  static bool serves(const ReadinessResult& r) {
    return r.outcome == ReadinessOutcome::READY || r.outcome == ReadinessOutcome::DEGRADED;
  }
  bool serves_any_profile(const EngineIncarnation& inc) const {
    return std::any_of(profiles.begin(), profiles.end(), [&](const auto& pk) {
      return pk.second.engine_id == inc.engine_id && serves(readiness(inc, pk.second));
    });
  }

  // The incarnation that holds serving authority for the engine now, if any.
  const EngineIncarnation* live_current(EngineId engine) const {
    auto it = current_by_engine.find(engine);
    const EngineIncarnation* inc = it == current_by_engine.end() ? nullptr : find_incc(it->second);
    return inc != nullptr && inc->is_current && !is_dead(*inc) && inc->state.recovery == RecoveryState::NOMINAL &&
           !admission_fenced(inc->incarnation_id) ? inc : nullptr;
  }

  // Nothing verified before counts until the incarnation has revalidated.
  void require_revalidation(EngineIncarnation& inc, RecoveryState state, const std::string& reason) {
    for (auto& e : evidence[inc.incarnation_id]) { e.state = ComponentState::REVALIDATION_REQUIRED; e.invalidation_reason = reason; }
    inc.state.recovery = state;
    inc.state.preparation = PreparationState::REVALIDATION_REQUIRED;
    inc.readiness_generation = inc.readiness_generation.next();
  }
  // An incarnation prepares while it is live and validated, also before it is
  // current: a replacement candidate proves readiness before the cutover.
  void require_preparable(const EngineIncarnation* inc) const {
    if (inc == nullptr) throw_error(ErrorCode::UnknownIncarnation, "unknown incarnation");
    if (is_dead(*inc) || admission_fenced(inc->incarnation_id) || inc->state.recovery != RecoveryState::NOMINAL)
      throw_error(ErrorCode::StaleIncarnation, "incarnation has ended, is draining or awaits revalidation");
  }
  void drop_attempts(EngineIncarnationId id) {
    active_attempt.erase(id);
    for (auto it = plans.begin(); it != plans.end();) it = it->second.incarnation_id == id ? plans.erase(it) : std::next(it);
  }

  // A drain is as far as its open uses and the backend acknowledgment allow.
  void settle_drain(EngineIncarnationId id) {
    auto it = drains.find(id);
    if (it == drains.end() || it->second.phase == DrainPhase::NONE) return;
    it->second.phase = uses_of(id) > 0 ? DrainPhase::ACTIVE_USE_REMAINING
                       : it->second.backend_cleanup_ack ? DrainPhase::DRAINED : DrainPhase::BACKEND_CLEANUP_PENDING;
    if (EngineIncarnation* inc = find_inc(id)) inc->state.drain = it->second.phase;
  }
  void close_use(ActiveUse& au, WorkOutcome outcome, const std::string& why) {
    au.released = true; au.outcome = outcome; au.released_at_ns = clock.now_ns(); au.detail = why;
    --active_use_count;
    auto it = open_uses.find(au.incarnation_id);
    if (--it->second == 0) open_uses.erase(it);
    settle_drain(au.incarnation_id);
  }
  // Uses admitted on an incarnation that ended can no longer be released by it.
  void end_uses(EngineIncarnationId id, const std::string& why) {
    for (auto& kv : active_uses) if (!kv.second.released && kv.second.incarnation_id == id) close_use(kv.second, WorkOutcome::FAILED, why);
  }

  void fence(WorkerId w, WorkerBootId b, const std::string& reason) {
    fenced[w].insert(b);
    for (auto& kv : incarnations) {
      EngineIncarnation& inc = kv.second;
      if (inc.worker_id != w || inc.worker_boot != b) continue;
      inc.state.health = HealthState::FENCED;
      inc.state.lifecycle = ProcessLifecycle::LOST;
      inc.state.activation = ActivationState::FENCED;
      inc.state.registration = RegistrationState::FENCED;
      inc.is_current = false;
      drop_attempts(inc.incarnation_id);
      end_uses(inc.incarnation_id, reason.empty() ? "worker fenced" : "worker fenced: " + reason);
    }
  }

  // Ended records are history: they take no place among the live ones, and the
  // oldest go when there are more than max_history.
  void trim_history() {
    std::size_t excess = active_uses.size() - static_cast<std::size_t>(active_use_count);
    for (auto it = active_uses.begin(); it != active_uses.end() && excess > opts.max_history;)
      if (it->second.released) { it = active_uses.erase(it); --excess; } else ++it;
    excess = attempts.size() - active_attempt.size();
    for (auto it = attempts.begin(); it != attempts.end() && excess > opts.max_history;) {
      auto act = active_attempt.find(it->second.incarnation_id);
      if (act == active_attempt.end() || act->second != it->first) { it = attempts.erase(it); --excess; } else ++it;
    }
    for (auto it = activations.begin(); it != activations.end() && activations.size() > opts.max_activation_records;)
      if (!it->second.current) it = activations.erase(it); else ++it;
  }
  void trim_dead_incarnations(std::size_t dead) {
    std::vector<EngineIncarnationId> ids;
    if (dead > opts.max_history) for (const auto& kv : incarnations) if (is_dead(kv.second)) ids.push_back(kv.first);
    std::sort(ids.begin(), ids.end());
    for (std::size_t i = 0; i < ids.size() && dead > opts.max_history; ++i, --dead) {
      evidence_count -= evidence_of(ids[i]).size();
      evidence.erase(ids[i]); drains.erase(ids[i]); activation_generation.erase(ids[i]); incarnations.erase(ids[i]);
    }
  }

  // What is accepted can also be stored: the store refuses longer texts.
  static void check_text(const std::string& s, const char* what) {
    if (s.size() > 1'000'000) throw_error(ErrorCode::BoundsExceeded, std::string(what) + " is too long");
  }

  // The attempt must be its incarnation's active attempt; a completed, cancelled,
  // rolled-back or superseded attempt is stale.
  std::unordered_map<EngineIncarnationId, PreparationAttemptId>::iterator require_active(const PreparationAttempt& a) {
    auto act = active_attempt.find(a.incarnation_id);
    if (act == active_attempt.end() || act->second != a.attempt_id) throw_error(ErrorCode::InvalidState, "attempt is not active");
    return act;
  }
};

// ---- EngineResidency facade ------------------------------------------------
EngineResidency::EngineResidency(Clock& clock, RuntimeOptions options)
    : impl_(std::make_unique<EngineResidencyImpl>(clock, options)) {
  impl_->ensure_epoch();
}
EngineResidency::~EngineResidency() = default;

EngineDefinition EngineResidency::define_engine(EngineDefinition def) {
  std::unique_lock lk(impl_->mtx);
  if (!def.engine_id.is_valid()) throw_error(ErrorCode::InvalidArgument, "engine id required");
  if (def.graph_required && def.graph_optional_fallback) throw_error(ErrorCode::InvalidArgument, "a required graph has no fallback");
  if (def.standby_target > 0 && !def.standby_eligible) throw_error(ErrorCode::InvalidArgument, "standby target without standby eligibility");
  for (const std::string* s : {&def.name, &def.model_name, &def.kernel_key, &def.tokenizer_key, &def.preparation_policy, &def.resource_claim_ref,
                               &def.compatibility.ns, &def.compatibility.value}) impl_->check_text(*s, "engine text");
  auto it = impl_->engines.find(def.engine_id);
  const bool known = it != impl_->engines.end();
  if (!def.engine_generation.is_valid()) def.engine_generation = known ? it->second.engine_generation.next() : EngineGeneration(++impl_->id_engine + 1);
  if (!def.config_generation.is_valid()) def.config_generation = known ? it->second.config_generation : EngineConfigGeneration(1);
  if (known && (def.engine_generation < it->second.engine_generation || def.config_generation < it->second.config_generation))
    throw_error(ErrorCode::StaleGeneration, "engine definition generation regression");
  if (!known && impl_->engines.size() >= impl_->opts.max_engines) throw_error(ErrorCode::BoundsExceeded, "max engines");
  const bool changed = known && (def.engine_generation != it->second.engine_generation || def.config_generation != it->second.config_generation);
  impl_->engines[def.engine_id] = def;
  if (changed) {
    for (auto& kv : impl_->incarnations)
      if (kv.second.engine_id == def.engine_id && !impl_->is_dead(kv.second)) impl_->require_revalidation(kv.second, RecoveryState::REVALIDATING, "engine redefined");
  }
  return def;
}

void EngineResidency::update_engine_config(EngineId engine_id, EngineConfigGeneration new_gen, const std::string& reason) {
  std::unique_lock lk(impl_->mtx);
  auto it = impl_->engines.find(engine_id);
  if (it == impl_->engines.end()) throw_error(ErrorCode::UnknownEngine, "unknown engine");
  if (new_gen.is_at_or_before(it->second.config_generation)) throw_error(ErrorCode::StaleGeneration, "config generation regression");
  it->second.config_generation = new_gen;
  // Nothing prepared under the old configuration is ready under the new one.
  for (auto& kv : impl_->incarnations)
    if (kv.second.engine_id == engine_id && !impl_->is_dead(kv.second)) impl_->require_revalidation(kv.second, RecoveryState::REVALIDATING, "configuration changed: " + reason);
}

ReadinessProfile EngineResidency::define_profile(ReadinessProfile profile) {
  std::unique_lock lk(impl_->mtx);
  if (impl_->engines.find(profile.engine_id) == impl_->engines.end()) throw_error(ErrorCode::UnknownEngine, "engine not defined");
  for (const std::string* s : {&profile.name, &profile.dtype, &profile.layout, &profile.compatibility.ns, &profile.compatibility.value}) impl_->check_text(*s, "profile text");
  for (const auto& r : profile.requirements)
    for (const std::string* s : {&r.subject, &r.description, &r.compatibility.ns, &r.compatibility.value}) impl_->check_text(*s, "requirement text");
  // An id chosen here never names a profile that exists.
  while (!profile.profile_id.is_valid()) {
    const ReadinessProfileId next(++impl_->id_profile + 1);
    if (impl_->profiles.count(next) == 0) profile.profile_id = next;
  }
  auto it = impl_->profiles.find(profile.profile_id);
  const bool known = it != impl_->profiles.end();
  if (!profile.profile_generation.is_valid()) profile.profile_generation = ReadinessProfileGeneration(1);
  if (known && it->second.engine_id != profile.engine_id) throw_error(ErrorCode::IncompatibleProfile, "profile id belongs to another engine");
  if (known && profile.profile_generation < it->second.profile_generation) throw_error(ErrorCode::StaleGeneration, "profile generation regression");
  if (!known) {
    const auto of_engine = std::count_if(impl_->profiles.begin(), impl_->profiles.end(), [&](const auto& pk) { return pk.second.engine_id == profile.engine_id; });
    if (static_cast<std::uint64_t>(of_engine) >= impl_->opts.max_profiles_per_engine) throw_error(ErrorCode::BoundsExceeded, "max profiles per engine");
  }
  ReadinessProfile& stored = impl_->profiles[profile.profile_id] = profile;
  return stored;
}

// ---- Registration/authority ----------------------------------------------
RegistrationPermit EngineResidency::issue_registration_permit(WorkerId w, WorkerBootId b, SourceId s, SourceBootId sb) {
  std::unique_lock lk(impl_->mtx);
  impl_->ensure_epoch();
  if (b.is_before(WorkerBootId(1))) throw_error(ErrorCode::InvalidArgument, "worker boot required");
  if (!w.is_valid()) throw_error(ErrorCode::InvalidArgument, "worker id required");
  // Fenced boots may not obtain a fresh permit, nor may a boot older than one
  // that this worker has had since.
  auto fi = impl_->fenced.find(w);
  if (fi != impl_->fenced.end()) for (const WorkerBootId& f : fi->second) if (b <= f) throw_error(ErrorCode::FencedWorker, "fenced worker boot");
  for (const auto& kv : impl_->incarnations)
    if (kv.second.worker_id == w && b < kv.second.worker_boot) throw_error(ErrorCode::FencedWorker, "a newer boot of this worker is registered");
  if (impl_->permits.size() >= impl_->opts.max_registration_permits) throw_error(ErrorCode::BoundsExceeded, "max permits");
  RegistrationPermit p;
  p.permit_id = RegistrationPermitId(++impl_->id_permit + 1);
  p.epoch = impl_->authority.epoch;
  (void)s; (void)sb;
  p.worker_id = w; p.worker_boot = b;
  p.sequence = ++impl_->authority.registration_counter;
  p.authority = impl_->authority.authority;
  p.consumed = false;
  impl_->permits[p.permit_id] = p;
  return p;
}

EngineIncarnation EngineResidency::register_incarnation(EngineIncarnation inc, RegistrationPermit permit) {
  std::unique_lock lk(impl_->mtx);
  impl_->ensure_epoch();
  auto pit = impl_->permits.find(permit.permit_id);
  if (pit == impl_->permits.end()) throw_error(ErrorCode::RegistrationRejected, "unknown permit");
  if (pit->second.worker_id != inc.worker_id || pit->second.worker_boot != inc.worker_boot)
    throw_error(ErrorCode::RegistrationRejected, "permit/worker mismatch");
  if (pit->second.epoch != impl_->authority.epoch) throw_error(ErrorCode::StaleEpoch, "permit epoch stale");
  auto fi = impl_->fenced.find(inc.worker_id);
  if (fi != impl_->fenced.end() && fi->second.count(inc.worker_boot)) throw_error(ErrorCode::FencedWorker, "fenced boot");
  auto eit = impl_->engines.find(inc.engine_id);
  if (eit == impl_->engines.end()) throw_error(ErrorCode::UnknownEngine, "unknown engine");
  // The incarnation is bound to the definition and configuration it was built for.
  if (!inc.engine_generation.is_valid()) inc.engine_generation = eit->second.engine_generation;
  if (!inc.config_generation.is_valid()) inc.config_generation = eit->second.config_generation;
  if (inc.engine_generation != eit->second.engine_generation || inc.config_generation != eit->second.config_generation)
    throw_error(ErrorCode::StaleGeneration, "incarnation built for another engine generation");
  impl_->check_text(inc.process.label, "process label"); impl_->check_text(inc.nfc, "incarnation text");
  // Reject an already-registered live incarnation for this worker+boot (duplicate).
  for (const auto& kv : impl_->incarnations) {
    if (kv.second.worker_id == inc.worker_id && kv.second.worker_boot == inc.worker_boot &&
        kv.second.state.lifecycle != ProcessLifecycle::LOST && kv.second.state.lifecycle != ProcessLifecycle::FAILED &&
        kv.second.state.lifecycle != ProcessLifecycle::RETIRED) {
      throw_error(ErrorCode::RegistrationRejected, "duplicate incarnation for boot");
    }
  }
  std::size_t live = 0;
  for (const auto& kv : impl_->incarnations) if (!impl_->is_dead(kv.second)) ++live;
  if (live >= impl_->opts.max_incarnations) throw_error(ErrorCode::BoundsExceeded, "max incarnations");
  impl_->trim_dead_incarnations(impl_->incarnations.size() - live);
  // A new boot is a new process: the worker's older ones have ended.
  std::vector<WorkerBootId> older;
  for (const auto& kv : impl_->incarnations)
    if (kv.second.worker_id == inc.worker_id && kv.second.worker_boot < inc.worker_boot && !impl_->is_dead(kv.second)) older.push_back(kv.second.worker_boot);
  for (const WorkerBootId& b : older) impl_->fence(inc.worker_id, b, "replaced by a newer boot");
  inc.incarnation_id = EngineIncarnationId(++impl_->id_inc + 1);
  inc.incarnation_generation = EngineIncarnationGeneration(1);
  inc.coordinator_epoch = impl_->authority.epoch;
  inc.authority_generation = impl_->authority.authority;
  inc.registration_permit = pit->first;
  inc.registration = RegistrationState::REGISTERED;
  // Its state begins here, whatever the caller presents; only the wish is taken.
  const DesiredResidency desired = inc.state.desired;
  inc.state = StateSet{};
  inc.state.desired = desired;
  inc.state.lifecycle = ProcessLifecycle::STARTING;
  inc.state.recovery = RecoveryState::NOMINAL;
  inc.state.registration = RegistrationState::REGISTERED;
  inc.readiness_generation = ReadinessGeneration(1);
  inc.last_activity_ns = impl_->clock.now_ns();
  // First incarnation for an engine becomes current; otherwise a candidate.
  inc.is_current = impl_->live_current(inc.engine_id) == nullptr;
  if (inc.is_current) impl_->current_by_engine[inc.engine_id] = inc.incarnation_id;
  EngineIncarnation& stored = impl_->incarnations[inc.incarnation_id] = inc;
  impl_->permits.erase(pit);  // consumed
  return stored;
}

void EngineResidency::mark_running(EngineIncarnationId inc_id) {
  std::unique_lock lk(impl_->mtx);
  EngineIncarnation* inc = impl_->find_inc(inc_id);
  if (inc == nullptr) throw_error(ErrorCode::UnknownIncarnation, "unknown incarnation");
  if (impl_->is_dead(*inc)) throw_error(ErrorCode::FencedWorker, "fenced or retired incarnation");
  if (inc->state.lifecycle != ProcessLifecycle::REGISTERING && inc->state.lifecycle != ProcessLifecycle::STARTING &&
      inc->state.lifecycle != ProcessLifecycle::RUNNING) throw_error(ErrorCode::InvalidState, "a draining incarnation does not start again");
  inc->state.lifecycle = ProcessLifecycle::RUNNING;
  inc->state.health = HealthState::HEALTHY;
  inc->last_activity_ns = impl_->clock.now_ns();
}

void EngineResidency::revalidate(EngineIncarnationId inc_id) {
  std::unique_lock lk(impl_->mtx);
  EngineIncarnation* inc = impl_->find_inc(inc_id);
  if (inc == nullptr) throw_error(ErrorCode::UnknownIncarnation, "unknown incarnation");
  if (impl_->is_dead(*inc)) throw_error(ErrorCode::FencedWorker, "fenced or retired incarnation");
  if (impl_->admission_fenced(inc_id) || (inc->state.lifecycle != ProcessLifecycle::STARTING && inc->state.lifecycle != ProcessLifecycle::RUNNING))
    throw_error(ErrorCode::InvalidState, "a draining incarnation is not revalidated");
  const EngineIncarnation* current = impl_->live_current(inc->engine_id);
  const RecoveryState before = inc->state.recovery;
  inc->state.recovery = RecoveryState::NOMINAL;
  if (!impl_->serves_any_profile(*inc)) {
    inc->state.recovery = before;
    throw_error(ErrorCode::InvalidState, "no profile is satisfied by evidence of the current epoch");
  }
  const EngineDefinition& def = impl_->engines.at(inc->engine_id);
  inc->engine_generation = def.engine_generation;
  inc->config_generation = def.config_generation;
  inc->coordinator_epoch = impl_->authority.epoch;
  inc->authority_generation = impl_->authority.authority;
  inc->state.preparation = PreparationState::PREPARED;
  inc->state.lifecycle = ProcessLifecycle::RUNNING;
  inc->state.health = HealthState::HEALTHY;
  // Another incarnation that serves keeps its authority.
  inc->is_current = current == nullptr || current == inc;
  if (inc->is_current) impl_->current_by_engine[inc->engine_id] = inc->incarnation_id;
  inc->readiness_generation = inc->readiness_generation.next();
}

void EngineResidency::suspend(EngineIncarnationId inc_id, const std::string& reason) {
  std::unique_lock lk(impl_->mtx);
  EngineIncarnation* inc = impl_->find_inc(inc_id);
  if (inc == nullptr) throw_error(ErrorCode::UnknownIncarnation, "unknown incarnation");
  if (impl_->is_dead(*inc)) return;
  impl_->drop_attempts(inc_id);
  impl_->require_revalidation(*inc, RecoveryState::AWAITING_AUTHORITY, reason);
  inc->is_current = false;
}

void EngineResidency::fence_worker(WorkerId w, WorkerBootId b, const std::string& reason) {
  std::unique_lock lk(impl_->mtx);
  if (!w.is_valid() || !b.is_valid()) throw_error(ErrorCode::InvalidArgument, "worker id and boot required");
  impl_->fence(w, b, reason);
}

CoordinatorEpoch EngineResidency::advance_epoch() {
  std::unique_lock lk(impl_->mtx);
  impl_->ensure_epoch();
  impl_->authority.epoch = impl_->authority.epoch.next();
  impl_->authority.authority = impl_->authority.authority.next();
  // Conservative: all surviving incarnations must revalidate; no dynamic READY survives.
  for (auto& kv : impl_->incarnations) {
    if (impl_->is_dead(kv.second)) continue;
    impl_->require_revalidation(kv.second, RecoveryState::REVALIDATING, "coordinator epoch advanced");
    kv.second.is_current = false;
    if (kv.second.state.activation == ActivationState::ACTIVE) kv.second.state.activation = ActivationState::INACTIVE;
  }
  // Attempts, plans, permits and activations of the old epoch have no effect any more.
  impl_->active_attempt.clear();
  impl_->plans.clear();
  impl_->permits.clear();
  for (auto& kv : impl_->activations) kv.second.current = false;
  // Epoch advance resets serving authority: previously-assigned standby slots are
  // released so revalidated incarnations can be re-authorized under the new epoch.
  impl_->slots.clear();
  return impl_->authority.epoch;
}
// ---- Component evidence ----------------------------------------------------
ComponentEvidence EngineResidency::publish_component(ComponentEvidence ev) {
  std::unique_lock lk(impl_->mtx);
  impl_->ensure_epoch();
  EngineIncarnation* inc = impl_->find_inc(ev.incarnation_id);
  if (inc == nullptr) throw_error(ErrorCode::UnknownIncarnation, "unknown incarnation");
  if (impl_->is_dead(*inc)) throw_error(ErrorCode::FencedWorker, "fenced or retired incarnation");
  if (ev.coordinator_epoch != impl_->authority.epoch) throw_error(ErrorCode::StaleEpoch, "evidence epoch is not current");
  const auto within = [](auto v, auto last) { return static_cast<int>(v) >= 0 && static_cast<int>(v) <= static_cast<int>(last); };
  if (!within(ev.category, ComponentCategory::WARMUP) || !within(ev.state, ComponentState::REVALIDATION_REQUIRED) || !within(ev.provenance, Provenance::UNKNOWN))
    throw_error(ErrorCode::InvalidArgument, "unknown component category, state or provenance");
  for (const std::string* s : {&ev.subject, &ev.namespace_, &ev.detail, &ev.invalidation_reason, &ev.compatibility.ns, &ev.compatibility.value}) impl_->check_text(*s, "evidence text");
  // Evidence belongs to the incarnation that publishes it: what it names of its
  // origin must be that incarnation's, and what it leaves out is filled in.
  const auto bind = [](auto& named, const auto& actual) {
    if (!named.is_valid()) named = actual;
    else if (actual.is_valid() && named != actual) throw_error(ErrorCode::StaleAuthority, "evidence names another origin");
  };
  bind(ev.engine_id, inc->engine_id); bind(ev.engine_generation, inc->engine_generation);
  bind(ev.incarnation_generation, inc->incarnation_generation);
  bind(ev.worker_id, inc->worker_id); bind(ev.worker_boot, inc->worker_boot);
  bind(ev.source_id, inc->source_id); bind(ev.source_boot, inc->source_boot);
  ev.evidence_id = EvidenceId(++impl_->id_evid + 1);
  ev.observed_at_ns = impl_->clock.now_ns();
  // Newer evidence of the same component replaces the older one.
  auto& list = impl_->evidence[ev.incarnation_id];
  auto same = std::find_if(list.begin(), list.end(), [&](const ComponentEvidence& e) {
    return e.category == ev.category && e.subject == ev.subject && e.namespace_ == ev.namespace_ && e.profile_id == ev.profile_id;
  });
  if (same != list.end()) {
    ev.evidence_generation = same->evidence_generation.next();
    *same = ev;
  } else {
    if (impl_->evidence_count >= impl_->opts.max_component_evidence) throw_error(ErrorCode::BoundsExceeded, "max component evidence");
    ev.evidence_generation = EvidenceGeneration(1);
    list.push_back(ev);
    ++impl_->evidence_count;
  }
  inc->last_activity_ns = ev.observed_at_ns;
  // Binding a backend/device context confirms startup; transition to RUNNING.
  if ((ev.category == ComponentCategory::BACKEND || ev.category == ComponentCategory::DEVICE_CONTEXT) &&
      inc->state.lifecycle == ProcessLifecycle::STARTING) {
    inc->state.lifecycle = ProcessLifecycle::RUNNING;
    inc->state.health = HealthState::HEALTHY;
  }
  return ev;
}

// ---- Readiness -------------------------------------------------------------
ReadinessResult EngineResidency::evaluate_readiness(EngineIncarnationId inc_id, ReadinessProfileId prof_id) {
  std::shared_lock lk(impl_->mtx);
  const EngineIncarnation* inc = impl_->find_incc(inc_id);
  if (inc == nullptr) throw_error(ErrorCode::UnknownIncarnation, "unknown incarnation");
  auto pit = impl_->profiles.find(prof_id);
  if (pit == impl_->profiles.end()) throw_error(ErrorCode::UnknownProfile, "unknown profile");
  return impl_->readiness(*inc, pit->second);
}

// ---- Preparation -----------------------------------------------------------
PreparationPlan EngineResidency::create_preparation_plan(EngineIncarnationId inc_id, ReadinessProfileId prof_id, DesiredResidency target) {
  std::unique_lock lk(impl_->mtx);
  EngineIncarnation* inc = impl_->find_inc(inc_id);
  impl_->require_preparable(inc);
  auto pit = impl_->profiles.find(prof_id);
  if (pit == impl_->profiles.end()) throw_error(ErrorCode::UnknownProfile, "unknown profile");
  if (impl_->plans.size() >= impl_->opts.max_pending_preparation_attempts) throw_error(ErrorCode::BoundsExceeded, "max plans");
  ReadinessResult rr = impl_->readiness(*inc, pit->second);
  PreparationPlan plan;
  plan.plan_id = PreparationPlanId(++impl_->id_plan + 1);
  plan.plan_generation = PreparationPlanGeneration(1);
  plan.incarnation_id = inc_id; plan.incarnation_generation = inc->incarnation_generation;
  plan.profile_id = prof_id; plan.profile_generation = pit->second.profile_generation;
  plan.target_residency = target; plan.epoch = impl_->authority.epoch; plan.authority = impl_->authority.authority;
  plan.source_boot = inc->source_boot;
  // One step per requirement that is not satisfied, in the order of a cold start.
  static const std::pair<ComponentCategory, PreparationAction> kOrder[] = {
      {ComponentCategory::BACKEND, PreparationAction::DISCOVER_BACKEND}, {ComponentCategory::DEVICE_CONTEXT, PreparationAction::BIND_DEVICE_CONTEXT},
      {ComponentCategory::RESOURCE_CLAIM, PreparationAction::ACQUIRE_AUTHORIZED_RESOURCE}, {ComponentCategory::DEPENDENCY, PreparationAction::ACQUIRE_AUTHORIZED_RESOURCE},
      {ComponentCategory::WORKSPACE, PreparationAction::ACQUIRE_AUTHORIZED_RESOURCE}, {ComponentCategory::MODEL, PreparationAction::BIND_MODEL},
      {ComponentCategory::ADAPTER, PreparationAction::BIND_ADAPTER}, {ComponentCategory::TOKENIZER_ASSET, PreparationAction::BIND_MODEL},
      {ComponentCategory::RUNTIME_ASSET, PreparationAction::BIND_MODEL}, {ComponentCategory::KV_CAPACITY, PreparationAction::PROVISION_KV_CAPACITY},
      {ComponentCategory::KV_STATE, PreparationAction::RESTORE_COMPATIBLE_KV_STATE}, {ComponentCategory::KERNEL, PreparationAction::BIND_KERNEL},
      {ComponentCategory::GRAPH, PreparationAction::INSTANTIATE_GRAPH}, {ComponentCategory::WARMUP, PreparationAction::WARM_UP}};
  for (const auto& [category, action] : kOrder) {
    for (const auto& o : rr.requirement_outcomes) {
      if (o.category != category || o.satisfied) continue;
      if (plan.steps.size() >= impl_->opts.max_preparation_plan_steps) throw_error(ErrorCode::BoundsExceeded, "max preparation plan steps");
      PreparationStep st; st.action = action; st.category = category; st.subject = o.subject;
      st.description = "prepare missing component " + o.subject;
      plan.steps.push_back(std::move(st));
    }
  }
  if (plan.steps.empty()) { PreparationStep wp; wp.action = PreparationAction::WARM_UP; wp.category = ComponentCategory::WARMUP; wp.subject = "warmup"; wp.description = "run warmup"; plan.steps.push_back(wp); }
  plan.cancellation_boundary = "before readiness publication";
  plan.rollback_action = "release attempt-owned resources; keep verified state";
  plan.expected_readiness = "READY after all steps complete";
  impl_->plans[plan.plan_id] = plan;
  inc->state.preparation = PreparationState::PLANNED;
  return plan;
}

PreparationAttempt EngineResidency::begin_preparation(PreparationPlan wanted) {
  std::unique_lock lk(impl_->mtx);
  auto pit = impl_->plans.find(wanted.plan_id);
  if (pit == impl_->plans.end()) throw_error(ErrorCode::UnknownAttempt, "unknown plan");
  const PreparationPlan& plan = pit->second;  // the plan as it was made, not as it is presented
  if (pit->second.epoch != impl_->authority.epoch) throw_error(ErrorCode::PlanStale, "plan epoch stale");
  EngineIncarnation* inc = impl_->find_inc(plan.incarnation_id);
  impl_->require_preparable(inc);
  auto prev = impl_->active_attempt.find(plan.incarnation_id);
  if (prev != impl_->active_attempt.end()) throw_error(ErrorCode::InvalidState, "attempt already active");
  if (impl_->active_attempt.size() >= impl_->opts.max_pending_preparation_attempts) throw_error(ErrorCode::BoundsExceeded, "max attempts");
  PreparationAttempt a;
  a.attempt_id = PreparationAttemptId(++impl_->id_attempt + 1);
  a.attempt_generation = PreparationAttemptGeneration(1);
  a.plan_id = plan.plan_id; a.plan_generation = plan.plan_generation;
  a.incarnation_id = plan.incarnation_id; a.incarnation_generation = plan.incarnation_generation;
  a.profile_id = plan.profile_id; a.profile_generation = plan.profile_generation;
  a.epoch = impl_->authority.epoch; a.authority = impl_->authority.authority;
  a.state = PreparationState::PLANNED; a.cancelled = false; a.published_ready = false;
  impl_->attempts[a.attempt_id] = a;
  impl_->active_attempt[plan.incarnation_id] = a.attempt_id;
  impl_->trim_history();
  inc->state.preparation = PreparationState::PREPARING;
  return impl_->attempts[a.attempt_id];
}

PreparationAttempt EngineResidency::step_preparation(PreparationAttemptId attempt_id) {
  std::unique_lock lk(impl_->mtx);
  auto it = impl_->attempts.find(attempt_id);
  if (it == impl_->attempts.end()) throw_error(ErrorCode::UnknownAttempt, "unknown attempt");
  PreparationAttempt& a = it->second;
  if (a.cancelled) throw_error(ErrorCode::AttemptCancelled, "attempt cancelled");
  impl_->require_active(a);
  if (a.epoch != impl_->authority.epoch) throw_error(ErrorCode::StaleEpoch, "attempt epoch stale");
  auto pit = impl_->plans.find(a.plan_id);
  if (pit == impl_->plans.end()) throw_error(ErrorCode::UnknownAttempt, "unknown plan");
  const PreparationPlan& plan = pit->second;
  if (a.next_step_index < plan.steps.size()) {
    a.completed_steps.push_back(plan.steps[a.next_step_index].description);
    ++a.next_step_index;
  }
  if (a.next_step_index >= plan.steps.size()) a.state = PreparationState::PREPARING;
  return a;
}

PreparationAttempt EngineResidency::complete_preparation(PreparationAttemptId attempt_id) {
  std::unique_lock lk(impl_->mtx);
  auto it = impl_->attempts.find(attempt_id);
  if (it == impl_->attempts.end()) throw_error(ErrorCode::UnknownAttempt, "unknown attempt");
  PreparationAttempt& a = it->second;
  if (a.cancelled) throw_error(ErrorCode::AttemptCancelled, "attempt cancelled");
  auto act = impl_->require_active(a);
  if (a.epoch != impl_->authority.epoch) throw_error(ErrorCode::StaleEpoch, "attempt epoch stale");
  if (a.authority != impl_->authority.authority) throw_error(ErrorCode::StaleAuthority, "attempt authority stale");
  EngineIncarnation* inc = impl_->find_inc(a.incarnation_id);
  impl_->require_preparable(inc);
  auto pit = impl_->profiles.find(a.profile_id);
  if (pit == impl_->profiles.end()) throw_error(ErrorCode::UnknownProfile, "unknown profile");
  if (pit->second.profile_generation != a.profile_generation) throw_error(ErrorCode::StaleGeneration, "profile changed since the plan");
  ReadinessResult rr = impl_->readiness(*inc, pit->second);
  a.authority_revalidated = true;
  if (impl_->serves(rr)) {
    a.state = PreparationState::PREPARED; a.published_ready = true;
    inc->state.preparation = PreparationState::PREPARED;
    inc->readiness_generation = inc->readiness_generation.next();
    inc->state.observed = DesiredResidency::WARM;
  } else {
    a.state = PreparationState::FAILED; a.failure_stage = "readiness not achieved";
    inc->state.preparation = PreparationState::FAILED;
  }
  impl_->active_attempt.erase(act);
  impl_->plans.erase(a.plan_id);
  const PreparationAttempt done = a;
  impl_->trim_history();
  return done;
}

void EngineResidency::cancel_preparation(PreparationAttemptId attempt_id, const std::string& /*reason*/) {
  std::unique_lock lk(impl_->mtx);
  auto it = impl_->attempts.find(attempt_id);
  if (it == impl_->attempts.end()) throw_error(ErrorCode::UnknownAttempt, "unknown attempt");
  PreparationAttempt& a = it->second;
  if (a.published_ready) throw_error(ErrorCode::InvalidState, "cannot cancel committed attempt");
  auto act = impl_->require_active(a);
  a.cancelled = true; a.state = PreparationState::FAILED;
  impl_->active_attempt.erase(act);
  impl_->plans.erase(a.plan_id);
}

void EngineResidency::rollback_preparation(PreparationAttemptId attempt_id, const std::string& /*reason*/) {
  std::unique_lock lk(impl_->mtx);
  auto it = impl_->attempts.find(attempt_id);
  if (it == impl_->attempts.end()) throw_error(ErrorCode::UnknownAttempt, "unknown attempt");
  PreparationAttempt& a = it->second;
  auto act = impl_->require_active(a);
  a.state = PreparationState::FAILED; a.failure_stage = "rolled back";
  impl_->active_attempt.erase(act);
  impl_->plans.erase(a.plan_id);
}

// ---- Standby ---------------------------------------------------------------
StandbyAccounting EngineResidency::reconcile_standby(const StandbyPoolPolicy& policy) {
  std::shared_lock lk(impl_->mtx);
  std::vector<const EngineIncarnation*> eligible;
  std::vector<const EngineIncarnation*> blocked;
  std::unordered_map<EngineIncarnationId, ReadinessOutcome> readiness;
  std::uint32_t active = 0;
  std::uint32_t preparing = 0;
  for (const auto& kv : impl_->incarnations) {
    const EngineIncarnation& ir = kv.second;
    if (ir.engine_id != policy.engine_id) continue;
    if (impl_->is_dead(ir)) { blocked.push_back(&ir); continue; }
    if (ir.state.preparation == PreparationState::PREPARING) ++preparing;
    if (ir.state.activation == ActivationState::ACTIVE) { ++active; continue; }
    ReadinessOutcome best = ReadinessOutcome::UNKNOWN;
    for (const auto& pk : impl_->profiles) {
      if (pk.second.engine_id != policy.engine_id) continue;
      ReadinessResult r = impl_->readiness(ir, pk.second);
      if (r.outcome == ReadinessOutcome::READY) { best = ReadinessOutcome::READY; break; }
      if (r.outcome == ReadinessOutcome::DEGRADED) best = ReadinessOutcome::DEGRADED;
    }
    readiness[ir.incarnation_id] = best;
    if (best == ReadinessOutcome::READY || best == ReadinessOutcome::DEGRADED) eligible.push_back(&ir);
    else blocked.push_back(&ir);
  }
  std::sort(blocked.begin(), blocked.end(), [](const EngineIncarnation* a, const EngineIncarnation* b) { return a->incarnation_id < b->incarnation_id; });
  // A slot whose holder is active has no room for a standby.
  std::vector<EngineSlotId> slot_ids;
  for (const auto& kv : impl_->slots) {
    const EngineIncarnation* holder = impl_->find_incc(kv.second.assigned_incarnation);
    if (holder == nullptr || impl_->is_dead(*holder) || holder->state.activation != ActivationState::ACTIVE) slot_ids.push_back(kv.first);
  }
  std::sort(slot_ids.begin(), slot_ids.end());
  StandbyAccounting acc = detail::reconcile_standby(policy, slot_ids, eligible, blocked, readiness, active);
  acc.blocked = static_cast<std::uint32_t>(blocked.size());
  acc.preparing = preparing;
  return acc;
}

// ---- Activation ------------------------------------------------------------
ActivationRecord EngineResidency::activate(const ActivationRequest& req) {
  std::unique_lock lk(impl_->mtx);
  if (req.caller_authority != impl_->authority.authority) throw_error(ErrorCode::StaleAuthority, "caller authority stale");
  EngineIncarnation* inc = impl_->find_inc(req.incarnation_id);
  if (inc == nullptr) throw_error(ErrorCode::UnknownIncarnation, "unknown incarnation");
  if (impl_->is_dead(*inc)) throw_error(ErrorCode::FencedWorker, "fenced or retired incarnation");
  // An incarnation that drains or was cut over never takes authority back.
  if (impl_->admission_fenced(inc->incarnation_id)) throw_error(ErrorCode::DrainInProgress, "admission is fenced");
  if (inc->state.lifecycle != ProcessLifecycle::RUNNING) throw_error(ErrorCode::InvalidState, "incarnation not running");
  if (inc->readiness_generation != req.readiness_generation) throw_error(ErrorCode::StaleGeneration, "readiness generation stale");
  if ((req.incarnation_generation.is_valid() && req.incarnation_generation != inc->incarnation_generation) ||
      (req.engine_id.is_valid() && req.engine_id != inc->engine_id) ||
      (req.engine_generation.is_valid() && req.engine_generation != inc->engine_generation))
    throw_error(ErrorCode::StaleGeneration, "activation names another incarnation or engine generation");
  if (req.profile_id.is_valid()) {
    auto pit = impl_->profiles.find(req.profile_id);
    if (pit == impl_->profiles.end()) throw_error(ErrorCode::UnknownProfile, "unknown profile");
    if (req.profile_generation.is_valid() && req.profile_generation != pit->second.profile_generation) throw_error(ErrorCode::StaleGeneration, "profile generation stale");
    if (!impl_->serves(impl_->readiness(*inc, pit->second))) throw_error(ErrorCode::InvalidState, "activation requires current readiness");
  } else if (!impl_->serves_any_profile(*inc)) {
    throw_error(ErrorCode::InvalidState, "activation requires current readiness");
  }
  // Exclusive slot: at most one current activation.
  if (req.slot_id.is_valid()) {
    auto sit = impl_->slots.find(req.slot_id);
    if (sit != impl_->slots.end()) {
      if (sit->second.assigned_incarnation.is_valid() && sit->second.assigned_incarnation != inc->incarnation_id) {
        // A fenced/dead holder must not block takeover by standby/replacement.
        const EngineIncarnation* holder = impl_->find_incc(sit->second.assigned_incarnation);
        bool holder_dead = holder == nullptr || impl_->is_dead(*holder) || holder->state.recovery != RecoveryState::NOMINAL ||
                           holder->state.drain == DrainPhase::DRAINED;
        if (!holder_dead) throw_error(ErrorCode::ActivationConflict, "exclusive slot already assigned");
      }
      sit->second.assigned_incarnation = inc->incarnation_id;
    } else {
      if (impl_->slots.size() >= impl_->opts.max_standby_slots) throw_error(ErrorCode::BoundsExceeded, "max standby slots");
      StandbySlot s; s.slot_id = req.slot_id; s.pool_id = EnginePoolId(1); s.name = "default";
      s.assigned_incarnation = inc->incarnation_id;
      impl_->slots[req.slot_id] = s;
    }
  }
  ActivationRecord rec;
  rec.activation_id = ActivationId(++impl_->id_activation + 1);
  auto& activation = impl_->activation_generation[inc->incarnation_id];
  activation = activation.next();
  rec.activation_generation = activation;
  // At most one activation is current per incarnation and per exclusive slot.
  for (auto& kv : impl_->activations) {
    ActivationRecord& old = kv.second;
    if (old.incarnation_id == inc->incarnation_id || (req.slot_id.is_valid() && old.slot_id == req.slot_id && old.engine_id == inc->engine_id)) old.current = false;
  }
  rec.engine_id = inc->engine_id; rec.engine_generation = inc->engine_generation;
  rec.incarnation_id = inc->incarnation_id; rec.incarnation_generation = inc->incarnation_generation;
  rec.profile_id = req.profile_id;
  rec.readiness_generation = inc->readiness_generation; rec.standby_generation = req.standby_generation;
  rec.slot_id = req.slot_id;
  rec.prior = inc->state.activation;
  rec.state = ActivationState::ACTIVE; rec.current = true;
  rec.detail = "authorized local activation";
  inc->state.activation = ActivationState::ACTIVE;
  inc->is_current = true;
  impl_->current_by_engine[inc->engine_id] = inc->incarnation_id;
  impl_->activations[rec.activation_id] = rec;
  impl_->trim_history();
  return rec;
}

// ---- Serving use -----------------------------------------------------------
ServingUseToken EngineResidency::acquire_serving_use(const ServingUseToken& wanted, const std::string& /*caller*/) {
  std::unique_lock lk(impl_->mtx);
  EngineIncarnation* inc = impl_->find_inc(wanted.incarnation_id);
  if (inc == nullptr) throw_error(ErrorCode::UnknownIncarnation, "unknown incarnation");
  if (impl_->is_dead(*inc)) throw_error(ErrorCode::FencedWorker, "fenced or retired incarnation");
  if (!inc->is_current) throw_error(ErrorCode::StaleIncarnation, "not current");
  if (inc->state.lifecycle != ProcessLifecycle::RUNNING) throw_error(ErrorCode::InvalidState, "not running");
  if ((wanted.incarnation_generation.is_valid() && wanted.incarnation_generation != inc->incarnation_generation) ||
      (wanted.engine_id.is_valid() && wanted.engine_id != inc->engine_id) ||
      (wanted.engine_generation.is_valid() && wanted.engine_generation != inc->engine_generation))
    throw_error(ErrorCode::StaleGeneration, "use names another incarnation or engine generation");
  auto ag = impl_->activation_generation.find(inc->incarnation_id);
  if (ag != impl_->activation_generation.end() && wanted.activation_generation.is_valid() && wanted.activation_generation != ag->second)
    throw_error(ErrorCode::StaleGeneration, "stale activation generation");
  auto dit = impl_->drains.find(wanted.incarnation_id);
  if (dit != impl_->drains.end() && dit->second.admission_fenced) throw_error(ErrorCode::UseAfterDrain, "admission fenced by drain");
  if (wanted.readiness_generation != inc->readiness_generation) throw_error(ErrorCode::StaleGeneration, "stale readiness acquisition");
  // Atomically re-validate that the current snapshot still satisfies the profile.
  auto pit = impl_->profiles.find(wanted.profile_id);
  if (pit == impl_->profiles.end()) throw_error(ErrorCode::UnknownProfile, "unknown profile");
  auto eit = impl_->engines.find(inc->engine_id);
  if (eit == impl_->engines.end()) throw_error(ErrorCode::UnknownEngine, "unknown engine");
  ReadinessResult rr = impl_->readiness(*inc, pit->second);
  if (!impl_->serves(rr)) {
    throw_error(ErrorCode::InvalidState, std::string("readiness no longer satisfied: ") + std::string(to_string(rr.outcome)));
  }
  if (impl_->active_use_count >= impl_->opts.max_active_uses) throw_error(ErrorCode::BoundsExceeded, "max active uses");
  if (eit->second.max_concurrency != 0 && impl_->uses_of(inc->incarnation_id) >= eit->second.max_concurrency)
    throw_error(ErrorCode::CapacityExhausted, "the engine's concurrency limit is reached");
  ServingUseToken tok = wanted;
  tok.engine_id = inc->engine_id; tok.engine_generation = inc->engine_generation;
  tok.incarnation_generation = inc->incarnation_generation;
  tok.use_id = ServingUseId(++impl_->id_use + 1);
  tok.use_generation = ServingUseGeneration(1);
  ActiveUse au;
  au.use_id = tok.use_id; au.use_generation = tok.use_generation;
  au.engine_id = inc->engine_id; au.engine_generation = inc->engine_generation;
  au.incarnation_id = inc->incarnation_id; au.incarnation_generation = inc->incarnation_generation;
  au.profile_id = wanted.profile_id; au.readiness_generation = wanted.readiness_generation;
  au.activation_generation = wanted.activation_generation; au.execution_id = wanted.execution_id;
  au.released = false; au.outcome = WorkOutcome::COMPLETED;
  au.admitted_at_ns = impl_->clock.now_ns();
  au.detail = "admitted";
  impl_->active_uses[au.use_id] = au;
  ++impl_->active_use_count;
  ++impl_->open_uses[inc->incarnation_id];
  inc->last_activity_ns = au.admitted_at_ns;
  return tok;
}

void EngineResidency::release_serving_use(const ServingUseToken& token, WorkOutcome outcome, const std::string& detail) {
  std::unique_lock lk(impl_->mtx);
  auto it = impl_->active_uses.find(token.use_id);
  if (it == impl_->active_uses.end()) throw_error(ErrorCode::UnknownUse, "unknown serving use");
  ActiveUse& au = it->second;
  if (au.released) throw_error(ErrorCode::DuplicateRelease, "duplicate release has no effect");
  if (au.incarnation_id != token.incarnation_id) throw_error(ErrorCode::StaleIncarnation, "release from old incarnation");
  if (au.use_generation != token.use_generation) throw_error(ErrorCode::StaleGeneration, "stale serving-use generation");
  impl_->close_use(au, outcome, detail);
  impl_->trim_history();
}

// ---- Drain ----------------------------------------------------------------
void EngineResidency::request_drain(EngineIncarnationId inc_id) {
  std::unique_lock lk(impl_->mtx);
  EngineIncarnation* inc = impl_->find_inc(inc_id);
  if (inc == nullptr) throw_error(ErrorCode::UnknownIncarnation, "unknown incarnation");
  if (impl_->is_dead(*inc)) throw_error(ErrorCode::FencedWorker, "fenced or retired incarnation");
  auto& d = impl_->drains[inc_id];
  if (d.phase != DrainPhase::NONE) return;  // it is under way or done already
  d.generation = d.generation.next();
  d.admission_fenced = true;
  d.phase = DrainPhase::REQUESTED;
  d.detail = "drain requested";
  inc->state.lifecycle = ProcessLifecycle::DRAINING;
  inc->state.activation = ActivationState::DRAINING;
  impl_->settle_drain(inc_id);
}

void EngineResidency::acknowledge_backend_cleanup(EngineIncarnationId inc_id) {
  std::unique_lock lk(impl_->mtx);
  auto it = impl_->drains.find(inc_id);
  if (it == impl_->drains.end() || it->second.phase == DrainPhase::NONE) throw_error(ErrorCode::InvalidState, "no drain in progress");
  const EngineIncarnation* inc = impl_->find_incc(inc_id);
  if (inc == nullptr || impl_->is_dead(*inc)) throw_error(ErrorCode::FencedWorker, "fenced or retired incarnation");
  // The backend cannot have been cleaned up under work that still uses it.
  if (impl_->uses_of(inc_id) > 0) throw_error(ErrorCode::InvalidState, "admitted use is outstanding");
  it->second.backend_cleanup_ack = true;
  impl_->settle_drain(inc_id);
}

DrainState EngineResidency::drain_state(EngineIncarnationId inc_id) const {
  std::shared_lock lk(impl_->mtx);
  auto it = impl_->drains.find(inc_id);
  if (it == impl_->drains.end()) { DrainState d; d.phase = DrainPhase::NONE; d.active_use = impl_->uses_of(inc_id); return d; }
  DrainState d = it->second;
  d.active_use = impl_->uses_of(inc_id);
  return d;
}

// ---- Replacement ----------------------------------------------------------
ReplacementPlan EngineResidency::begin_replacement(const ReplacementPlan& plan) {
  std::unique_lock lk(impl_->mtx);
  if (plan.epoch != impl_->authority.epoch) throw_error(ErrorCode::StaleEpoch, "replacement epoch stale");
  if (plan.authority != impl_->authority.authority) throw_error(ErrorCode::StaleAuthority, "replacement authority stale");
  EngineIncarnation* cand = impl_->find_inc(plan.candidate_incarnation);
  // Make-before-break: the candidate may be a warm non-current incarnation that
  // is RUNNING and READY; it does not need to hold current serving authority yet.
  if (cand == nullptr || cand->state.lifecycle != ProcessLifecycle::RUNNING) throw_error(ErrorCode::StaleIncarnation, "candidate not running");
  EngineIncarnation* oldi = impl_->find_inc(plan.old_incarnation);
  if (oldi == nullptr) throw_error(ErrorCode::UnknownIncarnation, "old incarnation unknown");
  if (cand->incarnation_id == oldi->incarnation_id) throw_error(ErrorCode::InvalidArgument, "candidate and old identical");
  if (cand->engine_id != oldi->engine_id || (plan.engine_id.is_valid() && plan.engine_id != oldi->engine_id))
    throw_error(ErrorCode::InvalidArgument, "candidate and old belong to different engines");
  if ((plan.old_incarnation_generation.is_valid() && plan.old_incarnation_generation != oldi->incarnation_generation) ||
      (plan.candidate_incarnation_generation.is_valid() && plan.candidate_incarnation_generation != cand->incarnation_generation))
    throw_error(ErrorCode::StaleGeneration, "replacement names another incarnation generation");
  // Plans that can no longer cut over are not pending.
  std::uint32_t pending = 0;
  for (const auto& kv : impl_->replacement_plans)
    if (kv.second.phase == ReplacementPlan::Phase::PREPARING && kv.second.epoch == impl_->authority.epoch && kv.second.old_incarnation == plan.old_incarnation &&
        kv.second.candidate_incarnation != plan.candidate_incarnation) ++pending;
  if (pending >= impl_->opts.max_replacement_candidates) throw_error(ErrorCode::BoundsExceeded, "max replacement candidates");
  ReplacementPlan stored = plan;
  stored.replacement_id = ReplacementId(++impl_->id_repl + 1);
  stored.replacement_generation = ReplacementGeneration(1);
  stored.phase = ReplacementPlan::Phase::PREPARING;
  stored.resource_overlap_available = plan.resource_overlap_available || plan.overlap_bytes == 0;
  impl_->replacement_plans[stored.replacement_id] = stored;
  return stored;
}

ReplacementPlan EngineResidency::commit_cutover(ReplacementId rid) {
  std::unique_lock lk(impl_->mtx);
  auto it = impl_->replacement_plans.find(rid);
  if (it == impl_->replacement_plans.end()) throw_error(ErrorCode::NotFound, "replacement not found");
  ReplacementPlan& p = it->second;
  if (p.phase != ReplacementPlan::Phase::PREPARING) throw_error(ErrorCode::InvalidState, "not in preparing phase");
  // The cutover is authorized only under the epoch and authority the plan was
  // begun with.
  if (p.epoch != impl_->authority.epoch) throw_error(ErrorCode::StaleEpoch, "replacement epoch stale");
  if (p.authority != impl_->authority.authority) throw_error(ErrorCode::StaleAuthority, "replacement authority stale");
  EngineIncarnation* cand = impl_->find_inc(p.candidate_incarnation);
  if (cand == nullptr || cand->state.lifecycle != ProcessLifecycle::RUNNING) throw_error(ErrorCode::StaleIncarnation, "candidate not running");
  // Make-before-break: the old incarnation is fenced only for a live candidate
  // that has revalidated and satisfies one of its engine's readiness profiles.
  if (impl_->is_dead(*cand)) throw_error(ErrorCode::FencedWorker, "candidate fenced");
  if (cand->state.recovery != RecoveryState::NOMINAL) throw_error(ErrorCode::InvalidState, "candidate requires revalidation");
  if (!impl_->serves_any_profile(*cand)) throw_error(ErrorCode::InvalidState, "candidate is not ready to serve");
  EngineIncarnation* oldi = impl_->find_inc(p.old_incarnation);
  // Its authority moves once: a second plan for it comes too late.
  if (oldi != nullptr && !impl_->is_dead(*oldi) && oldi->state.activation == ActivationState::FENCED)
    throw_error(ErrorCode::StaleIncarnation, "old incarnation has been replaced already");
  // Make-before-break: old retains authority until cutover; fence its admission now.
  if (oldi != nullptr && !impl_->is_dead(*oldi)) {
    impl_->drains[oldi->incarnation_id].admission_fenced = true;
    oldi->state.activation = ActivationState::FENCED;
    oldi->is_current = false;
  }
  cand->is_current = true;
  cand->state.activation = ActivationState::STANDBY;
  cand->state.lifecycle = ProcessLifecycle::RUNNING;
  impl_->current_by_engine[cand->engine_id] = cand->incarnation_id;
  p.phase = ReplacementPlan::Phase::CUTOVER;
  return p;
}

ReplacementPlan EngineResidency::retire_old(ReplacementId rid) {
  std::unique_lock lk(impl_->mtx);
  auto it = impl_->replacement_plans.find(rid);
  if (it == impl_->replacement_plans.end()) throw_error(ErrorCode::NotFound, "replacement not found");
  ReplacementPlan& p = it->second;
  // Break after make: the old incarnation retires only after the cutover moved
  // authority to the candidate and its admitted work has drained.
  if (p.phase != ReplacementPlan::Phase::CUTOVER) throw_error(ErrorCode::InvalidState, "retire requires a committed cutover");
  if (impl_->uses_of(p.old_incarnation) > 0) throw_error(ErrorCode::InvalidState, "old incarnation has admitted use outstanding");
  EngineIncarnation* oldi = impl_->find_inc(p.old_incarnation);
  if (oldi != nullptr) {
    oldi->state.lifecycle = ProcessLifecycle::RETIRED;
    oldi->state.health = HealthState::LOST;
    oldi->is_current = false;
    impl_->drop_attempts(oldi->incarnation_id);
  }
  p.phase = ReplacementPlan::Phase::COMPLETE;
  return p;
}

// ---- Invalidation ---------------------------------------------------------
void EngineResidency::invalidate_incarnation_components(EngineIncarnationId inc_id, const std::string& reason) {
  std::unique_lock lk(impl_->mtx);
  EngineIncarnation* inc = impl_->find_inc(inc_id);
  if (inc == nullptr) throw_error(ErrorCode::UnknownIncarnation, "unknown incarnation");
  auto it = impl_->evidence.find(inc_id);
  if (it != impl_->evidence.end()) for (auto& e : it->second) { e.state = ComponentState::REVALIDATION_REQUIRED; e.invalidation_reason = reason; }
  inc->state.preparation = PreparationState::INVALIDATED;
  inc->readiness_generation = inc->readiness_generation.next();
  // Invalidate dependent serving uses? Existing admitted uses preserve their bindings.
}

// ---- Recovery economics ---------------------------------------------------
RecoveryCost EngineResidency::aggregate_recovery_cost(std::vector<CostComponent> components, RecoveryAction action, const std::string& aggregation_model) {
  std::unique_lock lk(impl_->mtx);
  if (components.size() > impl_->opts.max_cost_samples) throw_error(ErrorCode::BoundsExceeded, "max cost samples");
  for (const auto& s : components) { impl_->check_text(s.name, "cost name"); impl_->check_text(s.unit, "cost unit"); }
  // The history keeps the newest samples.
  auto& history = impl_->cost_history;
  history.insert(history.end(), components.begin(), components.end());
  if (history.size() > impl_->opts.max_cost_samples) history.erase(history.begin(), history.end() - static_cast<std::ptrdiff_t>(impl_->opts.max_cost_samples));
  return detail::aggregate_recovery_cost(std::move(components), action, aggregation_model);
}

CostComparison EngineResidency::compare_recovery_costs(const std::vector<RecoveryCost>& alternatives) {
  return detail::compare_recovery_costs(alternatives);
}

// ---- Persistence ----------------------------------------------------------
std::string EngineResidency::serialize() const {
  std::shared_lock lk(impl_->mtx);
  PersistentState s;
  s.version = kPersistenceVersion;
  s.coordinator_epoch = impl_->authority.epoch.raw();
  s.authority_generation = impl_->authority.authority.raw();
  s.registration_counter = impl_->authority.registration_counter;
  for (const auto& kv : impl_->engines) s.engines.push_back(kv.second);
  for (const auto& kv : impl_->profiles) s.profiles.push_back(kv.second);
  for (const auto& kv : impl_->incarnations) s.incarnations.push_back(kv.second);
  for (const auto& kv : impl_->evidence) for (const auto& e : kv.second) s.evidence.push_back(e);
  for (const auto& kv : impl_->replacement_plans) s.replacements.push_back(kv.second);
  s.cost_history = impl_->cost_history;
  for (const auto& kv : impl_->fenced) for (const auto& b : kv.second) s.fenced.emplace_back(kv.first, b);
  for (std::uint64_t id : {impl_->id_engine, impl_->id_profile, impl_->id_inc, impl_->id_evid, impl_->id_use, impl_->id_attempt, impl_->id_plan,
                           impl_->id_activation, impl_->id_slot, impl_->id_repl, impl_->id_permit}) s.id_high_water = std::max(s.id_high_water, id + 1);
  // Equal state gives equal bytes.
  const auto by = [](auto& v, auto key) { std::sort(v.begin(), v.end(), [key](const auto& a, const auto& b) { return key(a) < key(b); }); };
  by(s.engines, [](const EngineDefinition& e) { return e.engine_id; });
  by(s.profiles, [](const ReadinessProfile& p) { return p.profile_id; });
  by(s.incarnations, [](const EngineIncarnation& i) { return i.incarnation_id; });
  by(s.evidence, [](const ComponentEvidence& e) { return e.evidence_id; });
  by(s.replacements, [](const ReplacementPlan& p) { return p.replacement_id; });
  by(s.fenced, [](const std::pair<WorkerId, WorkerBootId>& f) { return std::make_pair(f.first.raw(), f.second.raw()); });
  return serialize_persistent_state(s);
}

void EngineResidency::load(const std::string& blob) {
  PersistentState s;
  std::string err;
  if (!deserialize_persistent_state(blob, s, err)) throw_error(ErrorCode::PersistenceCorrupt, err);
  std::unique_lock lk(impl_->mtx);
  // Validation completed in temporary structure; apply only now (conservative).
  impl_->engines.clear(); impl_->profiles.clear(); impl_->incarnations.clear();
  impl_->evidence.clear(); impl_->replacement_plans.clear(); impl_->cost_history.clear();
  // Live state belongs to the incarnations that are replaced.
  impl_->active_uses.clear(); impl_->active_use_count = 0; impl_->open_uses.clear();
  impl_->attempts.clear(); impl_->active_attempt.clear(); impl_->plans.clear();
  impl_->slots.clear(); impl_->activations.clear(); impl_->activation_generation.clear();
  impl_->drains.clear(); impl_->permits.clear();
  // Epoch and authority never go back.
  impl_->authority.epoch = std::max(impl_->authority.epoch, CoordinatorEpoch(s.coordinator_epoch));
  impl_->authority.authority = std::max(impl_->authority.authority, AuthorityGeneration(s.authority_generation));
  impl_->authority.registration_counter = std::max(impl_->authority.registration_counter, s.registration_counter);
  impl_->epoch_started = true;
  for (auto& e : s.engines) impl_->engines[e.engine_id] = e;
  for (auto& p : s.profiles) impl_->profiles[p.profile_id] = p;
  for (auto& inc : s.incarnations) {
    inc.state.recovery = RecoveryState::REVALIDATING;
    inc.is_current = false;
    // A boot that ended stays ended, also for a store that lists no fences, and a
    // drain that was requested is not taken back.
    if (inc.state.registration == RegistrationState::FENCED || inc.state.health == HealthState::FENCED) impl_->fenced[inc.worker_id].insert(inc.worker_boot);
    if (inc.state.activation != ActivationState::FENCED) inc.state.activation = ActivationState::INACTIVE;
    else if (!impl_->is_dead(inc)) impl_->drains[inc.incarnation_id].admission_fenced = true;
    if (inc.state.lifecycle == ProcessLifecycle::DRAINING) {
      DrainState& d = impl_->drains[inc.incarnation_id];
      d.admission_fenced = true;
      d.phase = inc.state.drain == DrainPhase::DRAINED ? DrainPhase::DRAINED : DrainPhase::BACKEND_CLEANUP_PENDING;
      d.backend_cleanup_ack = d.phase == DrainPhase::DRAINED;
    }
    inc.state.preparation = PreparationState::REVALIDATION_REQUIRED;
    impl_->incarnations[inc.incarnation_id] = inc;
  }
  for (const auto& f : s.fenced) impl_->fenced[f.first].insert(f.second);
  impl_->evidence_count = s.evidence.size();
  for (auto& e : s.evidence) {
    e.state = ComponentState::REVALIDATION_REQUIRED;
    e.observed_at_ns = 0;  // a reading of another process's clock
    impl_->evidence[e.incarnation_id].push_back(e);
  }
  for (auto& p : s.replacements) impl_->replacement_plans[p.replacement_id] = p;
  impl_->cost_history = std::move(s.cost_history);
  impl_->current_by_engine.clear();
  // Resume id counters above everything the stored incarnation can have issued,
  // also after its last save, so that a fresh identity never names an old one.
  std::uint64_t high = std::max<std::uint64_t>(s.id_high_water, s.version < 3 ? 1'000'000 : 0);
  for (const auto& kv : impl_->profiles) high = std::max(high, kv.first.raw());
  for (const auto& kv : impl_->incarnations) high = std::max(high, kv.first.raw());
  for (const auto& kv : impl_->replacement_plans) high = std::max(high, kv.first.raw());
  for (const auto& kv : impl_->evidence) for (const auto& e : kv.second) high = std::max(high, e.evidence_id.raw());
  for (std::uint64_t* id : {&impl_->id_engine, &impl_->id_profile, &impl_->id_inc, &impl_->id_evid, &impl_->id_use, &impl_->id_attempt, &impl_->id_plan,
                            &impl_->id_activation, &impl_->id_slot, &impl_->id_repl, &impl_->id_permit}) *id = std::max(*id, high + 1'000'000);
}

// ---- Inspection -----------------------------------------------------------
std::vector<EngineDefinition> EngineResidency::engines() const {
  std::shared_lock lk(impl_->mtx);
  std::vector<EngineDefinition> out; out.reserve(impl_->engines.size());
  for (const auto& kv : impl_->engines) out.push_back(kv.second);
  return out;
}

std::vector<EngineIncarnation> EngineResidency::incarnations() const {
  std::shared_lock lk(impl_->mtx);
  std::vector<EngineIncarnation> out; out.reserve(impl_->incarnations.size());
  for (const auto& kv : impl_->incarnations) out.push_back(kv.second);
  return out;
}

std::vector<ReadinessProfile> EngineResidency::profiles() const {
  std::shared_lock lk(impl_->mtx);
  std::vector<ReadinessProfile> out; out.reserve(impl_->profiles.size());
  for (const auto& kv : impl_->profiles) out.push_back(kv.second);
  return out;
}

int EngineResidency::active_use_count() const {
  std::shared_lock lk(impl_->mtx);
  return static_cast<int>(impl_->active_use_count);
}

CoordinatorEpoch EngineResidency::current_epoch() const {
  std::shared_lock lk(impl_->mtx);
  return impl_->authority.epoch;
}

AuthorityGeneration EngineResidency::current_authority() const {
  std::shared_lock lk(impl_->mtx);
  return impl_->authority.authority;
}

ReadinessGeneration EngineResidency::current_readiness_generation(EngineIncarnationId inc_id) const {
  std::shared_lock lk(impl_->mtx);
  const EngineIncarnation* inc = impl_->find_incc(inc_id);
  if (inc == nullptr) throw_error(ErrorCode::UnknownIncarnation, "unknown incarnation");
  return inc->readiness_generation;
}

bool EngineResidency::incarnation_is_fenced(EngineIncarnationId inc_id) const {
  std::shared_lock lk(impl_->mtx);
  const EngineIncarnation* inc = impl_->find_incc(inc_id);
  if (inc == nullptr) return true;
  return impl_->is_dead(*inc);
}

}  // namespace engine_residency
