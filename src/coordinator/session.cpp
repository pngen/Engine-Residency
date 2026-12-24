#include "coordinator/session.hpp"

#include <cstdint>
#include <exception>
#include <map>
#include <string>

#include "arguments.hpp"
#include "engine_residency/activation.hpp"
#include "engine_residency/components.hpp"
#include "engine_residency/engine.hpp"
#include "engine_residency/protocol.hpp"
#include "engine_residency/replacement.hpp"
#include "engine_residency/serving_use.hpp"
#include "engine_residency/state.hpp"

namespace engine_residency {

using detail::get;
using detail::make_payload;
using detail::parse_payload;

namespace {

const char* to_string_phase(ReplacementPlan::Phase p) noexcept {
  switch (p) {
    case ReplacementPlan::Phase::PLANNED: return "PLANNED";
    case ReplacementPlan::Phase::PREPARING: return "PREPARING";
    case ReplacementPlan::Phase::CANDIDATE_READY: return "CANDIDATE_READY";
    case ReplacementPlan::Phase::CUTOVER: return "CUTOVER";
    case ReplacementPlan::Phase::OLD_DRAIN: return "OLD_DRAIN";
    case ReplacementPlan::Phase::RETIRE_OLD: return "RETIRE_OLD";
    case ReplacementPlan::Phase::COMPLETE: return "COMPLETE";
  }
  return "UNKNOWN";
}

// A number field. What is not a number is refused, not read as something else.
std::uint64_t number(const Fields& f, const std::string& key, std::uint64_t absent) {
  auto it = f.find(key);
  if (it == f.end()) return absent;
  std::uint64_t v = 0;
  if (!parseNumber(it->second.c_str(), v)) throw_error(ErrorCode::InvalidArgument, "field " + key + " is not a number");
  return v;
}
std::uint64_t required(const Fields& f, const std::string& key) {
  const std::uint64_t v = number(f, key, 0);
  if (v == 0) throw_error(ErrorCode::InvalidArgument, "field " + key + " is required");
  return v;
}
template <typename Enum>
Enum enumerator(const Fields& f, const std::string& key, Enum last) {
  if (f.find(key) == f.end()) throw_error(ErrorCode::InvalidArgument, "field " + key + " is required");
  const std::uint64_t v = number(f, key, 0);
  if (v > static_cast<std::uint64_t>(last)) throw_error(ErrorCode::InvalidArgument, "field " + key + " is out of range");
  return static_cast<Enum>(v);
}

ProtocolMessage answer(MessageType type, const Fields& fields) {
  ProtocolMessage m;
  m.type = type;
  m.payload = make_payload(fields);
  return m;
}
ProtocolMessage accepted(Fields fields = {}) {
  fields["ok"] = "true";
  return answer(MessageType::REGISTER_ACK, fields);
}
ProtocolMessage refused(ErrorCode code, const std::string& why, Fields fields = {}) {
  fields["code"] = std::to_string(static_cast<int>(code));
  fields["msg"] = why;
  return answer(MessageType::ERROR, fields);
}

}  // namespace

ReadinessProfileId seed_reference_engine(EngineResidency& rt, EngineDefinition& out_def) {
  EngineDefinition def;
  def.engine_id = EngineId(1);
  def.engine_generation = EngineGeneration(1);
  def.config_generation = EngineConfigGeneration(1);
  def.name = "reference-engine";
  def.role = ServingRole::GENERAL_INFERENCE;
  def.backend_id = BackendId(1);
  def.backend_generation = BackendGeneration(1);
  def.model_id = ModelId(1);
  def.model_generation = ModelGeneration(1);
  def.model_name = "reference-model";
  def.model_bytes = 1u << 20;
  def.workspace_bytes = 1u << 16;
  def.kv_capacity_entries = 1024;
  def.kernel_key = "er-reference-kernel";
  def.kernel_generation = KernelGeneration(1);
  def.kernel_required = true;
  def.graph_required = true;
  def.graph_optional_fallback = false;
  def.graph_generation = GraphGeneration(1);
  def.compatibility = CompatibilityKey::with_namespace("ref/v1");
  def.standby_eligible = true;
  def.standby_target = 1;
  def.max_concurrency = 8;
  def.warmup_required = true;
  out_def = rt.define_engine(def);
  ReadinessProfile prof;
  prof.profile_id = ReadinessProfileId(1);
  prof.profile_generation = ReadinessProfileGeneration(1);
  prof.engine_id = def.engine_id;
  prof.engine_generation = def.engine_generation;
  prof.name = "reference-bs1";
  prof.role = ServingRole::GENERAL_INFERENCE;
  prof.max_batch = 1;
  prof.max_seq_len = 4096;
  prof.dtype = "fp32";
  prof.layout = "row-major";
  prof.workspace_bytes = 1u << 16;
  prof.model_bytes = 1u << 20;
  prof.kv_capacity_entries = 1024;
  prof.graph_required = true;
  prof.graph_optional_fallback = false;
  prof.warmup_required = true;
  prof.compatibility = CompatibilityKey::with_namespace("ref/v1");
  ProfileRequirement backend; backend.category = ComponentCategory::BACKEND; backend.kind = RequirementKind::REQUIRED; backend.min_state = ComponentState::VERIFIED; backend.description = "backend verified";
  ProfileRequirement dctx; dctx.category = ComponentCategory::DEVICE_CONTEXT; dctx.kind = RequirementKind::REQUIRED; dctx.min_state = ComponentState::BOUND; dctx.description = "device context bound";
  ProfileRequirement model; model.category = ComponentCategory::MODEL; model.kind = RequirementKind::REQUIRED; model.min_state = ComponentState::VERIFIED; model.subject = "reference-model"; model.generation_family = GenerationFamily::MODEL; model.compatibility = prof.compatibility; model.description = "model bound+verified";
  ProfileRequirement kv; kv.category = ComponentCategory::KV_CAPACITY; kv.kind = RequirementKind::REQUIRED; kv.min_state = ComponentState::BOUND; kv.subject = "kv-main"; kv.generation_family = GenerationFamily::KV_CAPACITY; kv.description = "kv capacity provisioned";
  ProfileRequirement kernel; kernel.category = ComponentCategory::KERNEL; kernel.kind = RequirementKind::REQUIRED; kernel.min_state = ComponentState::VERIFIED; kernel.subject = "er-reference-kernel"; kernel.generation_family = GenerationFamily::KERNEL; kernel.compatibility = prof.compatibility; kernel.description = "kernel bound+verified";
  ProfileRequirement graph; graph.category = ComponentCategory::GRAPH; graph.kind = RequirementKind::REQUIRED; graph.min_state = ComponentState::VERIFIED; graph.subject = "er-reference-graph"; graph.generation_family = GenerationFamily::GRAPH; graph.description = "graph instantiated+verified";
  ProfileRequirement warmup; warmup.category = ComponentCategory::WARMUP; warmup.kind = RequirementKind::REQUIRED; warmup.min_state = ComponentState::VERIFIED; warmup.subject = "warmup"; warmup.description = "warmup verified";
  prof.requirements = {backend, dctx, model, kv, kernel, graph, warmup};
  rt.define_profile(prof);
  return prof.profile_id;
}

// ---------------------------------------------------------------------------
// WorkerLink
// ---------------------------------------------------------------------------
WorkerLink::Turn::Turn(WorkerLink& link) : link_(link) {
  std::unique_lock<std::mutex> lk(link_.mtx_);
  if (link_.gone_ || link_.next_turn_ - link_.current_turn_ > kMaxWaiting) return;
  const std::uint64_t mine = link_.next_turn_++;
  link_.changed_.wait(lk, [&] { return link_.current_turn_ == mine; });
  taken_ = true;
}
WorkerLink::Turn::~Turn() {
  if (!taken_) return;
  std::lock_guard<std::mutex> lk(link_.mtx_);
  ++link_.current_turn_;
  link_.changed_.notify_all();
}

std::optional<Fields> WorkerLink::exchange(const ProtocolMessage& command, MessageType type, std::uint64_t command_id) {
  std::optional<ProtocolMessage> got;
  {
    std::unique_lock<std::mutex> lk(mtx_);
    if (gone_) return std::nullopt;
    awaited_ = true;
    answer_.reset();
    lk.unlock();
    if (!sock_->send_frame(command)) sock_->interrupt();
    lk.lock();
    changed_.wait(lk, [&] { return answer_.has_value() || gone_; });
    got = std::move(answer_);
    answer_.reset();
  }
  if (!got) return std::nullopt;
  Fields fields = parse_payload(got->payload);
  // Another answer than the one awaited leaves nothing known about the worker.
  if (got->type != type || get(fields, "cmd_id", "") != std::to_string(command_id)) { sock_->interrupt(); return std::nullopt; }
  return fields;
}

void WorkerLink::read_answers() {
  ProtocolMessage m;
  while (sock_->recv_frame(m)) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!awaited_) break;  // a command-ready worker only answers
    awaited_ = false;
    answer_ = std::move(m);
    changed_.notify_all();
  }
  end();
}
void WorkerLink::end() {
  std::lock_guard<std::mutex> lk(mtx_);
  gone_ = true;
  changed_.notify_all();
}
void WorkerLink::send_shutdown() {
  ProtocolMessage m;
  m.type = MessageType::SHUTDOWN;
  sock_->send_frame(m);  // the worker reads it after the command it works on
}

// ---------------------------------------------------------------------------
// Coordinator: requests
// ---------------------------------------------------------------------------
void Coordinator::check_current(std::uint32_t epoch, std::uint32_t authority) const {
  if (epoch != 0 && epoch != runtime_.current_epoch().raw()) throw_error(ErrorCode::StaleEpoch, "stale epoch traffic");
  if (authority != 0 && authority != runtime_.current_authority().raw()) throw_error(ErrorCode::StaleAuthority, "stale authority traffic");
}
void Coordinator::require_admitting(EngineIncarnationId id) const {
  if (runtime_.incarnation_is_fenced(id) || runtime_.drain_state(id).admission_fenced) throw_error(ErrorCode::FencedWorker, "fenced/drained incarnation");
}

std::shared_ptr<WorkerLink> Coordinator::link_of(EngineIncarnationId target, std::uint64_t boot) {
  std::lock_guard<std::mutex> lk(mtx_);
  auto it = links_.find(target);
  if (it == links_.end()) throw_error(ErrorCode::NotFound, "no command-ready worker bound to target incarnation");
  if (boot != 0 && it->second->worker_boot().raw() != boot) throw_error(ErrorCode::StaleIncarnation, "worker boot binding mismatch");
  return it->second;
}

ProtocolMessage Coordinator::register_worker(Session& s, const Fields& f) {
  const WorkerId w(required(f, "worker_id"));
  const WorkerBootId b(required(f, "worker_boot"));
  const SourceId src(required(f, "source_id"));
  const SourceBootId srcb(required(f, "source_boot"));
  const std::uint64_t pid = number(f, "pid", 0);
  if (pid > 0xFFFFFFFFull) throw_error(ErrorCode::InvalidArgument, "field pid is out of range");
  std::lock_guard<std::mutex> lk(mtx_);
  if (s.incarnation.is_valid() && !runtime_.incarnation_is_fenced(s.incarnation))
    throw_error(ErrorCode::RegistrationRejected, "this connection has a registered worker already");
  EngineIncarnation reg;
  // A worker that comes back under its boot is the same process: it keeps its
  // incarnation and revalidates.
  for (const auto& i : runtime_.incarnations()) {
    if (i.worker_id == w && i.worker_boot == b && !runtime_.incarnation_is_fenced(i.incarnation_id) && owners_.count(i.incarnation_id) == 0) reg = i;
  }
  const bool reconnected = reg.incarnation_id.is_valid();
  if (!reconnected) {
    const RegistrationPermit permit = runtime_.issue_registration_permit(w, b, src, srcb);
    EngineIncarnation inc;
    inc.engine_id = EngineId(1);
    inc.worker_id = w; inc.worker_boot = b; inc.source_id = src; inc.source_boot = srcb;
    inc.process.pid = static_cast<std::uint32_t>(pid); inc.process.label = get(f, "label", "worker");
    inc.backend_id = BackendId(1); inc.backend_generation = BackendGeneration(1);
    reg = runtime_.register_incarnation(inc, permit);
    // The process this one replaces is cut off.
    for (auto& [id, owner] : owners_) if (owner != &s && runtime_.incarnation_is_fenced(id)) owner->sock->interrupt();
  }
  if (s.incarnation.is_valid()) owners_.erase(s.incarnation);
  s.incarnation = reg.incarnation_id;
  s.worker = w;
  s.boot = b;
  owners_[reg.incarnation_id] = &s;
  return accepted({{"incarnation_id", std::to_string(reg.incarnation_id.raw())},
                   {"incarnation_generation", std::to_string(reg.incarnation_generation.raw())},
                   {"readiness_gen", std::to_string(reg.readiness_generation.raw())},
                   {"reconnected", reconnected ? "true" : "false"},
                   {"epoch", std::to_string(runtime_.current_epoch().raw())},
                   {"authority", std::to_string(runtime_.current_authority().raw())}});
}

ProtocolMessage Coordinator::publish(Session& s, const Fields& f) {
  // Evidence comes from the worker it is about.
  if (!s.incarnation.is_valid() || number(f, "incarnation_id", s.incarnation.raw()) != s.incarnation.raw())
    throw_error(ErrorCode::NotPermitted, "evidence is published by its own registered worker");
  require_admitting(s.incarnation);
  ComponentEvidence ev;
  ev.incarnation_id = s.incarnation;
  ev.category = enumerator(f, "category", ComponentCategory::WARMUP);
  ev.state = enumerator(f, "state", ComponentState::REVALIDATION_REQUIRED);
  ev.provenance = f.count("provenance") != 0 ? enumerator(f, "provenance", Provenance::UNKNOWN) : Provenance::REPORTED;
  ev.subject = get(f, "subject", "");
  ev.namespace_ = get(f, "ns", "er");
  ev.detail = get(f, "detail", "");
  ev.model_generation = ModelGeneration(number(f, "model_gen", 0));
  ev.kv_capacity_generation = KvCapacityGeneration(number(f, "kv_gen", 0));
  ev.kernel_generation = KernelGeneration(number(f, "kernel_gen", 0));
  ev.graph_generation = GraphGeneration(number(f, "graph_gen", 0));
  if (f.count("compat") != 0) ev.compatibility = CompatibilityKey::with_namespace(get(f, "compat", ""));
  ev.size_bytes = number(f, "size_bytes", 0);
  ev.elapsed_ns = number(f, "elapsed_ns", 0);
  ev.coordinator_epoch = runtime_.current_epoch();
  const ComponentEvidence pub = runtime_.publish_component(ev);
  return answer(MessageType::PREPARE_RESULT, {{"ok", "true"}, {"evidence_id", std::to_string(pub.evidence_id.raw())}});
}

ProtocolMessage Coordinator::prepare(Session& s) {
  const PreparationPlan plan = runtime_.create_preparation_plan(s.incarnation, ReadinessProfileId(1), DesiredResidency::WARM);
  PreparationAttempt a = runtime_.begin_preparation(plan);
  try {
    for (std::size_t i = 0; i < plan.steps.size(); ++i) a = runtime_.step_preparation(a.attempt_id);
    a = runtime_.complete_preparation(a.attempt_id);
  } catch (const DomainError&) {
    try { runtime_.rollback_preparation(a.attempt_id, "preparation failed"); } catch (const DomainError&) { /* it has ended already */ }
    throw;
  }
  return answer(MessageType::PREPARE_RESULT, {{"ok", a.published_ready ? "true" : "false"}, {"preparation", to_string(a.state)},
                                              {"readiness_gen", std::to_string(runtime_.current_readiness_generation(s.incarnation).raw())}});
}

ProtocolMessage Coordinator::activate(Session& s, const Fields& f) {
  const EngineIncarnationId target(number(f, "incarnation_id", s.incarnation.raw()));
  require_admitting(target);
  ActivationRequest req;
  req.incarnation_id = target;
  req.engine_id = EngineId(1);
  req.profile_id = ReadinessProfileId(1);
  const std::uint64_t rgen = number(f, "readiness_gen", 0);
  req.readiness_generation = rgen != 0 ? ReadinessGeneration(rgen) : runtime_.current_readiness_generation(target);
  req.standby_generation = StandbyGeneration(1);
  req.caller_authority = runtime_.current_authority();
  req.slot_id = EngineSlotId(number(f, "slot_id", 1));
  req.caller = get(f, "caller", "controller");
  const ActivationRecord rec = runtime_.activate(req);
  return accepted({{"activation_id", std::to_string(rec.activation_id.raw())}, {"activation_gen", std::to_string(rec.activation_generation.raw())},
                   {"state", to_string(rec.state)}});
}

namespace {
// The generations a request leaves out are the current ones; the acquisition
// compares them again under the runtime's lock.
ServingUseToken wanted_use(EngineResidency& rt, EngineIncarnationId target, const Fields& f) {
  ServingUseToken tok;
  tok.incarnation_id = target;
  tok.profile_id = ReadinessProfileId(1);
  const std::uint64_t rgen = number(f, "readiness_gen", 0);
  tok.readiness_generation = rgen != 0 ? ReadinessGeneration(rgen) : rt.current_readiness_generation(target);
  tok.activation_generation = ActivationGeneration(number(f, "activation_gen", 0));
  tok.execution_id = ExecutionId(number(f, "execution_id", 0));
  tok.workload_id = WorkloadId(number(f, "workload_id", 0));
  return tok;
}
}  // namespace

ProtocolMessage Coordinator::acquire(Session& s, const Fields& f) {
  const EngineIncarnationId target(number(f, "incarnation_id", number(f, "target_incarnation", s.incarnation.raw())));
  require_admitting(target);
  const ServingUseToken got = runtime_.acquire_serving_use(wanted_use(runtime_, target, f), get(f, "caller", "controller"));
  s.uses[got.use_id.raw()] = got;
  return accepted({{"use_id", std::to_string(got.use_id.raw())}, {"use_gen", std::to_string(got.use_generation.raw())}});
}

ProtocolMessage Coordinator::release(Session& s, const Fields& f) {
  // A use is released by the connection that acquired it. A drain fences
  // admission, not completion: a use admitted before it is still released.
  auto it = s.uses.find(required(f, "use_id"));
  if (it == s.uses.end() || number(f, "incarnation_id", it->second.incarnation_id.raw()) != it->second.incarnation_id.raw())
    throw_error(ErrorCode::UnknownUse, "this connection holds no such serving use");
  const ServingUseToken tok = it->second;
  s.uses.erase(it);
  const bool ok = get(f, "ok", "1") == "1";
  runtime_.release_serving_use(tok, ok ? WorkOutcome::COMPLETED : WorkOutcome::FAILED, get(f, "detail", "released"));
  return accepted();
}

ProtocolMessage Coordinator::replace(const Fields& f) {
  const std::string action = get(f, "replacement_action", "");
  ReplacementPlan plan;
  if (action == "begin") {
    plan.engine_id = EngineId(1);
    plan.old_incarnation = EngineIncarnationId(required(f, "old_incarnation"));
    plan.candidate_incarnation = EngineIncarnationId(required(f, "candidate_incarnation"));
    plan.epoch = runtime_.current_epoch();
    plan.authority = runtime_.current_authority();
    plan.make_before_break = number(f, "make_before_break", 1) != 0;
    plan = runtime_.begin_replacement(plan);
  } else if (action == "commit") {
    plan = runtime_.commit_cutover(ReplacementId(required(f, "replacement_id")));
  } else if (action == "retire") {
    plan = runtime_.retire_old(ReplacementId(required(f, "replacement_id")));
  } else {
    throw_error(ErrorCode::InvalidArgument, "unknown replacement_action");
  }
  return accepted({{"replacement_id", std::to_string(plan.replacement_id.raw())}, {"phase", to_string_phase(plan.phase)}});
}

ProtocolMessage Coordinator::execute(const ProtocolMessage& m, const Fields& f) {
  const EngineIncarnationId target(required(f, "target_incarnation"));
  const std::uint64_t cmd_id = number(f, "cmd_id", 0);
  Fields out{{"cmd_id", std::to_string(cmd_id)}};
  const std::uint64_t batch = number(f, "batch", 1), seq_len = number(f, "seq_len", 16);
  if (batch == 0 || seq_len == 0 || batch > 0xFFFFFFFFull || seq_len > 0xFFFFFFFFull) throw_error(ErrorCode::InvalidArgument, "impossible shape");
  const auto link = link_of(target, number(f, "target_worker_boot", 0));
  WorkerLink::Turn turn(*link);
  if (!turn) return refused(ErrorCode::ProcessLost, "worker is gone or has too many pending commands", out);
  // While the command waited, its authority may have ended.
  check_current(m.epoch, m.authority);
  require_admitting(target);
  const ServingUseToken use = runtime_.acquire_serving_use(wanted_use(runtime_, target, f), "coordinator");
  ProtocolMessage cmd;
  cmd.type = MessageType::EXECUTE;
  cmd.epoch = static_cast<std::uint32_t>(runtime_.current_epoch().raw());
  cmd.authority = static_cast<std::uint32_t>(runtime_.current_authority().raw());
  cmd.payload = make_payload({{"cmd_id", std::to_string(cmd_id)}, {"seed", std::to_string(number(f, "seed", 42))}, {"batch", std::to_string(batch)},
                              {"seq_len", std::to_string(seq_len)}, {"hold_iters", std::to_string(number(f, "hold_iters", 0))},
                              {"marker", get(f, "marker", "")}, {"hold_barrier", get(f, "hold_barrier", "")}});
  const auto got = link->exchange(cmd, MessageType::EXECUTION_RESULT, cmd_id);
  const bool ok = got && get(*got, "ok", "0") == "1";
  try {
    runtime_.release_serving_use(use, ok ? WorkOutcome::COMPLETED : WorkOutcome::FAILED, ok ? "execute completed" : "execute failed");
  } catch (const DomainError& e) {
    // A fence has closed the use meanwhile: the result comes too late.
    return refused(e.code(), std::string("execution result is stale: ") + e.what(), out);
  }
  if (!got) return refused(ErrorCode::ProcessLost, "worker ended during execute", out);
  for (const auto& kv : *got) out.emplace(kv.first, kv.second);
  return ok ? answer(MessageType::REGISTER_ACK, out) : refused(ErrorCode::BackendError, "worker reported failure", out);
}

ProtocolMessage Coordinator::drain(Session& s, const ProtocolMessage& m, const Fields& f) {
  const EngineIncarnationId target(number(f, "target_incarnation", 0));
  if (!target.is_valid()) {  // a worker drains itself
    runtime_.request_drain(s.incarnation);
    return answer(MessageType::DRAIN_RESULT, {{"ok", "true"}});
  }
  const std::uint64_t cmd_id = number(f, "cmd_id", 0);
  Fields out{{"cmd_id", std::to_string(cmd_id)}};
  const auto link = link_of(target, number(f, "target_worker_boot", 0));
  runtime_.request_drain(target);  // admission ends now, before the command's turn
  const auto phase = [&] { out["drain_phase"] = to_string(runtime_.drain_state(target).phase); };
  WorkerLink::Turn turn(*link);
  phase();
  if (!turn) return refused(ErrorCode::ProcessLost, "worker is gone or has too many pending commands", out);
  check_current(m.epoch, m.authority);
  if (runtime_.drain_state(target).phase == DrainPhase::DRAINED) return accepted(out);
  // The backend is cleaned up only when nothing uses it any more.
  if (runtime_.drain_state(target).active_use != 0) return refused(ErrorCode::DrainInProgress, "admitted use is outstanding; drain again when it is released", out);
  ProtocolMessage cmd;
  cmd.type = MessageType::DRAIN;
  cmd.epoch = static_cast<std::uint32_t>(runtime_.current_epoch().raw());
  cmd.authority = static_cast<std::uint32_t>(runtime_.current_authority().raw());
  cmd.payload = make_payload({{"cmd_id", std::to_string(cmd_id)}, {"marker", get(f, "marker", "")}});
  const auto got = link->exchange(cmd, MessageType::DRAIN_RESULT, cmd_id);
  if (!got) return refused(ErrorCode::ProcessLost, "worker ended during drain", out);
  for (const auto& kv : *got) out.emplace(kv.first, kv.second);
  if (get(*got, "ok", "0") != "1") return refused(ErrorCode::BackendError, "backend cleanup failed", out);
  runtime_.acknowledge_backend_cleanup(target);
  phase();
  return answer(MessageType::REGISTER_ACK, out);
}

ProtocolMessage Coordinator::command_ready(Session& s) {
  if (!s.incarnation.is_valid()) throw_error(ErrorCode::InvalidState, "no worker is registered on this connection");
  require_admitting(s.incarnation);
  return accepted({{"command_ready", "true"}, {"incarnation_id", std::to_string(s.incarnation.raw())}});
}

ProtocolMessage Coordinator::handle(Session& s, const ProtocolMessage& m, const Fields& f) {
  check_current(m.epoch, m.authority);
  switch (m.type) {
    case MessageType::HELLO:
      return accepted({{"epoch", std::to_string(runtime_.current_epoch().raw())}, {"authority", std::to_string(runtime_.current_authority().raw())}});
    case MessageType::REGISTER: return register_worker(s, f);
    case MessageType::PUBLISH_COMPONENT: return publish(s, f);
    case MessageType::PREPARE: return prepare(s);
    case MessageType::ACTIVATE: return activate(s, f);
    case MessageType::ACQUIRE_USE: return acquire(s, f);
    case MessageType::RELEASE_USE: return release(s, f);
    case MessageType::REPLACE: return replace(f);
    case MessageType::EXECUTE: return execute(m, f);
    case MessageType::DRAIN: return drain(s, m, f);
    case MessageType::COMMAND_READY: return command_ready(s);
    case MessageType::QUERY_READINESS: {
      const EngineIncarnationId target(number(f, "incarnation_id", s.incarnation.raw()));
      require_admitting(target);
      const ReadinessResult rr = runtime_.evaluate_readiness(target, ReadinessProfileId(1));
      std::string missing;
      for (const auto* list : {&rr.missing, &rr.incompatible}) for (const auto& x : *list) missing += (missing.empty() ? "" : ",") + x;
      return answer(MessageType::PREPARE_RESULT, {{"outcome", to_string(rr.outcome)}, {"missing", missing}, {"readiness_gen", std::to_string(rr.readiness_generation.raw())}});
    }
    case MessageType::EXECUTION_RESULT:
      // A worker reports on the work of its own incarnation.
      if (!s.incarnation.is_valid() || number(f, "incarnation_id", s.incarnation.raw()) != s.incarnation.raw())
        throw_error(ErrorCode::NotPermitted, "execution results come from the worker itself");
      if (runtime_.incarnation_is_fenced(s.incarnation)) throw_error(ErrorCode::FencedWorker, "fenced incarnation");
      return accepted();
    case MessageType::REVALIDATE:
      if (!s.incarnation.is_valid()) throw_error(ErrorCode::InvalidState, "no worker is registered on this connection");
      runtime_.revalidate(s.incarnation);
      return accepted({{"readiness_gen", std::to_string(runtime_.current_readiness_generation(s.incarnation).raw())}});
    case MessageType::QUERY_DRAIN: {
      const EngineIncarnationId target(number(f, "incarnation_id", s.incarnation.raw()));
      runtime_.current_readiness_generation(target);  // it must exist
      const DrainState st = runtime_.drain_state(target);
      return accepted({{"drain_phase", to_string(st.phase)}, {"active_use", std::to_string(st.active_use)}, {"admission_fenced", st.admission_fenced ? "1" : "0"},
                       {"backend_cleanup_ack", st.backend_cleanup_ack ? "1" : "0"}, {"total_active_use", std::to_string(runtime_.active_use_count())}});
    }
    case MessageType::FENCE_WORKER: {
      const WorkerId w(required(f, "worker_id"));
      const WorkerBootId b(required(f, "worker_boot"));
      runtime_.fence_worker(w, b, get(f, "reason", ""));
      {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto& [id, owner] : owners_) if (owner != &s && runtime_.incarnation_is_fenced(id)) owner->sock->interrupt();
      }
      save_if_configured();
      return accepted();
    }
    case MessageType::SAVE: {
      // The file is the coordinator's own; no client chooses another one.
      if (state_path_.empty()) throw_error(ErrorCode::NotPermitted, "this coordinator has no state file");
      if (get(f, "path", state_path_) != state_path_) throw_error(ErrorCode::NotPermitted, "state is saved to the coordinator's own file only");
      save_if_configured();
      return accepted();
    }
    case MessageType::SHUTDOWN:
      save_if_configured();
      return accepted();
    default: throw_error(ErrorCode::NotSupported, "unhandled message");
  }
  return refused(ErrorCode::NotSupported, "unhandled message");
}

// ---------------------------------------------------------------------------
// Coordinator: sessions
// ---------------------------------------------------------------------------
void Coordinator::run_session(Session& s) {
  ProtocolMessage m;
  while (!stopping_ && s.sock->recv_frame(m)) {
    ProtocolMessage reply;
    const Fields f = parse_payload(m.payload);
    try {
      reply = handle(s, m, f);
    } catch (const DomainError& e) {
      reply = refused(e.code(), e.what(), {{"cmd_id", get(f, "cmd_id", "0")}});
    } catch (const std::exception& e) {
      reply = refused(ErrorCode::Internal, e.what(), {{"cmd_id", get(f, "cmd_id", "0")}});
    }
    reply.epoch = m.epoch;
    reply.authority = m.authority;
    if (m.type == MessageType::COMMAND_READY && reply.type != MessageType::ERROR) {
      const auto link = std::make_shared<WorkerLink>(s.sock, s.worker, s.boot, s.incarnation);
      // The answer goes first; from then on the connection carries commands.
      if (!s.sock->send_frame(reply)) break;
      { std::lock_guard<std::mutex> lk(mtx_); links_[s.incarnation] = link; }
      std::printf("WORKER_COMMAND_READY incarnation=%llu\n", static_cast<unsigned long long>(s.incarnation.raw()));
      link->read_answers();
      break;
    }
    const bool sent = s.sock->send_frame(reply);
    if (m.type == MessageType::SHUTDOWN) { stopping_ = true; break; }
    if (!sent) break;
  }
  end_session(s);
}

// What the connection held is given up: its uses with an unknown outcome, and a
// worker's authority until it has come back and revalidated.
void Coordinator::end_session(Session& s) {
  for (const auto& kv : s.uses) {
    try { runtime_.release_serving_use(kv.second, WorkOutcome::UNKNOWN, "the connection that acquired it ended"); } catch (const DomainError&) { /* closed by a fence */ }
  }
  std::lock_guard<std::mutex> lk(mtx_);
  auto it = owners_.find(s.incarnation);
  if (it == owners_.end() || it->second != &s) return;
  owners_.erase(it);
  links_.erase(s.incarnation);
  if (stopping_) return;
  try { runtime_.suspend(s.incarnation, "worker connection ended"); } catch (const DomainError& e) { std::printf("suspend failed: %s\n", e.what()); }
}

void Coordinator::save_if_configured() {
  std::string error;
  if (!state_path_.empty() && !save(error)) throw_error(ErrorCode::PersistenceRejected, "state could not be written: " + error);
}

}  // namespace engine_residency
