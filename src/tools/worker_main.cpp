#include "arguments.hpp"
#include "engine_residency/backend.hpp"
#include "engine_residency/components.hpp"
#include "engine_residency/engine.hpp"
#include "engine_residency/net.hpp"
#include "engine_residency/protocol.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace engine_residency;
using engine_residency::detail::get;
using engine_residency::detail::make_payload;
using engine_residency::detail::parse_payload;
using Fields = std::map<std::string, std::string>;

namespace {

struct Options {
  std::string host = "127.0.0.1", label = "worker", result_file, ready_marker;
  std::uint16_t port = 27200;
  std::uint64_t worker_id = 1, boot = 1, slot = 1;
  std::uint32_t pid = 0, serve = 0;
  bool cuda = false, stay_alive = false, command = false, no_activate = false;
};

bool parse(int argc, char** argv, Options& o) {
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--cuda") { o.cuda = true; continue; }
    if (a == "--stay-alive") { o.stay_alive = true; continue; }
    if (a == "--command") { o.command = true; continue; }
    if (a == "--no-activate") { o.no_activate = true; continue; }
    if (++i >= argc) return false;
    const char* v = argv[i];
    bool ok = true;
    if (a == "--host") o.host = v;
    else if (a == "--label") o.label = v;
    else if (a == "--result") o.result_file = v;
    else if (a == "--ready-marker") o.ready_marker = v;
    else if (a == "--port") ok = parseNumber(v, o.port);
    else if (a == "--worker-id") ok = parseNumber(v, o.worker_id) && o.worker_id != 0;
    else if (a == "--boot") ok = parseNumber(v, o.boot) && o.boot != 0;
    else if (a == "--slot") ok = parseNumber(v, o.slot);
    else if (a == "--pid") ok = parseNumber(v, o.pid);
    else if (a == "--serve") ok = parseNumber(v, o.serve);
    else ok = false;
    if (!ok) return false;
  }
  return true;
}

std::uint64_t number(const Fields& f, const std::string& key, std::uint64_t absent = 0) {
  std::uint64_t v = absent;
  auto it = f.find(key);
  if (it != f.end() && !parseNumber(it->second.c_str(), v)) throw std::runtime_error("field " + key + " is not a number");
  return v;
}
void write_text(const std::string& path, const std::string& text) {
  std::ofstream out(path, std::ios::binary);
  out << text;
  out.close();
  if (!out) throw std::runtime_error("cannot write " + path);
}

// One connection: every request gets exactly one answer.
class Link {
 public:
  bool connect(const std::string& host, std::uint16_t port) { return sock_.connect(host, port); }
  ProtocolMessage call(MessageType t, const Fields& f) {
    ProtocolMessage m;
    m.type = t; m.epoch = epoch; m.authority = authority; m.payload = make_payload(f);
    if (!sock_.send_frame(m) || !sock_.recv_frame(m)) throw std::runtime_error("the coordinator ended the connection");
    return m;
  }
  Fields require(MessageType t, const Fields& f) {
    const ProtocolMessage m = call(t, f);
    Fields out = parse_payload(m.payload);
    if (m.type == MessageType::ERROR) throw std::runtime_error(std::string(to_string(t)) + " rejected: " + get(out, "msg", "?"));
    return out;
  }
  bool receive(ProtocolMessage& m) { return sock_.recv_frame(m); }
  void reply(MessageType t, const Fields& f) {
    ProtocolMessage m;
    m.type = t; m.epoch = epoch; m.authority = authority; m.payload = make_payload(f);
    if (!sock_.send_frame(m)) throw std::runtime_error("the coordinator ended the connection");
  }
  std::uint32_t epoch{0}, authority{0};

 private:
  net::TcpSocket sock_;
};

ComputeInput input_for(std::uint32_t batch, std::uint32_t seq_len, std::uint64_t seed) {
  ComputeInput in;
  in.batch = batch; in.seq_len = seq_len; in.seed = seed;
  const std::uint64_t n = static_cast<std::uint64_t>(batch) * seq_len;
  if (n > (1u << 20)) throw std::runtime_error("shape is too large for the reference engine");
  for (std::uint64_t j = 0; j < n; ++j) in.input.push_back(static_cast<float>((j + seed % 11) % 11));
  return in;
}
// Executes on the backend and compares with the CPU reference.
bool execute(ReferenceBackend& backend, const ComputeInput& in, ComputeResult& result) {
  ComputeResult cpu;
  cpu.ok = true; cpu.output = cpu_reference_compute(in); cpu.seed = in.seed;
  result = backend.execute(in);
  return backend.verify_parity(result, cpu);
}

// Prepares the backend and publishes what was really done, after it was done.
void prepare_and_publish(Link& link, ReferenceBackend& backend, std::uint64_t inc) {
  const auto publish = [&](ComponentCategory c, ComponentState st, const std::string& subject, const std::string& detail, Fields f) {
    f["category"] = std::to_string(static_cast<int>(c)); f["state"] = std::to_string(static_cast<int>(st)); f["subject"] = subject; f["detail"] = detail;
    f["incarnation_id"] = std::to_string(inc); f["provenance"] = std::to_string(static_cast<int>(Provenance::MEASURED));
    link.require(MessageType::PUBLISH_COMPONENT, f);
  };
  const auto done = [](bool ok, ComponentState state) { return ok ? state : ComponentState::FAILED; };
  constexpr Bytes kModel = 1u << 20, kWorkspace = 1u << 16;
  constexpr std::uint64_t kKv = 1024;
  const BackendDiscovery disc = backend.discover(0);
  publish(ComponentCategory::BACKEND, ComponentState::VERIFIED, "backend-reference", disc.backend_name, {});
  publish(ComponentCategory::DEVICE_CONTEXT, done(disc.has_device_context, ComponentState::BOUND), "device-context-0", disc.device_name, {});
  const bool memory = backend.prepare(kModel, kWorkspace, kKv);
  publish(ComponentCategory::KV_CAPACITY, done(memory, ComponentState::BOUND), "kv-main", "kv entries provisioned", {{"kv_gen", "1"}, {"size_bytes", std::to_string(kKv)}});
  const bool kernel = memory && backend.bind_kernel("er-reference-kernel");
  const bool graph = kernel && backend.instantiate_graph(true);
  // One real computation through the bound buffers, kernel and graph verifies them.
  ComputeResult warm;
  if (graph) warm = backend.warmup(1, 16);
  ComputeInput zero;
  zero.batch = 1; zero.seq_len = 16; zero.seed = 42; zero.input.assign(16, 0.0f);
  ComputeResult cpu;
  cpu.ok = true; cpu.output = cpu_reference_compute(zero); cpu.seed = 42;
  const bool verified = graph && backend.verify_parity(warm, cpu);
  publish(ComponentCategory::MODEL, done(verified, ComponentState::VERIFIED), "reference-model", "model bound and used by a verified warmup",
          {{"model_gen", "1"}, {"compat", "ref/v1"}, {"size_bytes", std::to_string(kModel)}});
  publish(ComponentCategory::KERNEL, done(verified, ComponentState::VERIFIED), "er-reference-kernel", "kernel bound and verified", {{"kernel_gen", "1"}, {"compat", "ref/v1"}});
  publish(ComponentCategory::GRAPH, done(verified, ComponentState::VERIFIED), "er-reference-graph", "graph instantiated and replayed", {{"graph_gen", "1"}});
  publish(ComponentCategory::WARMUP, done(verified, ComponentState::VERIFIED), "warmup", "warmup compared with the CPU reference", {{"elapsed_ns", std::to_string(warm.elapsed_ns)}});
}

// Serves commands until the backend is drained or the connection ends.
void serve_commands(Link& link, ReferenceBackend& backend, const Options& o, std::uint64_t inc, std::string& parity_seen, bool& drained) {
  ProtocolMessage m;
  while (!drained && link.receive(m) && m.type != MessageType::SHUTDOWN) {
    const Fields f = parse_payload(m.payload);
    const std::string cmd = std::to_string(number(f, "cmd_id"));
    if (m.type == MessageType::EXECUTE) {
      const std::string marker = get(f, "marker", ""), barrier = get(f, "hold_barrier", "");
      const std::uint64_t seed = number(f, "seed", 42), hold = number(f, "hold_iters");
      bool parity = false;
      ComputeResult result;
      try {
        const ComputeInput in = input_for(static_cast<std::uint32_t>(number(f, "batch", 1)), static_cast<std::uint32_t>(number(f, "seq_len", 16)), seed);
        if (!marker.empty()) write_text(marker + ".executing", "incarnation=" + std::to_string(inc));
        std::printf("WORKER_EXECUTING cmd=%s\n", cmd.c_str());
        parity = execute(backend, in, result);
        for (std::uint64_t h = 0; h < hold; ++h) { ComputeResult again; parity = execute(backend, in, again) && parity; }
        // The barrier holds the admitted use open until the file appears.
        while (!barrier.empty() && !std::filesystem::exists(barrier)) std::this_thread::sleep_for(std::chrono::milliseconds(5));
      } catch (const std::exception& e) { parity = false; result.detail = e.what(); }
      if (!parity) parity_seen = "MISMATCH"; else if (parity_seen == "NA") parity_seen = "OK";
      link.reply(MessageType::EXECUTION_RESULT, {{"cmd_id", cmd}, {"ok", parity ? "1" : "0"}, {"parity", parity ? "ok" : "mismatch"}, {"detail", result.detail}, {"seed", std::to_string(seed)}});
      std::printf("worker %llu execute cmd=%s parity=%s\n", static_cast<unsigned long long>(o.worker_id), cmd.c_str(), parity ? "OK" : "MISMATCH");
    } else if (m.type == MessageType::DRAIN) {
      backend.release();
      if (!get(f, "marker", "").empty()) write_text(get(f, "marker", ""), "cleanup done");
      link.reply(MessageType::DRAIN_RESULT, {{"cmd_id", cmd}, {"ok", "1"}, {"detail", "backend cleanup complete"}});
      std::printf("worker %llu drained (backend cleanup)\n", static_cast<unsigned long long>(o.worker_id));
      drained = true;
    } else {
      throw std::runtime_error("unhandled command");
    }
  }
}

int run(const Options& o) {
  Link link;
  if (!link.connect(o.host, o.port)) { std::printf("worker connect failed\n"); return 1; }
  const unsigned long long who = o.worker_id;
  const Fields hello = link.require(MessageType::HELLO, {{"label", o.label}});
  link.epoch = static_cast<std::uint32_t>(number(hello, "epoch"));
  const Fields reg = link.require(MessageType::REGISTER, {{"worker_id", std::to_string(o.worker_id)}, {"worker_boot", std::to_string(o.boot)}, {"source_id", "1"},
                                                          {"source_boot", std::to_string(o.boot)}, {"pid", std::to_string(o.pid)}, {"label", o.label}});
  const std::uint64_t inc = number(reg, "incarnation_id");
#ifdef ER_HAS_CUDA
  std::unique_ptr<ReferenceBackend> backend = o.cuda ? make_cuda_reference_backend() : make_cpu_reference_backend();
#else
  if (o.cuda) { std::printf("this worker is built without CUDA\n"); return 1; }
  std::unique_ptr<ReferenceBackend> backend = make_cpu_reference_backend();
#endif
  prepare_and_publish(link, *backend, inc);
  // A worker that came back under its boot revalidates; a new one is prepared.
  link.require(get(reg, "reconnected", "") == "true" ? MessageType::REVALIDATE : MessageType::PREPARE, {});
  const Fields ready = link.require(MessageType::QUERY_READINESS, {});
  const std::string outcome = get(ready, "outcome", "UNKNOWN");
  std::printf("worker %llu readiness=%s\n", who, outcome.c_str());

  std::string activation = "NONE", parity = "NA";
  std::uint64_t activation_gen = 0;
  if ((outcome == "READY" || outcome == "DEGRADED") && !o.no_activate) {
    const ProtocolMessage m = link.call(MessageType::ACTIVATE, {{"readiness_gen", get(ready, "readiness_gen", "")}, {"slot_id", std::to_string(o.slot)}, {"caller", "worker"}});
    const Fields f = parse_payload(m.payload);
    activation = m.type == MessageType::ERROR ? "REJECTED:" + get(f, "msg", "?") : get(f, "state", "?");
    if (m.type != MessageType::ERROR) activation_gen = number(f, "activation_gen");
    std::printf("worker %llu activation=%s\n", who, activation.c_str());
  }
  const auto result = [&](const std::string& more) {
    if (o.result_file.empty()) return;
    write_text(o.result_file, "worker=" + std::to_string(o.worker_id) + " incarnation=" + std::to_string(inc) + " readiness=" + outcome + " activation=" + activation + more + "\n");
  };

  if (o.command) {
    link.require(MessageType::COMMAND_READY, {});
    if (!o.ready_marker.empty()) write_text(o.ready_marker, "worker=" + std::to_string(o.worker_id) + " incarnation=" + std::to_string(inc) + " activation=" + activation);
    std::printf("WORKER_READY incarnation=%llu\n", static_cast<unsigned long long>(inc));
    bool drained = false;
    serve_commands(link, *backend, o, inc, parity, drained);
    if (!drained) backend->release();
    result(" command=1 parity=" + parity + " drained=" + (drained ? "1" : "0"));
    return 0;
  }

  for (std::uint32_t i = 0; i < o.serve; ++i) {
    // Work runs only under an admitted use.
    const Fields use = link.require(MessageType::ACQUIRE_USE, {{"readiness_gen", get(ready, "readiness_gen", "")}, {"activation_gen", std::to_string(activation_gen)},
                                                               {"execution_id", std::to_string(i + 1)}, {"workload_id", std::to_string(o.worker_id)}, {"caller", "worker"}});
    ComputeResult r;
    const bool ok = execute(*backend, input_for(1, 16, 1000 + o.worker_id * 7 + i), r);
    if (!ok) parity = "MISMATCH"; else if (parity == "NA") parity = "OK";
    link.require(MessageType::EXECUTION_RESULT, {{"use_id", get(use, "use_id", "")}, {"ok", ok ? "1" : "0"}, {"parity", ok ? "ok" : "mismatch"}, {"detail", r.detail}});
    link.require(MessageType::RELEASE_USE, {{"use_id", get(use, "use_id", "")}, {"ok", ok ? "1" : "0"}});
    std::printf("worker %llu served req %u parity=%s\n", who, i, ok ? "OK" : "MISMATCH");
  }
  result(" parity=" + parity);
  std::printf("WORKER_DONE incarnation=%llu activation=%s parity=%s\n", static_cast<unsigned long long>(inc), activation.c_str(), parity.c_str());
  if (o.stay_alive) {
    std::printf("worker %llu staying alive holding its state\n", who);
    ProtocolMessage m;
    while (link.receive(m) && m.type != MessageType::SHUTDOWN) {}  // until the coordinator is gone
  }
  backend->release();
  return parity == "MISMATCH" ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  Options o;
  if (!parse(argc, argv, o)) {
    std::printf("usage: er_worker [--host <address>] [--port <port>] [--worker-id <id>] [--boot <boot>] [--label <text>] [--pid <pid>] [--slot <slot>] [--cuda]\n"
                "                 [--no-activate] [--serve <n>] [--stay-alive] [--command] [--ready-marker <file>] [--result <file>]\n");
    return 2;
  }
  if (!net::init()) return 1;
  int code = 1;
  try { code = run(o); } catch (const std::exception& e) { std::printf("worker failed: %s\n", e.what()); }
  net::shutdown();
  return code;
}
