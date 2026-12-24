// Real CUDA worker processes: death, fencing, replacement and a restart of the
// coordinator process. The test waits for answers and for what the processes say,
// never for a time.
#include "child_process.hpp"
#include "coordinator_client.hpp"

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <string>

using namespace er_proc;

namespace {
int g_fail = 0;
void check(bool ok, const char* what) { std::printf("%s: %s\n", ok ? "ok" : "FAIL", what); if (!ok) ++g_fail; }
void require(bool ok, const char* what) { check(ok, what); if (!ok) throw std::runtime_error(what); }

// Starts a CUDA worker that serves one request; its incarnation when it activated
// and the result matched the CPU reference.
std::string serve(Child& w, int port, const std::string& id, const std::string& boot, const std::string& slot = "1") {
  std::string rest;
  if (!w.start(ER_WORKER_LOCATION, "--cuda --port " + std::to_string(port) + " --worker-id " + id + " --boot " + boot + " --slot " + slot + " --serve 1 --stay-alive") ||
      !w.wait_line("WORKER_DONE incarnation=", &rest) || rest.find("activation=ACTIVE parity=OK") == std::string::npos) return "";
  return rest.substr(0, rest.find(' '));
}

void death_proof() {
  Child coord, a, b, a2;
  const int port = coord.start_coordinator(ER_COORDINATOR_LOCATION);
  Client ctl;
  require(port != 0 && ctl.connect(port), "coordinator serves");
  const std::string inc = serve(a, port, "1", "1");
  require(inc != "", "worker A activates and executes authorized CUDA work with CPU parity");
  a.kill();
  check(ctl.call(MessageType::FENCE_WORKER, {{"worker_id", "1"}, {"worker_boot", "1"}, {"reason", "worker died"}}).ok(), "worker A fenced");

  // Traffic of the dead boot is rejected without mutating state.
  check(!ctl.enroll("1", "1").ok(), "stale fenced worker A re-registration rejected");
  const std::pair<MessageType, Fields> stale[] = {
      {MessageType::PUBLISH_COMPONENT, {{"category", "2"}, {"state", "5"}, {"subject", "reference-model"}, {"model_gen", "1"}, {"compat", "ref/v1"}}},
      {MessageType::QUERY_READINESS, {}}, {MessageType::ACTIVATE, {{"slot_id", "1"}}}, {MessageType::RELEASE_USE, {{"use_id", "1"}}},
      {MessageType::EXECUTION_RESULT, {{"use_id", "1"}, {"ok", "1"}}}};
  for (auto [type, fields] : stale) {
    fields["incarnation_id"] = inc;
    std::printf("stale %s: ", to_string(type));
    check(!ctl.call(type, fields).ok(), "rejected");
  }
  check(serve(b, port, "2", "1") != "", "worker B activates under fresh authority and executes with parity");
  check(serve(a2, port, "1", "2", "2") != "", "replacement A-prime prepares fresh process-local state, activates and serves with parity");
}

void restart_proof() {
  const StateFile state("restart");
  Child a;
  std::string epoch;
  {
    Child coord;
    const int port = coord.start_coordinator(ER_COORDINATOR_LOCATION, state.path());
    Client ctl;
    require(port != 0 && ctl.connect(port), "first coordinator serves");
    require(serve(a, port, "1", "1") != "", "worker A serves before the coordinator restart");
    check(ctl.call(MessageType::SAVE).ok(), "durable state saved");
    epoch = ctl.call(MessageType::HELLO)["epoch"];
    coord.kill();
  }
  check(a.wait() == 0, "worker A ends with its coordinator");
  Child coord, a2;
  const int port = coord.start_coordinator(ER_COORDINATOR_LOCATION, state.path());
  Client ctl;
  require(port != 0 && ctl.connect(port), "second coordinator serves");
  check(std::strtoull(ctl.call(MessageType::HELLO)["epoch"].c_str(), nullptr, 10) > std::strtoull(epoch.c_str(), nullptr, 10), "durable coordinator epoch advanced");
  check(!ctl.call(MessageType::HELLO, {}, static_cast<std::uint32_t>(std::strtoul(epoch.c_str(), nullptr, 10))).ok(), "old-epoch traffic rejected");
  check(serve(a2, port, "3", "9", "7") != "", "fresh worker activates and executes with parity under the new epoch");
}
}  // namespace

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (!net::init()) return 1;
  for (void (*proof)() : {&death_proof, &restart_proof}) {
    try { proof(); } catch (const std::exception& e) { std::printf("FAIL: %s\n", e.what()); ++g_fail; }
  }
  net::shutdown();
  std::printf("cuda worker-death test failures=%d\n", g_fail);
  return g_fail == 0 ? 0 : 1;
}
