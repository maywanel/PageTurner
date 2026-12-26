#include "config.hpp"
#include <nlohmann/json.hpp>
#if NLOHMANN_JSON_VERSION_MAJOR != 3 || NLOHMANN_JSON_VERSION_MINOR != 12 || NLOHMANN_JSON_VERSION_PATCH != 0
#error "Nemesis requires nlohmann/json 3.12.0; install the pinned development headers (no automatic downloads)."
#endif
#include <fstream>
#include <filesystem>
#include <set>
#include <cmath>
#include <arpa/inet.h>

namespace nemesis {
    using nlohmann::json;
    static json read_object(const std::string& path) {
        std::ifstream file(path);
        if (!file) throw std::runtime_error("cannot open configuration: " + path);
        // A bounded input and duplicate-key rejection keep configuration unambiguous.
        std::string input;
        char ch;
        while (file.get(ch)) {
            if (input.size() == 65536) throw std::runtime_error("configuration exceeds 64 KiB");
            input += ch;
        }
        std::vector<std::set<std::string>> keys;
        auto callback = [&keys](int depth, json::parse_event_t event, json& value) {
            if (depth > 3) throw std::runtime_error("configuration nesting is too deep");
            if (event == json::parse_event_t::object_start) keys.emplace_back();
            if (event == json::parse_event_t::object_end) keys.pop_back();
            if (event == json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
                throw std::runtime_error("duplicate configuration key: " + value.get<std::string>());
            return true;
        };
        json j;
        try { j = json::parse(input, callback); }
        catch (const json::exception&) { throw std::runtime_error("invalid JSON configuration (check syntax and value types)"); }
        if (!j.is_object()) throw std::runtime_error("configuration must be a JSON object");
        return j;
    }

    static int bounded_int(const json& value, const std::string& key, int low, int high) {
        if (!value.is_number_integer() || value < low || value > high)
            throw std::runtime_error(key + " must be an integer in range");
        return value.get<int>();
    }

    static void load_lb(const std::filesystem::path& path, LBSettings& lb) {
        const auto j = read_object(path.string());
        auto remaining = j;
        auto number = [&](const char* key, double& target, double low, double high) {
            if (!j.contains(key)) return;
            const auto& v = j.at(key);
            if (!v.is_number() || !std::isfinite(v.get<double>()) || v < low || v > high)
                throw std::runtime_error(std::string(key) + " must be numeric and in range");
            target = v.get<double>();
            remaining.erase(key);
        };
        auto integer = [&](const char* key, int& target, int low, int high) {
            if (!j.contains(key)) return;
            target = bounded_int(j.at(key), key, low, high);
            remaining.erase(key);
        };
        number("connection_weight", lb.connection_weight, 0, 1);
        number("latency_weight", lb.latency_weight, 0, 1);
        number("error_weight", lb.error_weight, 0, 1);
        number("cpu_weight", lb.cpu_weight, 0, 1);
        number("alpha", lb.alpha, 0, 1);
        number("error_threshold", lb.error_threshold, 0, 1);
        number("reference_latency_ms", lb.reference_latency_ms, 0, 3600000);
        integer("error_window_ms", lb.error_window_ms, 16, 3600000);
        integer("min_samples", lb.min_samples, 1, 1000000);
        integer("cooldown_ms", lb.cooldown_ms, 1, 3600000);
        integer("health_interval_ms", lb.health_interval_ms, 1, 3600000);
        integer("health_timeout_ms", lb.health_timeout_ms, 1, 3600000);
        integer("health_failures", lb.health_failures, 1, 10000);
        integer("recovery_successes", lb.recovery_successes, 1, 10000);
        integer("warmup_ms", lb.warmup_ms, 0, 3600000);
        integer("telemetry_ttl_ms", lb.telemetry_ttl_ms, 1, 3600000);
        integer("default_max_connections", lb.default_max_connections, 1, 4096);
        if (!remaining.empty()) throw std::runtime_error("unknown LB.conf key: " + remaining.begin().key());
        if (lb.connection_weight + lb.latency_weight + lb.error_weight <= 0 ||
            lb.alpha <= 0 || lb.reference_latency_ms <= 0)
            throw std::runtime_error("LB.conf requires a positive non-CPU weight, alpha and reference_latency_ms");
    }

    Config load_config(const std::string& path) {
        auto j = read_object(path);
        std::set<std::string> expected = {"version", "listen_address", "listen_port", "max_connections", "header_limit", "body_limit", "buffer_limit", "connect_timeout_ms", "request_timeout_ms", "shutdown_timeout_ms", "rate_limit_enabled", "capacity", "refill_per_second", "max_identities", "identity_idle_seconds", "log_level"};
        if (j.contains("workers")) expected.insert("workers");
        if (j.contains("lb_config")) expected.insert("lb_config");
        if (j.contains("upstreams")) expected.insert("upstreams");
        else {
            expected.insert("upstream_host");
            expected.insert("upstream_port");
        }
        for (const auto& item : j.items()) if (!expected.count(item.key())) throw std::runtime_error("unknown configuration key: " + item.key());
        for (const auto& key : expected) if (!j.contains(key)) throw std::runtime_error("missing configuration key: " + key);
        auto integer = [&](const char* key, long long low, long long high) {
            if (!j[key].is_number_integer() || j[key] < low || j[key] > high)
                throw std::runtime_error(std::string(key) + " must be an integer in [" + std::to_string(low) + ", " + std::to_string(high) + "]");
            return j[key].get<long long>();
        };
        auto str = [&](const char* key) {
            if (!j[key].is_string()) throw std::runtime_error(std::string(key) + " must be a string");
            return j[key].get<std::string>();
        };
        auto number = [&](const char* key, double low, double high) {
            if (!j[key].is_number()) throw std::runtime_error(std::string(key) + " must be numeric");
            double value = j[key].get<double>();
            if (!std::isfinite(value) || value < low || value > high) throw std::runtime_error(std::string(key) + " is outside the supported range");
            return value;
        };
        integer("version", 1, 1);
        Config c;
        c.source_path = path;
        if (j.contains("lb_config")) load_lb(std::filesystem::path(path).parent_path() / str("lb_config"), c.lb);
        c.listen_address = str("listen_address");
        in_addr addr{};
        if (inet_pton(AF_INET, c.listen_address.c_str(), &addr) != 1) throw std::runtime_error("listen_address must be a numeric IPv4 address");
        if (j.contains("workers")) c.workers = integer("workers", 1, 16);
        c.listen_port = integer("listen_port", 1, 65535);
        auto add_endpoint = [&](const json& host, const json& port) {
            if (!host.is_string()) throw std::runtime_error("upstream_host must be a string");
            const auto name = host.get<std::string>();
            if (name.empty() || name.size() > 253 || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != std::string::npos)
                throw std::runtime_error("upstream_host must be an IPv4 address or DNS hostname");
            if (!port.is_number_integer() || port < 1 || port > 65535)
                throw std::runtime_error("upstream_port must be an integer in [1, 65535]");
            c.upstreams.push_back({name, port.get<int>(), c.lb.default_max_connections});
        };
        if (j.contains("upstreams")) {
            const auto& pool = j.at("upstreams");
            if (!pool.is_array() || pool.empty()) throw std::runtime_error("upstreams must be a nonempty array");
            std::set<std::pair<std::string, int>> unique;
            for (const auto& entry : pool) {
                if (!entry.is_object() || !entry.contains("host") || !entry.contains("port"))
                    throw std::runtime_error("each upstreams entry requires host and port");
                add_endpoint(entry.at("host"), entry.at("port"));
                auto& backend = c.upstreams.back();
                if (!unique.emplace(backend.host, backend.port).second) throw std::runtime_error("duplicate upstream");
                for (const auto& [key, value] : entry.items()) {
                    if (key == "host" || key == "port") continue;
                    if (key == "max_connections") backend.max_connections = bounded_int(value, key, 1, 4096);
                    else if (key == "readiness_path") {
                        if (!value.is_string()) throw std::runtime_error("readiness_path must be a string");
                        backend.readiness_path = value.get<std::string>();
                        const auto& path = backend.readiness_path;
                        if (path.empty() || path.front() != '/' || path.size() > 2048)
                            throw std::runtime_error("readiness_path must start with / and fit in 2048 bytes");
                        for (unsigned char ch : path) if (ch <= 32 || ch >= 127 || ch == '#')
                            throw std::runtime_error("invalid character in readiness_path");
                    } else if (key == "disabled" || key == "draining") {
                        if (!value.is_boolean()) throw std::runtime_error(key + " must be boolean");
                        (key == "disabled" ? backend.disabled : backend.draining) = value.get<bool>();
                    } else throw std::runtime_error("unknown upstream key: " + key);
                }
            }
        } else add_endpoint(j.at("upstream_host"), j.at("upstream_port"));
        c.max_connections = integer("max_connections", 1, 4096);
        c.header_limit = integer("header_limit", 1024, 65536);
        c.body_limit = integer("body_limit", 0, 67108864);
        c.buffer_limit = integer("buffer_limit", 2048, 67240960);
        if (c.buffer_limit < c.header_limit + c.body_limit + 1024) throw std::runtime_error("buffer_limit must cover header_limit + body_limit + 1024 rewrite bytes");
        c.connect_timeout_ms = integer("connect_timeout_ms", 1, 3600000);
        c.request_timeout_ms = integer("request_timeout_ms", 1, 3600000);
        c.shutdown_timeout_ms = integer("shutdown_timeout_ms", 1, 60000);
        if (!j["rate_limit_enabled"].is_boolean()) throw std::runtime_error("rate_limit_enabled must be boolean");
        c.rate_limit_enabled = j["rate_limit_enabled"].get<bool>();
        c.capacity = number("capacity", 1, 1000000);
        c.refill_per_second = number("refill_per_second", 0.001, 1000000);
        c.max_identities = integer("max_identities", 1, 1000000);
        c.identity_idle_seconds = integer("identity_idle_seconds", 1, 1000000000);
        if (c.identity_idle_seconds < c.capacity / c.refill_per_second) throw std::runtime_error("identity_idle_seconds must be at least capacity / refill_per_second");
        c.log_level = str("log_level");
        if (c.log_level != "error" && c.log_level != "info" && c.log_level != "debug") throw std::runtime_error("log_level must be error, info, or debug");
        return c;
    }
}
