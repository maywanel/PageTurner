#pragma once
#include <string>
#include <string_view>
#include <optional>
#include <stdexcept>
#include "config.hpp"

namespace nemesis {
    struct HttpError : std::runtime_error {
        int status;
        HttpError(int code, const char* message) : std::runtime_error(message), status(code) {}
    };
    struct Message {
        std::size_t header_bytes = 0, body_bytes = 0;
        std::string header;
        int status = 0;
        bool reusable = false;
        std::optional<double> cpu;
    };
    // Called only with a complete header block. Never forwards original raw headers.
    Message parse_header(const std::string& raw, bool response, const Config& config);
    bool ready_response(std::string_view header);
    std::string error_response(int status, unsigned retry_after = 0);
}
