#pragma once
#include <chrono>
#include <functional>
#include <unordered_map>
#include <string>
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace nemesis {
    class TokenBucket {
        public:
            using Time = std::chrono::steady_clock::time_point;
            using Clock = std::function<Time()>;
            struct Decision { bool allowed; unsigned retry_after; bool table_full; };
            TokenBucket(double capacity, double refill, std::size_t limit, double idle,
                        Clock clock = [] { return std::chrono::steady_clock::now(); })
                : capacity_(capacity), refill_(refill), limit_(limit), idle_(idle), clock_(clock), next_cleanup_(clock_()) {
                if (!std::isfinite(capacity) || !std::isfinite(refill) || !std::isfinite(idle) || capacity < 1 || refill <= 0 || !limit || idle < capacity / refill)
                    throw std::invalid_argument("invalid token bucket settings");
            }
            void cleanup() {
                const auto now = clock_();
                if (now < next_cleanup_) return;
                for (auto it = entries_.begin(); it != entries_.end();) {
                    if (std::chrono::duration<double>(now - it->second.last).count() >= idle_) it = entries_.erase(it);
                    else ++it;
                }
                next_cleanup_ = now + std::chrono::seconds(1);
            }
            Decision acquire(const std::string& identity) {
                cleanup();
                const auto now = clock_();
                auto it = entries_.find(identity);
                if (it == entries_.end()) {
                    if (entries_.size() >= limit_) return {false, 1, true};
                    it = entries_.emplace(identity, Entry{capacity_, now}).first;
                }
                auto& e = it->second;
                e.tokens = std::min(capacity_, e.tokens + std::max(0.0, std::chrono::duration<double>(now - e.last).count()) * refill_);
                e.last = now;
                if (e.tokens < 1) return {false, static_cast<unsigned>(std::ceil((1 - e.tokens) / refill_)), false};
                e.tokens -= 1;
                return {true, 0, false};
            }
            std::size_t size() const { return entries_.size(); }
        private:
            struct Entry { double tokens; Time last; };
            double capacity_, refill_;
            std::size_t limit_;
            double idle_;
            Clock clock_;
            Time next_cleanup_;
            std::unordered_map<std::string, Entry> entries_;
    };
}
