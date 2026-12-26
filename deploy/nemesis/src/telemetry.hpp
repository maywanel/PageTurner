#pragma once
#include "balancer.hpp"
#include "fd.hpp"
#include <sys/un.h>

namespace nemesis {
    class Telemetry {
        Fd socket_;
        sockaddr_un destination{};
        LBTime next{};
        LBTime start = LBClock::now();
    public:
        Telemetry();
        void publish(const Config&, const Balancer&, uint64_t denied, LBTime);
    };
}
