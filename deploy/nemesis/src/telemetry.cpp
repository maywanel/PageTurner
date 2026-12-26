#include "telemetry.hpp"
#include <nlohmann/json.hpp>
#include <sys/socket.h>
#include <cstdlib>
#include <cstring>

namespace nemesis {
    Telemetry::Telemetry() {
        const char* path = std::getenv("NEMESIS_MONITOR_SOCKET");
        if (!path || !*path) return;
        if (std::strlen(path) >= sizeof(destination.sun_path)) throw std::runtime_error("monitor socket path too long");
        destination.sun_family = AF_UNIX;
        std::strcpy(destination.sun_path, path);
        socket_.reset(socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        if (socket_.get() < 0) throw std::runtime_error("cannot create telemetry socket");
    }

    void Telemetry::publish(const Config& c, const Balancer& pool, uint64_t denied, LBTime t) {
        if (socket_.get() < 0 || t < next) return;
        using namespace std::chrono;
        next = t + seconds(1);
        std::lock_guard lock(pool.mutex);
        const auto& policy = c.lb;
        nlohmann::json sample = {
            {"instance", std::to_string(getpid()) + "-" + std::to_string(start.time_since_epoch().count())},
            {"time", duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count()},
            {"uptime", duration_cast<milliseconds>(t - start).count()},
            {"eligible", pool.eligible.size()}, {"size", pool.nodes.size()}, {"denied", denied},
            {"weights", {policy.connection_weight, policy.latency_weight, policy.error_weight, policy.cpu_weight}},
            {"alpha", policy.alpha}, {"reference", policy.reference_latency_ms}, {"window", policy.error_window_ms},
            {"cooldown", policy.cooldown_ms}, {"nodes", nlohmann::json::array()}
        };
        uint64_t total = 0, failed = 0, active = 0;
        for (std::size_t i = 0; i < pool.nodes.size(); ++i) {
            const auto& n = pool.nodes[i];
            total += n.lifetime.total;
            failed += n.lifetime.failed;
            active += n.active;
            if (i >= 64) continue; // Bound datagram size independently of configured pool size.
            sample["nodes"].push_back({
                {"endpoint", c.upstreams[i].host + ":" + std::to_string(c.upstreams[i].port)},
                {"state", n.admin_off ? "Offline" : n.open ? "Circuit open" : n.position == SIZE_MAX ? "At capacity" : "Eligible"},
                {"active", n.active}, {"capacity", n.capacity}, {"total", n.lifetime.total}, {"failed", n.lifetime.failed},
                {"latency", n.latency ? nlohmann::json(*n.latency) : nlohmann::json(nullptr)}
            });
        }
        sample["total"] = total;
        sample["failed"] = failed;
        sample["active"] = active;
        const auto bytes = sample.dump();
        // Observers may be absent or slow. Never stall forwarding to deliver a sample.
        sendto(socket_.get(), bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_NOSIGNAL,
               reinterpret_cast<const sockaddr*>(&destination), sizeof(destination));
    }
}
