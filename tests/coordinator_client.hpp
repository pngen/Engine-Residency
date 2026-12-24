#ifndef ENGINE_RESIDENCY_COORDINATOR_CLIENT_HPP
#define ENGINE_RESIDENCY_COORDINATOR_CLIENT_HPP
// A connection to the reference coordinator for tests: as a controller, or as a
// worker whose evidence and answers the test decides.
#include "engine_residency/components.hpp"
#include "engine_residency/net.hpp"
#include "engine_residency/protocol.hpp"

#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>

namespace er_proc {
using namespace engine_residency;
using Fields = std::map<std::string, std::string>;

struct Reply {
    MessageType type{MessageType::ERROR};
    Fields fields;
    bool ok() const { return type != MessageType::ERROR; }
    std::string operator[](const std::string& key) const { return detail::get(fields, key, ""); }
};

class Client {
public:
    bool connect(int port) { return sock_.connect("127.0.0.1", static_cast<std::uint16_t>(port)); }
    void close() { sock_.close(); }
    bool send(MessageType t, const Fields& f, std::uint32_t epoch = 0) {
        ProtocolMessage m;
        m.type = t; m.epoch = epoch; m.payload = detail::make_payload(f);
        return sock_.send_frame(m);
    }
    Reply receive() {
        ProtocolMessage m;
        if (!sock_.recv_frame(m)) throw std::runtime_error("the coordinator ended the connection");
        return {m.type, detail::parse_payload(m.payload)};
    }
    Reply call(MessageType t, const Fields& f = {}, std::uint32_t epoch = 0) {
        if (!send(t, f, epoch)) throw std::runtime_error("the coordinator is gone");
        return receive();
    }
    // --- as a worker
    Reply enroll(const std::string& worker, const std::string& boot) {
        const Reply r = call(MessageType::REGISTER, {{"worker_id", worker}, {"worker_boot", boot}, {"source_id", "1"}, {"source_boot", boot}, {"pid", "100"}, {"label", "test"}});
        if (r.ok()) incarnation = r["incarnation_id"];
        return r;
    }
    Reply publish(ComponentCategory c, ComponentState s, const std::string& subject, Fields f = {}) {
        f["category"] = std::to_string(static_cast<int>(c)); f["state"] = std::to_string(static_cast<int>(s)); f["subject"] = subject;
        return call(MessageType::PUBLISH_COMPONENT, f);
    }
    // Everything the reference profile asks for.
    bool publish_all() {
        using C = ComponentCategory; using S = ComponentState;
        return publish(C::BACKEND, S::VERIFIED, "backend-reference").ok() && publish(C::DEVICE_CONTEXT, S::BOUND, "device-context-0").ok() &&
               publish(C::MODEL, S::VERIFIED, "reference-model", {{"model_gen", "1"}, {"compat", "ref/v1"}}).ok() &&
               publish(C::KV_CAPACITY, S::BOUND, "kv-main", {{"kv_gen", "1"}}).ok() &&
               publish(C::KERNEL, S::VERIFIED, "er-reference-kernel", {{"kernel_gen", "1"}, {"compat", "ref/v1"}}).ok() &&
               publish(C::GRAPH, S::VERIFIED, "er-reference-graph", {{"graph_gen", "1"}}).ok() && publish(C::WARMUP, S::VERIFIED, "warmup").ok();
    }
    // Answers one command that the test has provoked.
    void answer(MessageType t, Fields f) {
        const Reply cmd = receive();
        if (f.count("cmd_id") == 0) f["cmd_id"] = cmd["cmd_id"];
        send(t, f);
    }
    std::string incarnation;

private:
    net::TcpSocket sock_;
};

}  // namespace er_proc

#endif  // ENGINE_RESIDENCY_COORDINATOR_CLIENT_HPP
