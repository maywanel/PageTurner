#pragma once
#include <iostream>
#include <string>

namespace nemesis {
    class Log {
        std::string level_;
        public:
            explicit Log(std::string level) : level_(std::move(level)) {}
            void info(const char* event) const { if (level_ != "error") std::cerr << "nemesis info: " << event << '\n'; }
            void error(const char* event) const { std::cerr << "nemesis error: " << event << '\n'; }
    };
}
