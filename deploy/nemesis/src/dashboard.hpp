#pragma once
#include "fd.hpp"
#include <filesystem>
#include <poll.h>
#include <sys/wait.h>
#include <signal.h>
#include <cstdlib>
#include <thread>
#include <chrono>
#include <cerrno>

namespace nemesis {
    // Own the optional collector process for exactly the proxy's lifetime.
    class Dashboard {
        pid_t child = -1;
    public:
        Dashboard() = default;
        Dashboard(const Dashboard&) = delete;
        Dashboard& operator=(const Dashboard&) = delete;
        ~Dashboard() {
            if (child <= 0) return;
            kill(child, SIGTERM);
            for (int i = 0; i < 100; ++i) {
                if (waitpid(child, nullptr, WNOHANG) == child) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            kill(child, SIGKILL);
            while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
        }
        void start(const std::string& port) {
            const auto script = std::filesystem::canonical("/proc/self/exe").parent_path() / "dashboard/serve.py";
            int pipes[2];
            if (pipe(pipes) < 0) throw std::runtime_error("dashboard pipe failed");
            Fd input(pipes[0]), output(pipes[1]);
            const auto fd = std::to_string(output.get());
            child = fork();
            if (child < 0) throw std::runtime_error("dashboard fork failed");
            if (child == 0) {
                input.reset();
                // Parent owns termination; terminal signals go to the proxy.
                signal(SIGINT, SIG_IGN);
                signal(SIGHUP, SIG_IGN);
                execlp("python3", "python3", script.c_str(), "--port", port.c_str(), "--ready-fd", fd.c_str(), nullptr);
                _exit(127);
            }
            output.reset();
            pollfd ready{input.get(), POLLIN, 0};
            if (poll(&ready, 1, 10000) <= 0) throw std::runtime_error("dashboard startup timed out");
            char path[108]{};
            auto length = read(input.get(), path, sizeof(path) - 1);
            if (length <= 1 || path[length - 1] != '\n')
                throw std::runtime_error("dashboard failed to start; check Python aiohttp, dashboard files and port availability");
            path[length - 1] = 0;
            if (setenv("NEMESIS_MONITOR_SOCKET", path, 1) < 0) throw std::runtime_error("cannot configure dashboard telemetry");
        }
    };
}
