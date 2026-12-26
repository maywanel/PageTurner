#include "config.hpp"
#include "proxy.hpp"
#include "dashboard.hpp"
#include <charconv>
#include <iostream>

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--help") {
        std::cout << "Nemesis foundation (limited HTTP/1 proxy)\nUsage:\n  nemesis --config <path> [--dashboard <port>]\n  nemesis --check-config <path>\n  nemesis --help\n";
        return 0;
    }
    if ((argc != 3 && argc != 5) || (std::string(argv[1]) != "--config" && std::string(argv[1]) != "--check-config") ||
        (argc == 5 && (std::string(argv[1]) != "--config" || std::string(argv[3]) != "--dashboard"))) {
        std::cerr << "Usage: nemesis --config <path> [--dashboard <port>] | --check-config <path> | --help\n";
        return 2;
    }
    try {
        if (argc == 5) {
            int port = 0;
            std::string value = argv[4];
            auto result = std::from_chars(value.data(), value.data() + value.size(), port);
            if (result.ec != std::errc{} || result.ptr != value.data() + value.size() || port < 1 || port > 65535)
                throw std::runtime_error("dashboard port must be an integer from 1 to 65535");
        }
        auto c = nemesis::load_config(argv[2]);
        if (std::string(argv[1]) == "--check-config") { std::cout << "Configuration valid (schema version 1)\n"; return 0; }
        nemesis::Dashboard dashboard;
        if (argc == 5) dashboard.start(argv[4]);
        nemesis::run_proxy(c);
    } catch (const std::exception& e) { std::cerr << "nemesis error: " << e.what() << '\n'; return 1; }
}
