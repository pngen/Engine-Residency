// The coordinator as a real process, driven over its protocol by one connection.
#include "child_process.hpp"
#include "coordinator_client.hpp"

#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>

using namespace er_proc;

static void require(bool ok, const std::string& what) {
  if (!ok) throw std::runtime_error(what);
  std::printf("integration: %s\n", what.c_str());
}

static void run() {
  Child coord;
  const int port = coord.start_coordinator(ER_COORDINATOR_LOCATION);
  Client c;
  require(port != 0 && c.connect(port) && c.call(MessageType::HELLO, {{"label", "integration"}}).ok(), "coordinator reachable");
  require(c.enroll("1", "1").ok(), "worker A registered");
  require(c.publish_all(), "worker A published its evidence");
  require(c.call(MessageType::QUERY_READINESS)["outcome"] == "READY", "readiness is READY");

  const std::string rgen = "1";
  Reply use = c.call(MessageType::ACQUIRE_USE, {{"readiness_gen", rgen}, {"execution_id", "1"}, {"workload_id", "1"}, {"caller", "integration"}});
  require(use.ok() && use["use_id"] != "", "serving use acquired");
  require(c.call(MessageType::RELEASE_USE, {{"use_id", use["use_id"]}}).ok(), "serving use released");

  // A drain fences admission, not completion: a use admitted before the drain
  // is released, leaving the drain waiting only for the backend cleanup.
  use = c.call(MessageType::ACQUIRE_USE, {{"readiness_gen", rgen}, {"execution_id", "2"}, {"workload_id", "2"}, {"caller", "integration"}});
  require(use.ok(), "serving use acquired before the drain");
  require(c.call(MessageType::DRAIN).ok(), "drain requested");
  Reply d = c.call(MessageType::QUERY_DRAIN);
  require(d["active_use"] == "1" && d["drain_phase"] == "ACTIVE_USE_REMAINING", "the drain waits for the open use");
  require(!c.call(MessageType::ACQUIRE_USE, {{"readiness_gen", rgen}}).ok(), "no new use is admitted");
  require(c.call(MessageType::RELEASE_USE, {{"use_id", use["use_id"]}}).ok(), "the use admitted before the drain is released");
  d = c.call(MessageType::QUERY_DRAIN);
  require(d["total_active_use"] == "0" && d["drain_phase"] == "BACKEND_CLEANUP_PENDING", "the drain waits for the backend cleanup only");

  Client other;
  require(other.connect(port), "second connection");
  require(!other.enroll("1", "1").ok(), "duplicate register rejected");
  require(c.call(MessageType::FENCE_WORKER, {{"worker_id", "1"}, {"worker_boot", "1"}, {"reason", "worker died"}}).ok(), "worker A fenced");
  require(!c.enroll("1", "1").ok(), "fenced re-register rejected");
  require(c.enroll("1", "2").ok(), "replacement registered");
  require(c.call(MessageType::SHUTDOWN).ok() && coord.wait() == 0, "the coordinator shuts down");
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (!net::init()) return 1;
  int code = 1;
  try { run(); code = 0; } catch (const std::exception& e) { std::printf("FAIL: %s\n", e.what()); }
  net::shutdown();
  std::printf(code == 0 ? "integration tests pass\n" : "integration tests FAILED\n");
  return code;
}
