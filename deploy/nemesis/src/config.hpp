#pragma once
#include <string>
#include <vector>
#include <cstddef>

namespace nemesis {
    struct LBSettings {
        double connection_weight = .4, latency_weight = .3, error_weight = .2, cpu_weight = .1;
        double alpha = .2, reference_latency_ms = 100, error_threshold = .5;
        int error_window_ms = 10000, min_samples = 5, cooldown_ms = 5000;
        int health_interval_ms = 2000, health_timeout_ms = 500, health_failures = 2, recovery_successes = 2;
        int warmup_ms = 5000, telemetry_ttl_ms = 10000, default_max_connections = 128;
    };
    struct Endpoint {
        std::string host;
        int port;
        int max_connections = 128;
        bool disabled = false, draining = false;
        std::string readiness_path{};
    };
    struct Config {
        std::string listen_address, log_level, source_path;
        LBSettings lb;
        int listen_port;
        int workers = 1;
        std::vector<Endpoint> upstreams;
        std::size_t max_connections, header_limit, body_limit, buffer_limit, max_identities;
        int connect_timeout_ms, request_timeout_ms, shutdown_timeout_ms, identity_idle_seconds;
        bool rate_limit_enabled;
        double capacity, refill_per_second;
    };
    Config load_config(const std::string& path);
}
