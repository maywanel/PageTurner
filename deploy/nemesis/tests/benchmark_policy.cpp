// Linked only by make benchmark. Admission, capacity accounting, health checks
// and the rest of the proxy are identical for all three measurements.
#include "balancer.hpp"
#include <cstdlib>
#include <iostream>
#include <string>

namespace nemesis {
    std::size_t Balancer::benchmark_choice(LBTime t) {
        enum class Policy { adaptive, round_robin, least_connections };
        struct Run {
            Policy policy = Policy::adaptive;
            std::size_t cursor = 0, calls = 0;
            std::chrono::nanoseconds elapsed{};
            Run() {
                const char* env = std::getenv("NEMESIS_BENCH_POLICY");
                std::string name = env ? env : "";
                if (name == "rr") policy = Policy::round_robin;
                else if (name == "lc") policy = Policy::least_connections;
                else if (name != "p2c") throw std::runtime_error("unknown benchmark policy");
            }
            ~Run() { if (calls) std::cerr << "selection_ns " << elapsed.count() / calls << '\n'; }
        };
        static Run run;
        auto start = LBClock::now();
        std::size_t i;
        if (run.policy == Policy::adaptive) i = power_of_two(t);
        else {
            i = eligible[run.cursor++ % eligible.size()];
            if (run.policy == Policy::least_connections) {
                for (auto j : eligible) if (nodes[j].active < nodes[i].active) i = j;
            }
        }
        run.elapsed += LBClock::now() - start;
        ++run.calls;
        return i;
    }
}
