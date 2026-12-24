#include "coordinator/session.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <list>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "engine_residency/clock.hpp"
#include "state_file.hpp"

namespace engine_residency {

Coordinator::Coordinator(Clock& clock, std::string state_path) : runtime_(clock), state_path_(std::move(state_path)) {
  EngineDefinition def;
  seed_reference_engine(runtime_, def);
}

bool Coordinator::recover(std::string& error) {
  if (state_path_.empty()) return true;
  std::error_code ec;
  if (!std::filesystem::exists(state_path_, ec)) {
    if (ec) error = ec.message();
    return !ec;
  }
  std::ifstream in(state_path_, std::ios::binary);
  const std::string blob((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (!in) { error = "it cannot be read"; return false; }
  try {
    runtime_.load(blob);
    runtime_.advance_epoch();
  } catch (const std::exception& e) { error = e.what(); return false; }
  std::printf("coordinator: recovered durable state; advanced epoch\n");
  return true;
}

bool Coordinator::save(std::string& error) {
  std::lock_guard<std::mutex> one(save_mtx_);
  try {
    if (detail::replace_file(state_path_, runtime_.serialize())) return true;
    error = "the file cannot be replaced";
  } catch (const std::exception& e) { error = e.what(); }
  return false;
}

int Coordinator::serve(std::uint16_t port) {
  net::TcpListener listener;
  if (!listener.listen(port)) { std::printf("coordinator: cannot listen on port %u\n", static_cast<unsigned>(port)); return 3; }
  port_ = listener.port();
  std::printf("COORDINATOR_READY port=%u epoch=%llu\n", static_cast<unsigned>(port_), static_cast<unsigned long long>(runtime_.current_epoch().raw()));

  std::list<std::unique_ptr<Session>> sessions;
  std::atomic<bool> woken{false};
  int failures = 0;
  while (!stopping_ && failures < 100) {
    net::TcpSocket sock;
    const bool accepted = listener.accept(sock);
    for (auto it = sessions.begin(); it != sessions.end();) {
      if ((*it)->done) { (*it)->thread.join(); it = sessions.erase(it); } else ++it;
    }
    if (!accepted) { ++failures; std::this_thread::sleep_for(std::chrono::milliseconds(1)); continue; }
    failures = 0;
    sessions.push_back(std::make_unique<Session>(std::move(sock)));
    Session* s = sessions.back().get();
    s->thread = std::thread([this, s, &woken] {
      run_session(*s);
      s->sock->interrupt();  // the peer sees the end now
      s->done = true;
      if (stopping_ && !woken.exchange(true)) { net::TcpSocket wake; wake.connect("127.0.0.1", port_); }  // accept() returns once more
    });
  }
  const bool asked = stopping_.exchange(true);
  woken = true;
  listener.close();
  std::map<EngineIncarnationId, std::shared_ptr<WorkerLink>> links;
  { std::lock_guard<std::mutex> lk(mtx_); links = links_; }
  for (auto& kv : links) kv.second->send_shutdown();
  for (auto& s : sessions) {
    while (!s->done) { s->sock->interrupt(); std::this_thread::yield(); }
    s->thread.join();
  }
  return asked ? 0 : 4;
}

int run_coordinator(std::uint16_t port, const std::string& state_path) {
  if (!net::init()) return 2;
  int code = 1;
  {
    SteadyClock clock;
    Coordinator c(clock, state_path);
    std::string error;
    // State that cannot be used is reported, never replaced by an empty one, and
    // the epoch of this coordinator is durable before anybody acts in it.
    if (!c.recover(error)) std::printf("coordinator: refused state %s: %s\n", state_path.c_str(), error.c_str());
    else if (!state_path.empty() && !c.save(error)) std::printf("coordinator: state cannot be written: %s\n", error.c_str());
    else code = c.serve(port);
  }
  net::shutdown();
  return code;
}

}  // namespace engine_residency
