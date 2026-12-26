#pragma once
#include "config.hpp"
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <random>
#include <mutex>

namespace nemesis {
    using LBClock = std::chrono::steady_clock;
    using LBTime = LBClock::time_point;
    class Balancer;

    // Embedded in an exchange. Abandoning an exchange releases its slot without
    // counting a client cancellation as a backend error.
    class Reservation {
        friend class Balancer;
        Balancer* owner = nullptr;
        std::size_t node = 0;
        LBTime started{};
    public:
        Reservation() = default;
        Reservation(const Reservation&) = delete;
        Reservation& operator=(const Reservation&) = delete;
        ~Reservation();
        std::size_t index() const { return node; }
        void finish(bool success, LBTime time, std::optional<double> cpu = {});
        void cancel(LBTime time);
    };

    class Balancer {
        friend class Reservation;
        friend class Telemetry;
        struct Counts { std::uint64_t total = 0, failed = 0; };
        struct Node {
            int active = 0, capacity = 0, failed_probes = 0, passed_probes = 0;
            bool admin_off = false, open = false;
            std::size_t position = SIZE_MAX;
            LBTime warming{}, retry_after{}, cpu_expires{}, last_response{};
            std::optional<double> latency;
            std::optional<double> cpu;
            // Fixed storage and bounded expiration work independent of request volume.
            std::array<Counts, 16> window{};
            std::int64_t epoch = 0;
            Counts recent, lifetime;
        };
        mutable std::mutex mutex;
        LBSettings settings;
        std::vector<Node> nodes;
        std::vector<std::size_t> eligible;
        std::mt19937_64 random;
        std::size_t power_of_two(LBTime t);
#ifdef NEMESIS_BENCHMARK
        std::size_t benchmark_choice(LBTime t);
#endif
        void expire(Node& n, LBTime t);
        void refresh(std::size_t i, LBTime t);
        void trip(Node& n, LBTime t);
        bool excessive_errors(const Node& n) const;
        double score(const Node& n, LBTime t) const;
        void release(Reservation& r, LBTime t, std::optional<bool> success, std::optional<double> cpu);
    public:
        Balancer(const Config& config, LBTime start, std::uint64_t seed);
        Balancer(const Balancer&) = delete;
        Balancer& operator=(const Balancer&) = delete;
        bool reserve(Reservation& r, LBTime t);
        void health_result(std::size_t i, bool healthy, LBTime t, std::optional<LBTime> http_start = {});
        bool admin_off(std::size_t i) const { return nodes[i].admin_off; }
        void set_admin_off(std::size_t i, bool off, LBTime t);
        void maintain(LBTime t);
    };
}
