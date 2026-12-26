#include "proxy.hpp"
#include "fd.hpp"
#include "balancer.hpp"
#include "telemetry.hpp"
#include "http.hpp"
#include "log.hpp"
#include "rate_limit.hpp"
#include <sys/epoll.h>
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <signal.h>
#include <cerrno>
#include <cstring>
#include <deque>
#include <atomic>
#include <future>
#include <map>
#include <set>
#include <memory>
#include <algorithm>

namespace nemesis {
    namespace {
        static_assert(std::atomic<bool>::is_always_lock_free);
        std::atomic<bool> stopping{}, reload_admin{};
        void reload(int) { reload_admin = 1; }
        void stop(int) { stopping = 1; }
        using Time = std::chrono::steady_clock::time_point;
        Time now() { return std::chrono::steady_clock::now(); }
        Time after(Time t, int ms) { return t + std::chrono::milliseconds(ms); }
        enum class Phase { request, connecting, upstream_write, upstream_read, downstream_write };
        struct Exchange {
            Fd down, up;
            std::string peer, input, output;
            Message message;
            Reservation reservation;
            bool parsed = false, dead = false;
            std::size_t sent = 0;
            Phase phase = Phase::request;
            Time deadline, connect_deadline;
            std::optional<Time> connect_started, connected, request_sent, first_byte;
            bool timing_logged = false;
            Exchange(int fd, std::string ip, Time end) : down(fd), peer(std::move(ip)), deadline(end) {}
        };
        struct Shared {
            Balancer balancer;
            TokenBucket limiter;
            std::mutex limit_mutex;
            std::atomic<uint64_t> denied{};
            std::atomic<std::size_t> active{};
            explicit Shared(const Config& c) : balancer(c, now(), std::random_device{}()),
                limiter(c.capacity, c.refill_per_second, c.max_identities, c.identity_idle_seconds) {}
        };
        class Proxy {
            const Config& c;
            Log log;
            Shared& shared;
            Fd epoll, listener;
            std::vector<sockaddr_in> addresses;
            struct IdleSocket { Fd fd; Time expires; };
            std::vector<std::deque<IdleSocket>> idle;
            Balancer& balancer;
            std::optional<Telemetry> telemetry;
            enum class ProbePhase { connect, write, read };
            struct Probe {
                Fd fd;
                Time due{}, started{}, deadline{};
                ProbePhase phase = ProbePhase::connect;
                std::string request, response;
                std::size_t sent = 0;
            };
            std::vector<Probe> probes;
            Time maintenance_due{};
            static constexpr uint64_t probe_tag = uint64_t{1} << 63;
            std::map<uint64_t, std::unique_ptr<Exchange>> exchanges;
            uint64_t next_id = 1;
            bool draining = false, paused = false;
            Time drain_deadline{};
            void watch(int fd, uint64_t tag, uint32_t events, bool add = false) {
                epoll_event event{}; event.events = events; event.data.u64 = tag;
                if (epoll_ctl(epoll.get(), add ? EPOLL_CTL_ADD : EPOLL_CTL_MOD, fd, &event) < 0)
                    throw std::runtime_error("epoll registration failed");
            }
            void interest(uint64_t id, Exchange& e) {
                watch(e.down.get(), id * 2, e.phase == Phase::request ? EPOLLIN : e.phase == Phase::downstream_write ? static_cast<uint32_t>(EPOLLOUT) : 0u);
                if (e.up.get() >= 0) watch(e.up.get(), id * 2 + 1, e.phase == Phase::upstream_read ? EPOLLIN : (EPOLLIN | EPOLLOUT));
            }
            void report_timing(Exchange& e, const std::string& outcome, bool failed, Time end) {
                if (!e.connect_started || e.timing_logged) return;
                e.timing_logged = true;
                if (!failed && end - *e.connect_started <= std::chrono::milliseconds(100)) return;
                auto duration = [](std::optional<Time> a, std::optional<Time> b) {
                    if (!a || !b || *b < *a) return std::string("na");
                    return std::to_string(std::chrono::duration<double, std::milli>(*b - *a).count());
                };
                const auto& endpoint = c.upstreams[e.reservation.index()];
                const char* phase = e.phase == Phase::connecting ? "connect" :
                    e.phase == Phase::upstream_write ? "write" : "read";
                std::string event = "upstream=" + endpoint.host + ":" + std::to_string(endpoint.port) +
                    " outcome=" + outcome + " phase=" + phase +
                    " total_ms=" + duration(e.connect_started, end) +
                    " connect_ms=" + duration(e.connect_started, e.connected) +
                    " write_ms=" + duration(e.connected, e.request_sent) +
                    " first_byte_ms=" + duration(e.request_sent, e.first_byte) +
                    " read_ms=" + duration(e.first_byte, end);
                if (failed) log.error(event.c_str()); else log.info(event.c_str());
            }
            void fail(uint64_t id, Exchange& e, int status, unsigned retry = 0) {
                auto finished = now();
                std::string outcome = std::to_string(status);
                if (status == 504) outcome += e.phase == Phase::connecting && e.connect_deadline < e.deadline ?
                    " timeout=connect" : " timeout=exchange";
                report_timing(e, outcome, true, finished);
                e.up.reset();
                if (status == 502 || status == 504) e.reservation.finish(false, now());
                else e.reservation.cancel(now());
                std::string().swap(e.input);
                e.output = error_response(status, retry);
                e.sent = 0; e.phase = Phase::downstream_write;
                e.deadline = after(now(), std::min(c.request_timeout_ms, 1000));
                interest(id, e);
            }
            Fd take_idle(std::size_t i, Time t) {
                auto& pool = idle[i];
                while (!pool.empty()) {
                    auto entry = std::move(pool.back());
                    pool.pop_back();
                    // EOF, unread data or an error makes the stream unsafe for a new request.
                    char byte;
                    if (entry.expires > t && recv(entry.fd.get(), &byte, 1, MSG_PEEK | MSG_DONTWAIT) < 0
                            && (errno == EAGAIN || errno == EWOULDBLOCK)) return std::move(entry.fd);
                }
                return Fd{};
            }
            void park_upstream(Exchange& e) {
                auto& pool = idle[e.reservation.index()];
                if (e.phase == Phase::upstream_read && e.message.reusable && pool.size() < 32
                        && epoll_ctl(epoll.get(), EPOLL_CTL_DEL, e.up.get(), nullptr) == 0)
                    pool.push_back({std::move(e.up), after(now(), 5000)});
            }
            void open_upstream(uint64_t id, Exchange& e) {
                if (!balancer.reserve(e.reservation, now())) { fail(id, e, 503); return; }
                const auto i = e.reservation.index();
                const auto& upstream = addresses[i];
                const auto& endpoint = c.upstreams[i];
                e.message.header += "Host: " + endpoint.host + ":" + std::to_string(endpoint.port) + "\r\nConnection: keep-alive\r\n\r\n";
                if (e.message.header.size() + e.message.body_bytes > c.buffer_limit) { fail(id, e, 413); return; }
                e.output = e.message.header + e.input.substr(e.message.header_bytes);
                std::string().swap(e.input);
                e.message = Message{}; e.parsed = false; e.sent = 0;
                e.connect_started = now();
                e.up = take_idle(i, *e.connect_started);
                if (e.up.get() >= 0) {
                    e.connected = e.connect_started;
                    e.phase = Phase::upstream_write;
                    watch(e.up.get(), id * 2 + 1, EPOLLIN | EPOLLOUT, true);
                    interest(id, e);
                    return;
                }
                e.phase = Phase::connecting;
                e.up.reset(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
                if (e.up.get() < 0) { e.reservation.cancel(now()); fail(id, e, 502); return; }
                int result = connect(e.up.get(), reinterpret_cast<const sockaddr*>(&upstream), sizeof(upstream));
                if (result < 0 && errno != EINPROGRESS) { fail(id, e, 502); return; }
                if (result == 0) e.connected = now();
                e.phase = result == 0 ? Phase::upstream_write : Phase::connecting;
                e.connect_deadline = after(now(), c.connect_timeout_ms);
                watch(e.up.get(), id * 2 + 1, EPOLLOUT, true);
                interest(id, e);
            }
            void read_message(uint64_t id, Exchange& e, bool response) {
                // One bounded read per readiness event gives other clients a turn.
                const std::size_t limit = e.parsed ? e.message.header_bytes + e.message.body_bytes : c.header_limit;
                if (e.input.size() >= limit) { fail(id, e, response ? 502 : 431); return; }
                char bytes[16384];
                ssize_t n = recv(response ? e.up.get() : e.down.get(), bytes, std::min(sizeof(bytes), limit - e.input.size()), 0);
                if (n < 0) {
                    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) { if (response) fail(id, e, 502); else e.dead = true; }
                    return;
                }
                if (n == 0) { if (response) fail(id, e, 502); else e.dead = true; return; }
                if (response && !e.first_byte) e.first_byte = now();
                e.input.append(bytes, static_cast<std::size_t>(n));
                try {
                    if (!e.parsed) {
                        if (e.input.find("\r\n\r\n") == std::string::npos) {
                            if (e.input.size() == c.header_limit) fail(id, e, response ? 502 : 431);
                            return;
                        }
                        e.message = parse_header(e.input, response, c); e.parsed = true;
                        if (!response && c.rate_limit_enabled) {
                            std::lock_guard lock(shared.limit_mutex);
                            auto decision = shared.limiter.acquire(e.peer);
                            if (!decision.allowed) { ++shared.denied; fail(id, e, 429, decision.retry_after); return; }
                        }
                    }
                    const auto total = e.message.header_bytes + e.message.body_bytes;
                    if (e.input.size() > total) throw HttpError(response ? 502 : 400, "bytes beyond framed message");
                    if (e.input.size() == total) {
                        if (!response) open_upstream(id, e);
                        else {
                            e.output = e.message.header + e.input.substr(e.message.header_bytes);
                            std::string().swap(e.input);
                            report_timing(e, std::to_string(e.message.status), e.message.status >= 400, now());
                            park_upstream(e);
                            e.reservation.finish(e.message.status < 500, now(), e.message.cpu);
                            e.up.reset(); e.sent = 0; e.phase = Phase::downstream_write;
                            interest(id, e);
                        }
                    }
                } catch (const HttpError& error) { log.error(error.what()); fail(id, e, error.status); }
            }
            void write_message(uint64_t id, Exchange& e, bool response) {
                const int fd = response ? e.down.get() : e.up.get();
                ssize_t n = send(fd, e.output.data() + e.sent, std::min<std::size_t>(16384, e.output.size() - e.sent), MSG_NOSIGNAL);
                if (n < 0) {
                    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) { if (response) e.dead = true; else fail(id, e, 502); }
                    return;
                }
                if (!n) { if (response) e.dead = true; else fail(id, e, 502); return; }
                e.sent += static_cast<std::size_t>(n);
                if (e.sent == e.output.size()) {
                    if (response) e.dead = true;
                    else {
                        e.request_sent = now();
                        std::string().swap(e.output); e.sent = 0;
                        e.phase = Phase::upstream_read;
                        interest(id, e);
                    }
                }
            }
            void update_admin(Time t) {
                reload_admin = 0;
                try {
                    auto updated = load_config(c.source_path);
                    if (c.upstreams.size() != updated.upstreams.size())
                        throw std::runtime_error("upstream pool size changed");
                    for (std::size_t i = 0; i < probes.size(); ++i) {
                        if (updated.upstreams[i].host != c.upstreams[i].host || updated.upstreams[i].port != c.upstreams[i].port)
                            throw std::runtime_error("upstream endpoint changed");
                    }
                    for (std::size_t i = 0; i < probes.size(); ++i) {
                        const auto& node = updated.upstreams[i];
                        bool off = node.disabled || node.draining;
                        if (off != balancer.admin_off(i)) {
                            probes[i].fd.reset();
                            probes[i].due = t;
                            balancer.set_admin_off(i, off, t);
                        }
                    }
                    log.info("applied upstream administrative flags");
                } catch (const std::exception& e) { log.error(e.what()); }
            }
            void end_probe(std::size_t i, bool ok, Time t) {
                auto& p = probes[i];
                p.fd.reset();
                p.due = after(p.started, c.lb.health_interval_ms);
                balancer.health_result(i, ok, t, p.request.empty() ? std::nullopt : std::optional{p.started});
            }
            void advance_probe(std::size_t i, Time t) {
                auto& p = probes[i];
                if (t >= p.deadline) { end_probe(i, false, t); return; }
                if (p.phase == ProbePhase::connect) {
                    int error = 0;
                    socklen_t len = sizeof(error);
                    bool ok = getsockopt(p.fd.get(), SOL_SOCKET, SO_ERROR, &error, &len) == 0 && !error;
                    if (!ok || p.request.empty()) { end_probe(i, ok, t); return; }
                    p.phase = ProbePhase::write;
                }
                if (p.phase == ProbePhase::write) {
                    auto n = send(p.fd.get(), p.request.data() + p.sent, p.request.size() - p.sent, MSG_NOSIGNAL);
                    if (n > 0) {
                        p.sent += static_cast<std::size_t>(n);
                        if (p.sent == p.request.size()) {
                            p.phase = ProbePhase::read;
                            watch(p.fd.get(), probe_tag | i, EPOLLIN);
                        }
                    } else if (!n || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) end_probe(i, false, t);
                    return;
                }
                char bytes[1024];
                auto n = recv(p.fd.get(), bytes, std::min(sizeof(bytes), c.header_limit - p.response.size()), 0);
                if (n > 0) {
                    auto offset = p.response.size();
                    p.response.append(bytes, static_cast<std::size_t>(n));
                    if (p.response.find("\r\n\r\n", offset > 3 ? offset - 3 : 0) != std::string::npos)
                        end_probe(i, ready_response(p.response), t);
                    else if (p.response.size() == c.header_limit) end_probe(i, false, t);
                } else if (!n || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) end_probe(i, false, t);
            }
            void maintain(Time t) {
                if (t < maintenance_due) return;
                maintenance_due = after(t, 25);
                for (auto& pool : idle)
                    while (!pool.empty() && pool.front().expires <= t) pool.pop_front();
                if (!telemetry) return;
                balancer.maintain(t);
                telemetry->publish(c, balancer, shared.denied, t);
                for (std::size_t i = 0; i < probes.size(); ++i) {
                    auto& p = probes[i];
                    if (p.fd.get() >= 0) {
                        if (t >= p.deadline) end_probe(i, false, t);
                        continue;
                    }
                    if (t < p.due || balancer.admin_off(i)) continue;
                    p.started = t;
                    p.fd.reset(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
                    if (p.fd.get() < 0) { p.due = after(t, c.lb.health_interval_ms); continue; }
                    const auto& addr = addresses[i];
                    int rc = connect(p.fd.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
                    if (rc < 0 && errno != EINPROGRESS) { end_probe(i, false, t); continue; }
                    p.phase = ProbePhase::connect;
                    p.sent = 0;
                    p.response.clear();
                    p.deadline = after(t, c.lb.health_timeout_ms);
                    watch(p.fd.get(), probe_tag | i, EPOLLOUT, true);
                }
            }
            void accept_clients() {
                for (int count = 0; count < 64 && !stopping; ++count) {
                    // Reserve before accepting so bursts wait in the bounded kernel backlog.
                    if (shared.active.fetch_add(1) >= c.max_connections) {
                        --shared.active;
                        watch(listener.get(), 0, 0);
                        paused = true;
                        break;
                    }
                    sockaddr_in peer{}; socklen_t size = sizeof(peer);
                    Fd fd(accept4(listener.get(), reinterpret_cast<sockaddr*>(&peer), &size, SOCK_NONBLOCK | SOCK_CLOEXEC));
                    if (fd.get() < 0) {
                        --shared.active;
                        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) log.error("accept failed (check descriptor limits)");
                        break;
                    }
                    char ip[INET_ADDRSTRLEN]{};
                    inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
                    auto e = std::make_unique<Exchange>(-1, ip, after(now(), c.request_timeout_ms));
                    e->down = std::move(fd);
                    const auto id = next_id++;
                    watch(e->down.get(), id * 2, EPOLLIN, true);
                    exchanges.emplace(id, std::move(e));
                }
            }
        public:
            Proxy(const Config& config, Shared& state, const Proxy* primary = nullptr)
                : c(config), log(c.log_level), shared(state), epoll(epoll_create1(EPOLL_CLOEXEC)),
                  idle(c.upstreams.size()), balancer(state.balancer) {
                if (epoll.get() < 0) throw std::runtime_error("epoll_create1 failed");
                // Each worker owns its epoll set and idle sockets. Only the primary runs probes.
                if (primary) {
                    addresses = primary->addresses;
                    listener.reset(dup(primary->listener.get()));
                    if (listener.get() < 0) throw std::runtime_error("cannot duplicate listener");
                    watch(listener.get(), 0, EPOLLIN, true);
                    return;
                }
                telemetry.emplace();
                probes.resize(c.upstreams.size());
                addrinfo hints{}; hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
                std::set<std::pair<uint32_t, uint16_t>> resolved;
                for (const auto& endpoint : c.upstreams) {
                    addrinfo* result = nullptr;
                    const auto port = std::to_string(endpoint.port);
                    int rc = getaddrinfo(endpoint.host.c_str(), port.c_str(), &hints, &result);
                    if (rc != 0) throw std::runtime_error("cannot resolve upstream at startup: " + endpoint.host);
                    std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> address(result, freeaddrinfo);
                    const auto& addr = *reinterpret_cast<sockaddr_in*>(result->ai_addr);
                    if (!resolved.emplace(addr.sin_addr.s_addr, addr.sin_port).second)
                        throw std::runtime_error("duplicate resolved upstream address and port");
                    addresses.push_back(addr);
                }
                const auto start = now();
                for (std::size_t i = 0; i < probes.size(); ++i) {
                    const auto& node = c.upstreams[i];
                    if (!node.readiness_path.empty())
                        probes[i].request = "GET " + node.readiness_path + " HTTP/1.1\r\nHost: " + node.host + ":" +
                            std::to_string(node.port) + "\r\nConnection: close\r\n\r\n";
                    probes[i].due = after(start, c.lb.health_interval_ms * (i + 1) / probes.size());
                }
                listener.reset(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
                if (listener.get() < 0) throw std::runtime_error("listener socket failed");
                int one = 1;
                if (setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) < 0) throw std::runtime_error("SO_REUSEADDR failed");
                sockaddr_in local{}; local.sin_family = AF_INET; local.sin_port = htons(c.listen_port);
                inet_pton(AF_INET, c.listen_address.c_str(), &local.sin_addr);
                if (bind(listener.get(), reinterpret_cast<sockaddr*>(&local), sizeof(local)) < 0) throw std::runtime_error("cannot bind listen_address/listen_port (in use or permission denied)");
                // Let a full 250-client burst queue while the workers are at capacity.
                if (listen(listener.get(), 256) < 0) throw std::runtime_error("listen failed");
                watch(listener.get(), 0, EPOLLIN, true);
            }
            void run() {
                log.info("started; HTTP/1 fixed-length proxy listening");
                epoll_event events[128];
                while (true) {
                    if (stopping && !draining) {
                        epoll_ctl(epoll.get(), EPOLL_CTL_DEL, listener.get(), nullptr);
                        listener.reset(); draining = true; drain_deadline = after(now(), c.shutdown_timeout_ms);
                        log.info("shutdown: listener closed; draining active exchanges");
                    }
                    if (draining && (exchanges.empty() || now() >= drain_deadline)) break;
                    if (telemetry && !draining && reload_admin) update_admin(now());
                    if (!draining) maintain(now());
                    int count = epoll_wait(epoll.get(), events, 128, 25);
                    if (count < 0 && errno != EINTR) throw std::runtime_error("epoll_wait failed");
                    bool incoming = false;
                    for (int i = 0; i < count; ++i) {
                        const uint64_t tag = events[i].data.u64, id = tag / 2;
                        if (tag & probe_tag) {
                            advance_probe(tag ^ probe_tag, now());
                            continue;
                        }
                        if (tag == 0) { incoming = true; continue; }
                        auto it = exchanges.find(id);
                        if (it == exchanges.end()) continue; // Stale readiness cannot address a reused fd.
                        auto& e = *it->second;
                        if (e.dead) continue;
                        bool up = tag % 2;
                        if (up && e.up.get() < 0) continue;
                        auto flags = events[i].events;
                        if (!up && (flags & (EPOLLERR | EPOLLHUP))) { e.dead = true; continue; }
                        if (up && e.phase == Phase::connecting) {
                            int error = 0; socklen_t len = sizeof(error);
                            if (getsockopt(e.up.get(), SOL_SOCKET, SO_ERROR, &error, &len) < 0 || error) { fail(id, e, 502); continue; }
                            e.connected = now();
                            e.phase = Phase::upstream_write;
                        }
                        if (up && (flags & EPOLLERR)) { fail(id, e, 502); continue; }
                        if (!up && e.phase == Phase::request && (flags & EPOLLIN)) read_message(id, e, false);
                        else if (!up && e.phase == Phase::downstream_write && (flags & EPOLLOUT)) write_message(id, e, true);
                        else if (up) {
                            // An upstream may reject a request before consuming its entire body.
                            if ((e.phase == Phase::upstream_write || e.phase == Phase::upstream_read) && (flags & (EPOLLIN | EPOLLHUP)))
                                read_message(id, e, true);
                            if (!e.dead && e.phase == Phase::upstream_write && (flags & EPOLLOUT)) write_message(id, e, false);
                        }
                    }
                    const auto current = now();
                    for (auto it = exchanges.begin(); it != exchanges.end();) {
                        auto& e = *it->second;
                        if (!e.dead && (current >= e.deadline || (e.phase == Phase::connecting && current >= e.connect_deadline))) {
                            if (e.phase == Phase::downstream_write) e.dead = true;
                            else fail(it->first, e, e.phase == Phase::request ? 408 : 504);
                        }
                        if (e.dead) {
                            report_timing(e, "client_cancelled", true, current);
                            --shared.active;
                            it = exchanges.erase(it);
                        } else ++it;
                    }
                    if (!stopping && paused && shared.active < c.max_connections) {
                        watch(listener.get(), 0, EPOLLIN);
                        paused = false;
                    }
                    if (incoming && !stopping && !paused) accept_clients();
                }
                for (auto& item : exchanges) report_timing(*item.second, "shutdown", true, now());
                exchanges.clear();
                log.info("shutdown complete");
            }
        };
    }
void run_proxy(const Config& c) {
    stopping = 0;
    struct sigaction action{}; action.sa_handler = stop; sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, nullptr) < 0 || sigaction(SIGTERM, &action, nullptr) < 0) throw std::runtime_error("signal setup failed");
    reload_admin = 0;
    action.sa_handler = reload;
    if (sigaction(SIGHUP, &action, nullptr) < 0) throw std::runtime_error("SIGHUP setup failed");
    Shared state(c);
    Proxy primary(c, state);
    std::vector<std::future<void>> workers;
    workers.reserve(c.workers - 1);
    try {
        for (int i = 1; i < c.workers; ++i) {
            auto worker = std::make_unique<Proxy>(c, state, &primary);
            workers.push_back(std::async(std::launch::async, [worker = std::move(worker)] {
                try { worker->run(); }
                catch (...) { stopping = true; throw; }
            }));
        }
        primary.run();
        for (auto& worker : workers) worker.get();
    } catch (...) {
        stopping = true;
        throw;
    }
}
}
