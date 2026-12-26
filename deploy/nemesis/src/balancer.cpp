#include "balancer.hpp"
#include <algorithm>
#include <cassert>
#include <cmath>

namespace nemesis {
    using Millis = std::chrono::milliseconds;
    Reservation::~Reservation() { if (owner) cancel(LBClock::now()); }
    void Reservation::cancel(LBTime t) { if (owner) owner->release(*this, t, {}, {}); }
    void Reservation::finish(bool success, LBTime t, std::optional<double> cpu) {
        if (owner) owner->release(*this, t, success, cpu);
    }

    Balancer::Balancer(const Config& config, LBTime start, std::uint64_t seed)
        : settings(config.lb), nodes(config.upstreams.size()), random(seed) {
        eligible.reserve(nodes.size());
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            auto& n = nodes[i];
            const auto& endpoint = config.upstreams[i];
            n.capacity = endpoint.max_connections;
            n.admin_off = endpoint.disabled || endpoint.draining;
            n.open = !endpoint.readiness_path.empty();
            n.retry_after = start;
            n.warming = start;
            expire(n, start);
            refresh(i, start);
        }
    }

    void Balancer::expire(Node& n, LBTime t) {
        auto ms = std::chrono::duration_cast<Millis>(t.time_since_epoch()).count();
        auto epoch = ms * 16 / settings.error_window_ms;
        if (epoch <= n.epoch) return; // Worker completions can arrive out of timestamp order.
        if (epoch - n.epoch >= 16) {
            n.window = {};
            n.recent = {};
        } else {
            for (auto step = n.epoch + 1; step <= epoch; ++step) {
                auto& old = n.window[step % 16];
                n.recent.total -= old.total;
                n.recent.failed -= old.failed;
                old = {};
            }
        }
        n.epoch = epoch;
    }

    void Balancer::refresh(std::size_t i, LBTime t) {
        auto& n = nodes[i];
        int limit = n.capacity;
        if (settings.warmup_ms > 0) {
            auto age = std::chrono::duration_cast<Millis>(t - n.warming).count();
            if (age < settings.warmup_ms)
                limit = 1 + (n.capacity - 1) * age / settings.warmup_ms;
        }
        bool available = !n.admin_off && !n.open && n.active < limit;
        if (available && n.position == SIZE_MAX) {
            n.position = eligible.size();
            eligible.push_back(i);
        } else if (!available && n.position != SIZE_MAX) {
            eligible[n.position] = eligible.back();
            nodes[eligible.back()].position = n.position;
            eligible.pop_back();
            n.position = SIZE_MAX;
        }
    }

    double Balancer::score(const Node& n, LBTime t) const {
        double weights = settings.connection_weight + settings.latency_weight + settings.error_weight;
        double error = n.recent.total ? double(n.recent.failed) / n.recent.total : 0;
        double sum = settings.connection_weight * n.active / n.capacity
                   + settings.latency_weight * std::min(n.latency.value_or(0) / settings.reference_latency_ms, 1.0)
                   + settings.error_weight * error;
        if (n.cpu && t < n.cpu_expires) {
            weights += settings.cpu_weight;
            sum += settings.cpu_weight * (*n.cpu / 100);
        }
        return sum / weights;
    }

    std::size_t Balancer::power_of_two(LBTime t) {
        auto pick = [&](std::size_t count) {
            return std::uniform_int_distribution<std::size_t>(0, count - 1)(random);
        };
        std::size_t i = eligible.front();
        if (eligible.size() > 1) {
            auto a = pick(eligible.size());
            auto b = pick(eligible.size() - 1);
            if (b >= a) ++b;
            i = eligible[a];
            auto j = eligible[b];
            // The ordered pair is uniformly random, so the first wins ties fairly.
            if (score(nodes[j], t) < score(nodes[i], t)) i = j;
        }
        return i;
    }

    bool Balancer::reserve(Reservation& r, LBTime t) {
        std::lock_guard lock(mutex);
        assert(!r.owner);
        if (eligible.empty()) return false;
#ifdef NEMESIS_BENCHMARK
        auto i = benchmark_choice(t);
#else
        auto i = power_of_two(t);
#endif
        ++nodes[i].active;
        refresh(i, t);
        r.owner = this;
        r.node = i;
        r.started = t;
        return true;
    }

    bool Balancer::excessive_errors(const Node& n) const {
        return n.recent.total >= static_cast<unsigned>(settings.min_samples) &&
               double(n.recent.failed) / n.recent.total > settings.error_threshold;
    }

    void Balancer::set_admin_off(std::size_t i, bool off, LBTime t) {
        std::lock_guard lock(mutex);
        auto& n = nodes[i];
        if (n.admin_off == off) return;
        n.admin_off = off;
        if (!off) {
            n.warming = t;
            n.latency.reset();
            n.cpu.reset();
            // Prove reachability before re-admitting a previously disabled node.
            trip(n, t);
        }
        refresh(i, t);
    }

    void Balancer::trip(Node& n, LBTime t) {
        if (!n.open) {
            n.open = true;
            n.retry_after = t + Millis(settings.cooldown_ms);
        }
        n.passed_probes = 0;
    }

    void Balancer::release(Reservation& r, LBTime t, std::optional<bool> success, std::optional<double> cpu) {
        std::lock_guard lock(mutex);
        auto& n = nodes[r.node];
        r.owner = nullptr;
        --n.active;
        if (success.has_value()) {
            expire(n, t);
            auto& bucket = n.window[n.epoch % 16];
            ++n.lifetime.total;
            if (!*success) ++n.lifetime.failed;
            ++bucket.total;
            ++n.recent.total;
            if (!*success) { ++bucket.failed; ++n.recent.failed; }
            n.last_response = std::max(n.last_response, t);
            double latency = std::chrono::duration<double, std::milli>(t - r.started).count();
            double previous = n.latency.value_or(latency);
            n.latency = previous + settings.alpha * (latency - previous);
            if (cpu && std::isfinite(*cpu) && *cpu >= 0 && *cpu <= 100) {
                n.cpu = cpu;
                n.cpu_expires = t + Millis(settings.telemetry_ttl_ms);
            }
            if (excessive_errors(n)) trip(n, t);
        }
        refresh(r.node, t);
    }

    void Balancer::health_result(std::size_t i, bool healthy, LBTime t, std::optional<LBTime> http_start) {
        std::lock_guard lock(mutex);
        auto& n = nodes[i];
        expire(n, t);
        if (!n.open && excessive_errors(n)) trip(n, t);
        if (!healthy) {
            n.passed_probes = 0;
            if (n.failed_probes < settings.health_failures) ++n.failed_probes;
            if (n.failed_probes == settings.health_failures) trip(n, t);
        } else {
            n.failed_probes = 0;
            // Only replace stale latency when an idle replica answers an HTTP probe.
            if (http_start && !n.open && !n.active && t - n.last_response >= Millis(settings.health_interval_ms))
                n.latency = std::chrono::duration<double, std::milli>(t - *http_start).count();
            if (n.open && t >= n.retry_after && ++n.passed_probes >= settings.recovery_successes) {
                bool excessive = excessive_errors(n);
                if (!excessive) {
                    n.open = false;
                    n.warming = t;
                    n.latency.reset();
                    n.cpu.reset();
                }
                n.passed_probes = excessive ? settings.recovery_successes - 1 : 0;
            }
        }
        refresh(i, t);
    }

    void Balancer::maintain(LBTime t) {
        std::lock_guard lock(mutex);
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            auto& n = nodes[i];
            expire(n, t);
            // Expiring successes can raise the error rate even without new traffic.
            if (!n.open && excessive_errors(n)) trip(n, t);
            refresh(i, t);
        }
    }
}
