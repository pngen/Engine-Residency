// Targeted worker commands over real processes: drain with admitted work held
// open, make-before-break replacement, and worker death before the cleanup is
// acknowledged. The test waits for answers and for what the processes say, never
// for a time.
#include "child_process.hpp"
#include "coordinator_client.hpp"

#include <cstdio>
#include <exception>
#include <future>
#include <stdexcept>
#include <string>

using namespace er_proc;

namespace {

#ifdef ER_TEST_CUDA
const std::string kDevice = " --cuda";
#else
const std::string kDevice;
#endif

int g_fail = 0;
void check(bool ok, const char* what) { std::printf("%s: %s\n", ok ? "ok" : "FAIL", what); if (!ok) ++g_fail; }
void require(bool ok, const char* what) { check(ok, what); if (!ok) throw std::runtime_error(what); }

struct Stand {
  Stand() : port(coord.start_coordinator(ER_COORDINATOR_LOCATION)) { require(port != 0 && ctl.connect(port), "coordinator serves"); }
  // Starts a command-mode worker and returns its incarnation.
  std::string start(Child& w, const std::string& id, const std::string& more = "") {
    std::string inc;
    require(w.start(ER_WORKER_LOCATION, "--port " + std::to_string(port) + kDevice + " --worker-id " + id + " --boot 1 --command" + more) &&
                w.wait_line("WORKER_READY incarnation=", &inc) && coord.wait_line("WORKER_COMMAND_READY incarnation=" + inc), "worker is command-ready");
    return inc;
  }
  // A command on a connection of its own, answered whenever it is.
  std::future<Reply> later(MessageType t, const Fields& f) {
    return std::async(std::launch::async, [this, t, f] { Client c; if (!c.connect(port)) throw std::runtime_error("connect"); return c.call(t, f); });
  }
  Reply drain_state(const std::string& inc) { return ctl.call(MessageType::QUERY_DRAIN, {{"incarnation_id", inc}}); }
  Child coord;
  int port;
  Client ctl;
};
Fields target(const std::string& inc, const std::string& cmd, Fields f = {}) {
  f["target_incarnation"] = inc; f["target_worker_boot"] = "1"; f["cmd_id"] = cmd;
  return f;
}
// A file whose appearance lets held work go on. Gone with the test.
struct Barrier : StateFile {
  explicit Barrier(const std::string& name) : StateFile(name) {}
  void open() { CloseHandle(CreateFileA(path().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)); }
};
bool exists(const std::string& path) { return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

void drain_proof() {
  Barrier barrier("drain_barrier");
  StateFile cleanup("drain_cleanup");
  Stand s;
  Child w;
  const std::string inc = s.start(w, "1");
  auto exe = s.later(MessageType::EXECUTE, target(inc, "1", {{"seed", "42"}, {"batch", "1"}, {"seq_len", "16"}, {"hold_barrier", barrier.path()}}));
  require(w.wait_line("WORKER_EXECUTING cmd=1"), "use admitted and outstanding");
  auto drain = s.later(MessageType::DRAIN, target(inc, "2", {{"marker", cleanup.path()}}));
  Reply d = s.drain_state(inc);
  while (d["drain_phase"] == "NONE") { ::Sleep(1); d = s.drain_state(inc); }
  check(d["drain_phase"] == "ACTIVE_USE_REMAINING" && d["active_use"] == "1", "drain requested while use outstanding");
  check(d["admission_fenced"] == "1", "admission fenced under outstanding use");
  check(!s.ctl.call(MessageType::ACQUIRE_USE, {{"target_incarnation", inc}, {"execution_id", "99"}}).ok(), "new serving-use acquisition rejects after drain request");
  check(!exists(cleanup.path()), "the backend is not cleaned up under admitted work");

  barrier.open();
  const Reply e = exe.get(), r = drain.get();
  check(e.ok() && e["parity"] == "ok" && e["cmd_id"] == "1", "admitted work completes with CPU parity");
  check(r.ok() && r["drain_phase"] == "DRAINED" && r["cmd_id"] == "2", "DRAINED reached after use closure and cleanup acknowledgment");
  check(exists(cleanup.path()), "worker performed actual backend cleanup");
  check(w.wait() == 0, "the drained worker ends");

  check(!s.ctl.call(MessageType::RELEASE_USE, {{"incarnation_id", inc}, {"use_id", "1"}}).ok(), "stale release rejected");
  check(!s.ctl.call(MessageType::EXECUTION_RESULT, {{"incarnation_id", inc}, {"use_id", "1"}, {"ok", "1"}}).ok(), "stale completion rejected");
  check(!s.ctl.call(MessageType::EXECUTE, target(inc, "9")).ok(), "stale execute after the drain rejected");
  check(s.drain_state(inc)["drain_phase"] == "DRAINED", "the drain stays complete");
}

void replacement_proof() {
  StateFile cleanup("repl_cleanup");
  Stand s;
  Child old_worker, new_worker;
  const std::string old_inc = s.start(old_worker, "1"), cand = s.start(new_worker, "2", " --no-activate");
  require(old_inc != cand, "distinct old and candidate incarnations");
  Reply r = s.ctl.call(MessageType::REPLACE, {{"replacement_action", "begin"}, {"old_incarnation", old_inc}, {"candidate_incarnation", cand}, {"make_before_break", "1"}});
  require(r.ok() && r["replacement_id"] != "", "authorized begin_replacement accepted");
  const std::string id = r["replacement_id"];
  check(s.ctl.call(MessageType::QUERY_READINESS, {{"incarnation_id", cand}})["outcome"] == "READY", "candidate readiness verified");
  check(s.ctl.call(MessageType::EXECUTE, target(old_inc, "1")).ok(), "the old incarnation serves until the cutover");
  check(s.ctl.call(MessageType::REPLACE, {{"replacement_action", "commit"}, {"replacement_id", id}}).ok(), "authorized commit_cutover accepted");
  check(!s.ctl.call(MessageType::EXECUTE, target(old_inc, "2")).ok(), "old admission fenced at the cutover");
  r = s.ctl.call(MessageType::EXECUTE, target(cand, "3", {{"seed", "77"}, {"seq_len", "32"}}));
  check(r.ok() && r["parity"] == "ok", "replacement executes authorized work with CPU parity");
  r = s.ctl.call(MessageType::DRAIN, target(old_inc, "4", {{"marker", cleanup.path()}}));
  check(r.ok() && r["drain_phase"] == "DRAINED" && exists(cleanup.path()), "old backend drained and cleaned");
  check(s.ctl.call(MessageType::REPLACE, {{"replacement_action", "retire"}, {"replacement_id", id}}).ok(), "old incarnation retires");
  check(!s.ctl.call(MessageType::EXECUTE, target(old_inc, "5")).ok(), "old executes cannot affect current authority");
  check(!s.ctl.call(MessageType::PUBLISH_COMPONENT, {{"incarnation_id", old_inc}, {"category", "2"}, {"state", "5"}, {"subject", "reference-model"}}).ok(), "old component publication rejected");
  check(!s.ctl.call(MessageType::ACTIVATE, {{"incarnation_id", old_inc}, {"slot_id", "1"}}).ok(), "the old incarnation does not take authority back");
  r = s.ctl.call(MessageType::EXECUTE, target(cand, "6", {{"seed", "101"}, {"seq_len", "32"}}));
  check(r.ok() && r["parity"] == "ok", "replacement still serves with parity after old retirement");
  check(s.ctl.call(MessageType::SHUTDOWN).ok() && s.coord.wait() == 0 && new_worker.wait() == 0, "coordinator and worker end by themselves");
}

void hardening_proof() {
  Barrier barrier("hard_barrier");
  Stand s;
  Child w;
  const std::string inc = s.start(w, "1");
  check(!s.ctl.call(MessageType::EXECUTE, target(inc, "900"), 999).ok(), "stale-epoch command rejected");
  Fields wrong = target(inc, "901");
  wrong["target_worker_boot"] = "999";
  check(!s.ctl.call(MessageType::EXECUTE, wrong).ok(), "worker-boot binding mismatch rejected");

  auto exe = s.later(MessageType::EXECUTE, target(inc, "1", {{"hold_barrier", barrier.path()}}));
  require(w.wait_line("WORKER_EXECUTING cmd=1"), "execute started");
  auto drain = s.later(MessageType::DRAIN, target(inc, "2"));
  while (s.drain_state(inc)["drain_phase"] == "NONE") ::Sleep(1);
  w.kill();  // the use is outstanding and the drain is pending
  check(!exe.get().ok(), "execute fails after worker death (use not silently completed)");
  check(!drain.get().ok(), "drain fails after worker death before cleanup acknowledgment");
  const Reply d = s.drain_state(inc);
  check(d["drain_phase"] != "DRAINED" && d["drain_phase"] != "RETIRED" && d["backend_cleanup_ack"] == "0", "DRAINED not reached without cleanup acknowledgment");
  check(d["total_active_use"] == "0", "no serving-use leak after worker death");
  check(!s.ctl.call(MessageType::DRAIN_RESULT, {{"cmd_id", "8"}, {"ok", "1"}}).ok(), "unsolicited drain acknowledgment rejected");
}

}  // namespace

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (!net::init()) return 1;
  for (void (*proof)() : {&drain_proof, &replacement_proof, &hardening_proof}) {
    try { proof(); } catch (const std::exception& e) { std::printf("FAIL: %s\n", e.what()); ++g_fail; }
  }
  net::shutdown();
  std::printf("command proof failures=%d\n", g_fail);
  return g_fail == 0 ? 0 : 1;
}
