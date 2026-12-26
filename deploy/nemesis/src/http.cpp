#include "http.hpp"
#include <charconv>
#include <vector>
#include <set>
#include <algorithm>

namespace nemesis {
    namespace {
        bool token(unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || std::string("!#$%&'*+-.^_`|~").find(c) != std::string::npos;
        }
        bool valid_host(const std::string& value) {
            if (value.empty()) return false;
            const auto colon = value.find(':');
            const auto hostname = value.substr(0, colon);
            if (hostname.empty() || hostname.size() > 253 || hostname.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != std::string::npos) return false;
            if (colon == std::string::npos) return true;
            const auto port = value.substr(colon + 1);
            if (port.empty() || port.size() > 5) return false;
            unsigned n = 0;
            for (unsigned char ch : port) {
                if (ch < '0' || ch > '9') return false;
                n = n * 10 + ch - '0';
            }
            return n > 0 && n <= 65535;
        }
        std::string lower(std::string s) { for (char& c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A'; return s; }
        std::string trim(const std::string& s) {
            auto a = s.find_first_not_of(" \t");
            return a == std::string::npos ? "" : s.substr(a, s.find_last_not_of(" \t") - a + 1);
        }
    }
    static int response_status(std::string_view line) {
        if (line.size() < 13 || (line.substr(0, 9) != "HTTP/1.1 " && line.substr(0, 9) != "HTTP/1.0 ") || line[12] != ' ') return 0;
        int status = 0;
        for (int i = 9; i < 12; ++i) {
            if (line[i] < '0' || line[i] > '9') return 0;
            status = status * 10 + line[i] - '0';
        }
        return status;
    }

    bool ready_response(std::string_view header) {
        auto end = header.find("\r\n");
        if (end == header.npos) return false;
        int status = response_status(header.substr(0, end));
        if (status < 200 || status >= 300) return false;
        for (unsigned char ch : header.substr(0, end)) if ((ch < 32 && ch != '\t') || ch == 127) return false;
        header.remove_prefix(end + 2);
        while ((end = header.find("\r\n")) != header.npos) {
            if (!end) return true;
            auto line = header.substr(0, end);
            auto colon = line.find(':');
            if (!colon || colon == line.npos) return false;
            for (unsigned char ch : line.substr(0, colon)) if (!token(ch)) return false;
            for (unsigned char ch : line.substr(colon + 1)) if ((ch < 32 && ch != '\t') || ch == 127) return false;
            header.remove_prefix(end + 2);
        }
        return false;
    }

    Message parse_header(const std::string& raw, bool response, const Config& c) {
        const int bad = response ? 502 : 400;
        auto fail = [&] { throw HttpError(bad, "unsupported or malformed HTTP framing"); };
        Message m;
        auto end = raw.find("\r\n\r\n");
        if (end == std::string::npos) { fail(); }
        m.header_bytes = end + 4;
        if (m.header_bytes > c.header_limit) throw HttpError(response ? 502 : 431, "header limit exceeded");
        std::vector<std::string> lines;
        for (std::size_t pos = 0; pos < end + 2;) {
            auto next = raw.find("\r\n", pos);
            lines.push_back(raw.substr(pos, next - pos));
            pos = next + 2;
        }
        for (const auto& line : lines) for (unsigned char ch : line) if ((ch < 32 && ch != '\t') || ch == 127) fail();
        const auto& first = lines.at(0);
        int status = 0;
        if (response) {
            m.status = status = response_status(first);
            if (status < 200 || status > 599) fail(); // No interim responses or upgrades.
        } else {
            auto a = first.find(' '), b = first.find(' ', a == std::string::npos ? 0 : a + 1);
            if (a == std::string::npos || b == std::string::npos || first.substr(b + 1) != "HTTP/1.1") fail();
            auto method = first.substr(0, a), target = first.substr(a + 1, b - a - 1);
            const std::set<std::string> methods = {"GET", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"};
            if (!methods.count(method)) throw HttpError(501, "unsupported method");
            if (target.empty() || target[0] != '/' || target.find('#') != std::string::npos) fail();
            for (unsigned char ch : target) if (ch <= 32 || ch >= 127) fail();
        }
        std::vector<std::pair<std::string, std::string>> headers;
        std::set<std::string> hop = {"connection", "keep-alive", "proxy-connection", "proxy-authenticate", "proxy-authorization", "te", "trailer", "transfer-encoding", "upgrade"};
        bool length = false, host = false, seen_cpu = false;
        for (std::size_t i = 1; i < lines.size(); ++i) {
            const auto& line = lines[i];
            auto colon = line.find(':');
            if (colon == 0 || colon == std::string::npos) fail();
            std::string name = lower(line.substr(0, colon)), value = trim(line.substr(colon + 1));
            for (unsigned char ch : name) if (!token(ch)) fail();
            if (name == "x-nemesis-cpu-percent") {
                if (response) {
                    double cpu = 0;
                    auto end = value.data() + value.size();
                    auto parsed = std::from_chars(value.data(), end, cpu);
                    if (!seen_cpu && parsed.ec == std::errc{} && parsed.ptr == end && cpu >= 0 && cpu <= 100)
                        m.cpu = cpu;
                    else m.cpu.reset();
                    seen_cpu = true;
                }
                continue;
            }
            if (name == "transfer-encoding")
                throw HttpError(bad, "unsupported Transfer-Encoding");
            if (name == "upgrade" || name == "trailer") fail();
            if (!response && name == "expect") throw HttpError(417, "Expect is unsupported");
            if (name == "content-length") {
                if (length || value.empty()) fail();
                length = true;
                std::size_t n = 0;
                for (unsigned char ch : value) {
                    if (ch < '0' || ch > '9') fail();
                    if (n > c.body_limit / 10 || (n == c.body_limit / 10 && static_cast<unsigned>(ch - '0') > c.body_limit % 10))
                        throw HttpError(response ? 502 : 413, "body limit exceeded");
                    n = n * 10 + ch - '0';
                }
                m.body_bytes = n;
            }
            if (name == "host") {
                if (host || !valid_host(value)) fail();
                host = true;
            }
            if (name == "connection") {
                std::size_t pos = 0;
                do {
                    auto comma = value.find(',', pos);
                    auto field = lower(trim(value.substr(pos, comma == std::string::npos ? comma : comma - pos)));
                    if (field.empty()) fail();
                    for (unsigned char ch : field) if (!token(ch)) fail();
                    if (field == "host" || field == "content-length" || field == "transfer-encoding") fail();
                    hop.insert(field);
                    if (comma == std::string::npos) break;
                    pos = comma + 1;
                } while (true);
            }
            headers.emplace_back(name, value);
        }
        if (!response && !host) fail();
        if (response) {
            m.reusable = first.compare(0, 8, "HTTP/1.1") == 0 && !hop.count("close");
            if (status == 204 && length) fail();
            if (status == 204 || status == 304) m.body_bytes = 0;
            else if (!length) throw HttpError(bad, "missing response Content-Length");
        }
        m.header = (response ? "HTTP/1.1" + first.substr(8) : first) + "\r\n";
        for (const auto& h : headers) {
            if (hop.count(h.first)) continue;
            if (!response && (h.first == "host" || h.first == "forwarded" || h.first.compare(0, 12, "x-forwarded-") == 0)) continue;
            m.header += h.first + ": " + h.second + "\r\n";
        }
        // Dispatch completes the request header with the selected endpoint's Host.
        if (response) m.header += "Connection: close\r\n\r\n";
        if (m.header.size() + m.body_bytes > c.buffer_limit) throw HttpError(response ? 502 : 413, "buffer limit exceeded");
        return m;
    }
    std::string error_response(int status, unsigned retry) {
        std::string reason;
        switch (status) {
        case 400: reason = "Bad Request"; break;
        case 408: reason = "Request Timeout"; break;
        case 413: reason = "Content Too Large"; break;
        case 417: reason = "Expectation Failed"; break;
        case 429: reason = "Too Many Requests"; break;
        case 431: reason = "Request Header Fields Too Large"; break;
        case 501: reason = "Not Implemented"; break;
        case 503: reason = "Service Unavailable"; break;
        case 504: reason = "Gateway Timeout"; break;
        default: status = 502; reason = "Bad Gateway";
        }
        std::string body = std::to_string(status) + " " + reason + "\n";
        return "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\nConnection: close\r\nContent-Type: text/plain\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" + (retry ? "Retry-After: " + std::to_string(retry) + "\r\n" : "") + "\r\n" + body;
    }
}
