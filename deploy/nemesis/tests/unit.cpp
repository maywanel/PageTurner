#include "balancer_tests.hpp"
#include "config.hpp"
#include "http.hpp"
#include "rate_limit.hpp"
#include <cassert>
#include <iostream>

using namespace nemesis;
int main() {
    balancer_tests();
    assert(ready_response("HTTP/1.0 204 OK\r\n\r\n"));
    for (const auto* bad : {"HTTP/1.1 302 Found\r\n\r\n", "HTTP/1.1 200 OK\r\n",
                            "HTTP/1.1 200 OK\r\nMalformed\r\n\r\n", "not HTTP\r\n\r\n"})
        assert(!ready_response(bad));
    auto c = load_config("conf/nemesis.json");
    auto cpu = parse_header("HTTP/1.1 200 OK\r\nContent-Length: 0\r\nX-Nemesis-CPU-Percent: 72.5\r\n\r\n", true, c);
    assert(cpu.status == 200 && cpu.cpu == 72.5 && cpu.header.find("72.5") == std::string::npos);
    for (const auto& value : {"nan", "-2", "101", "70%", "42\r\nX-Nemesis-CPU-Percent: 43"}) {
        auto header = std::string("HTTP/1.1 200 OK\r\nContent-Length: 0\r\nX-Nemesis-CPU-Percent: ") + value + "\r\n\r\n";
        assert(!parse_header(header, true, c).cpu);
    }
    TokenBucket::Time time{};
    TokenBucket b(2, 1, 2, 3, [&] { return time; });
    assert(b.acquire("a").allowed);
    assert(b.acquire("a").allowed);
    auto denied = b.acquire("a");
    assert(!denied.allowed && denied.retry_after == 1);
    time += std::chrono::milliseconds(500);
    assert(!b.acquire("a").allowed);
    time += std::chrono::milliseconds(500);
    assert(b.acquire("a").allowed);
    assert(b.acquire("b").allowed);
    assert(b.acquire("c").table_full && !b.acquire("c").allowed);
    assert(b.acquire("b").allowed); // Table saturation does not bypass or block existing buckets.
    time += std::chrono::seconds(4);
    b.cleanup(); assert(b.size() == 0);
    assert(b.acquire("c").allowed);
    time += std::chrono::seconds(1);
    assert(b.acquire("c").allowed && b.acquire("c").allowed && !b.acquire("c").allowed);
    auto m = parse_header("POST /a?q=1 HTTP/1.1\r\nHost: client\r\nContent-Length: 3\r\nConnection: x-secret\r\nX-Secret: private\r\nX-Forwarded-For: fake\r\n\r\n", false, c);
    assert(m.body_bytes == 3 && m.header.find("private") == std::string::npos && m.header.find("fake") == std::string::npos);
    assert(m.header.find("client") == std::string::npos);
    for (const std::string h : {"Content-Length: 1\r\nContent-Length: 1", "Content-Length: 1\r\nContent-Length: 2", "Content-Length: 1, 1", "Transfer-Encoding: chunked", "Transfer-Encoding: chunked\r\nContent-Length: 1", "Content-Length: -1", "Content-Length: 99999999999999999999999999999", " bad: folded", "Bad : value", "Connection: Content-Length", "Connection: x,", "Bad: a\nb", "Host: second"}) {
        bool failed = false;
        try { parse_header("POST / HTTP/1.1\r\nHost: x\r\n" + h + "\r\n\r\n", false, c); } catch (const HttpError&) { failed = true; }
        assert(failed);
    }
    for (const std::string raw : {"HTTP/1.1 200 OK\r\n\r\n", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n", "HTTP/1.1 100 Continue\r\n\r\n", "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\n\r\n"}) {
        bool failed = false;
        try { parse_header(raw, true, c); } catch (const HttpError&) { failed = true; }
        assert(failed);
    }
    assert(parse_header("HTTP/1.1 204 No Content\r\n\r\n", true, c).body_bytes == 0);
    assert(parse_header("HTTP/1.1 304 Not Modified\r\nContent-Length: 42\r\n\r\n", true, c).body_bytes == 0);
    for (const std::string raw : {"GET / HTTP/1.1\r\n\r\n", "GET http://host/ HTTP/1.1\r\nHost: x\r\n\r\n", "GET / HTTP/1.0\r\nHost: x\r\n\r\n", "GET / HTTP/1.1 extra\r\nHost: x\r\n\r\n", "GET / HTTP/1.1\r\nHost: x:abc\r\n\r\n", "GET / HTTP/1.1\r\nHost: x:65536\r\n\r\n"}) {
        bool failed = false;
        try { parse_header(raw, false, c); } catch (const HttpError&) { failed = true; }
        assert(failed);
    }
    // Exercise every byte value in field names and values under sanitizers.
    for (unsigned byte = 0; byte < 256; ++byte) {
        for (bool response : {false, true}) {
            for (bool name : {false, true}) {
                std::string raw = response ? "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n" : "GET / HTTP/1.1\r\nHost: x\r\n";
                raw += name ? "X" + std::string(1, static_cast<char>(byte)) + ": ok" : "X: a" + std::string(1, static_cast<char>(byte)) + "b";
                raw += "\r\n\r\n";
                try { parse_header(raw, response, c); } catch (const HttpError&) {}
            }
        }
    }
    std::cout << "unit tests passed\n";
}
