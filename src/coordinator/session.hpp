#ifndef ENGINE_RESIDENCY_SESSION_HPP
#define ENGINE_RESIDENCY_SESSION_HPP

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "engine_residency/net.hpp"
#include "engine_residency/runtime.hpp"

namespace engine_residency {

using Fields = std::map<std::string, std::string>;

// ---------------------------------------------------------------------------
// WorkerLink
//
// The connection of a worker that has signalled COMMAND_READY. Its session
// thread is the only reader; controller threads issue commands. Commands take
// turns in the order they came, one in flight, and a turn lasts until the
// command's serving use is closed. A queued DRAIN therefore reaches the worker
// only after an EXECUTE before it has completed, so physical cleanup never
// precedes use closure.
//
// The runtime lock is never held across a network or backend wait.
// ---------------------------------------------------------------------------
class WorkerLink {
 public:
  WorkerLink(std::shared_ptr<net::TcpSocket> sock, WorkerId w, WorkerBootId b, EngineIncarnationId inc)
      : sock_(std::move(sock)), worker_id_(w), worker_boot_(b), inc_(inc) {}

  WorkerId worker_id() const { return worker_id_; }
  WorkerBootId worker_boot() const { return worker_boot_; }
  EngineIncarnationId incarnation() const { return inc_; }

  // A command's turn. False when the worker is gone or too many commands wait.
  class Turn {
   public:
    explicit Turn(WorkerLink& link);
    ~Turn();
    Turn(const Turn&) = delete;
    Turn& operator=(const Turn&) = delete;
    explicit operator bool() const { return taken_; }
   private:
    WorkerLink& link_;
    bool taken_{false};
  };

  // Sends a command and returns the fields of its answer, which must be of the
  // given type and carry the command's identity. Nothing when the worker ends or
  // answers anything else; it is cut off then.
  std::optional<Fields> exchange(const ProtocolMessage& command, MessageType answer, std::uint64_t command_id);

  void read_answers();  // session thread: until the connection ends
  void end();           // no command succeeds any more
  void interrupt() { sock_->interrupt(); }
  void send_shutdown();

 private:
  static constexpr std::size_t kMaxWaiting = 64;
  const std::shared_ptr<net::TcpSocket> sock_;
  const WorkerId worker_id_;
  const WorkerBootId worker_boot_;
  const EngineIncarnationId inc_;
  std::mutex mtx_;
  std::condition_variable changed_;
  bool gone_{false};
  bool awaited_{false};
  std::optional<ProtocolMessage> answer_;
  std::uint64_t next_turn_{0}, current_turn_{0};
};

struct Session {
  explicit Session(net::TcpSocket s) : sock(std::make_shared<net::TcpSocket>(std::move(s))) {}
  const std::shared_ptr<net::TcpSocket> sock;
  std::atomic<bool> done{false};
  std::thread thread;
  // The incarnation whose worker this connection is, and the uses it acquired.
  // Touched by the session's own thread only.
  EngineIncarnationId incarnation;
  WorkerId worker;
  WorkerBootId boot;
  std::map<std::uint64_t, ServingUseToken> uses;
};

class Coordinator {
 public:
  Coordinator(Clock& clock, std::string state_path);
  // Loads the state file, if there is one. A file that cannot be used is an error.
  bool recover(std::string& error);
  bool save(std::string& error);
  // Serves until SHUTDOWN.
  int serve(std::uint16_t port);

 private:
  void run_session(Session& s);
  // Handles one request; the answer goes back on the same connection.
  ProtocolMessage handle(Session& s, const ProtocolMessage& m, const Fields& f);
  ProtocolMessage register_worker(Session& s, const Fields& f);
  ProtocolMessage publish(Session& s, const Fields& f);
  ProtocolMessage prepare(Session& s);
  ProtocolMessage activate(Session& s, const Fields& f);
  ProtocolMessage acquire(Session& s, const Fields& f);
  ProtocolMessage release(Session& s, const Fields& f);
  ProtocolMessage replace(const Fields& f);
  ProtocolMessage execute(const ProtocolMessage& m, const Fields& f);
  ProtocolMessage drain(Session& s, const ProtocolMessage& m, const Fields& f);
  ProtocolMessage command_ready(Session& s);
  void end_session(Session& s);
  void check_current(std::uint32_t epoch, std::uint32_t authority) const;
  void require_admitting(EngineIncarnationId id) const;
  std::shared_ptr<WorkerLink> link_of(EngineIncarnationId target, std::uint64_t boot);
  void save_if_configured();

  EngineResidency runtime_;
  const std::string state_path_;
  std::uint16_t port_{0};
  std::atomic<bool> stopping_{false};
  std::mutex save_mtx_;  // an older state never replaces a newer one
  std::mutex mtx_;       // links_ and owners_
  std::map<EngineIncarnationId, std::shared_ptr<WorkerLink>> links_;
  std::map<EngineIncarnationId, Session*> owners_;  // the connection each live worker has now
};

ReadinessProfileId seed_reference_engine(EngineResidency& rt, EngineDefinition& out_def);

// Runs the reference coordinator until SHUTDOWN; returns its exit code.
int run_coordinator(std::uint16_t port, const std::string& state_path = "");

}  // namespace engine_residency

#endif  // ENGINE_RESIDENCY_SESSION_HPP
