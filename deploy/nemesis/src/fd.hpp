#pragma once
#include <unistd.h>
#include <utility>

namespace nemesis {
    class Fd {
        int fd_;
        public:
            explicit Fd(int fd = -1) : fd_(fd) {}
            ~Fd() { reset(); }
            Fd(const Fd&) = delete;
            Fd& operator=(const Fd&) = delete;
            Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
            Fd& operator=(Fd&& other) noexcept { if (this != &other) reset(std::exchange(other.fd_, -1)); return *this; }
            int get() const { return fd_; }
            void reset(int fd = -1) { if (fd_ >= 0) close(fd_); fd_ = fd; }
    };
}
