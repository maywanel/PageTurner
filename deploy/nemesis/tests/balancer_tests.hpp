#pragma once
#include "balancer.hpp"
#include <cassert>

namespace nemesis {
    inline void balancer_tests() {
        using namespace std::chrono_literals;
        Config c{};
        c.lb.warmup_ms = 0;
        c.upstreams = {{"a", 80, 1}, {"b", 80, 3}, {"c", 80, 1, true}, {"d", 80, 1, false, true}};
        LBTime t{};
        Balancer pool(c, t, 42);
        Reservation slots[5];
        int counts[4]{};
        for (int j = 0; j < 4; ++j) {
            assert(pool.reserve(slots[j], t));
            ++counts[slots[j].index()];
        }
        assert(counts[0] == 1 && counts[1] == 3 && !pool.reserve(slots[4], t));
        slots[0].cancel(t);
        assert(pool.reserve(slots[4], t) && slots[4].index() == slots[0].index());

        // Train both nodes using their single slot, then compare each metric in isolation.
        c.upstreams = {{"a", 80, 1}, {"b", 80, 1}};
        c.lb.alpha = .2;
        c.lb.error_window_ms = 160;
        c.lb.telemetry_ttl_ms = 150;
        for (int metric = 0; metric < 3; ++metric) {
            c.lb.connection_weight = .01;
            c.lb.latency_weight = metric == 0;
            c.lb.error_weight = metric == 1;
            c.lb.cpu_weight = metric == 2;
            Balancer pair(c, t, 17);
            Reservation slow, fast, chosen;
            assert(pair.reserve(slow, t) && pair.reserve(fast, t));
            fast.finish(true, t + 1ms); // CPU unavailable
            slow.finish(metric != 1, t + 100ms, 99.);
            for (int k = 0; k < 32; ++k) {
                assert(pair.reserve(chosen, t + 101ms) && chosen.index() == fast.index());
                chosen.cancel(t + 101ms);
            }
            if (metric != 0) {
                pair.maintain(t + 300ms);
                int picks[2]{};
                for (int k = 0; k < 100; ++k) {
                    assert(pair.reserve(chosen, t + 300ms));
                    ++picks[chosen.index()];
                    chosen.cancel(t + 300ms);
                }
                assert(picks[0] > 25 && picks[1] > 25);
            }
        }

        // A 100 ms spike after a 10 ms sample yields 28 ms at alpha=.2.
        // It should still beat a peer measured at 40 ms.
        c.lb.latency_weight = 1;
        c.lb.cpu_weight = c.lb.error_weight = 0;
        Balancer smoothed(c, t, 21);
        Reservation fast, peer, spike;
        assert(smoothed.reserve(fast, t) && smoothed.reserve(peer, t));
        fast.finish(true, t + 10ms);
        assert(smoothed.reserve(spike, t + 10ms) && spike.index() == fast.index());
        peer.finish(true, t + 40ms);
        spike.finish(true, t + 110ms);
        assert(smoothed.reserve(fast, t + 110ms) && fast.index() == spike.index());
        fast.cancel(t + 110ms);

        // A quick probe must not mask recent requests. After five idle seconds it can restore traffic.
        c.lb.health_interval_ms = 5000;
        Balancer idle(c, t, 23);
        Reservation slow, other, next;
        assert(idle.reserve(slow, t) && idle.reserve(other, t));
        other.finish(true, t + 5ms);
        slow.finish(true, t + 100ms);
        idle.health_result(slow.index(), true, t + 5s, t + 4999ms);
        assert(idle.reserve(next, t + 5s) && next.index() == other.index());
        next.cancel(t + 5s);
        idle.health_result(slow.index(), false, t + 5100ms, t + 5099ms);
        assert(idle.reserve(next, t + 5100ms) && next.index() == other.index());
        next.cancel(t + 5100ms);
        idle.health_result(slow.index(), true, t + 10s, t + 9999ms);
        assert(idle.reserve(next, t + 10s) && next.index() == slow.index());

        c.upstreams.resize(1);
        c.lb.min_samples = 1;
        Balancer aging(c, t, 1);
        Reservation sample;
        assert(aging.reserve(sample, t));
        sample.finish(true, t);
        assert(aging.reserve(sample, t + 80ms));
        sample.finish(false, t + 80ms);
        assert(aging.reserve(sample, t + 81ms));
        sample.cancel(t + 81ms);
        aging.maintain(t + 160ms); // Only the later failure remains.
        assert(!aging.reserve(sample, t + 160ms));

        c.upstreams[0].max_connections = 3;
        c.lb.warmup_ms = 100;
        c.lb.min_samples = 2;
        c.lb.error_threshold = .5;
        c.lb.cooldown_ms = 20;
        c.lb.health_failures = 2;
        c.lb.recovery_successes = 2;
        Balancer single(c, t, 1);
        Reservation first, second;
        assert(single.reserve(first, t) && !single.reserve(second, t));
        first.finish(false, t);
        assert(single.reserve(first, t));
        first.finish(false, t);
        assert(!single.reserve(first, t));
        single.health_result(0, true, t + 10ms);
        single.health_result(0, true, t + 21ms);
        single.health_result(0, true, t + 22ms);
        assert(!single.reserve(first, t + 22ms)); // High rolling error rate persists.
        single.health_result(0, false, t + 180ms);
        single.health_result(0, true, t + 181ms);
        assert(!single.reserve(first, t + 181ms));
        single.health_result(0, true, t + 182ms);
        assert(single.reserve(first, t + 182ms) && !single.reserve(second, t + 182ms));
        single.maintain(t + 232ms);
        assert(single.reserve(second, t + 232ms));
        single.health_result(0, false, t + 233ms);
        first.cancel(t + 233ms);
        assert(single.reserve(first, t + 233ms));
        single.health_result(0, false, t + 234ms);
        first.cancel(t + 234ms);
        assert(!single.reserve(first, t + 234ms));
    }
}
