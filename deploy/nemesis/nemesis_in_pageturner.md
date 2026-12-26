# Nemesis in PageTurner

The biggest latency improvement came from changing how Nemesis handles connections waiting for a worker. At 250 concurrent clients, increasing the listen backlog from 128 to 256 brought P99 latency down from **935 ms to 33 ms**. The limit of 128 active clients stayed in place.

All measurements below come from local Docker Compose runs. The load generator shared the host with the application. The benchmark measures the redirect through Nginx, Nemesis and Spring Boot. It stops at the HTTP 307 response. Browser rendering, sign-in and database work need separate tests.

## Where to start

| Symptom | First check |
| --- | --- |
| Clean build fails in C++ compilation | [Build inputs](#clean-builds) |
| Login works intermittently or CSRF tokens fail | [Shared sessions](#sessions-and-health-checks) |
| API or error responses become 502s | [HTTP framing](#spring-responses-returned-502) |
| Dashboard stays flat during a benchmark | [Request routing](#root-traffic-bypassed-nemesis) |
| Healthy replica receives almost no traffic | [Latency estimates](#a-healthy-replica-stopped-receiving-traffic) |
| Resets or long delays under load | [Connection handling](#connection-handling-under-load) |

## Clean builds

The original Docker build copied the entire nested Nemesis checkout, including a locally built executable. That could hide a missing dependency. Compiling from scratch failed on `nlohmann/json.hpp`.

PageTurner now tracks the required Nemesis sources directly. The [Dockerfile](../deploy/nemesis/Dockerfile) copies the Makefile and source, fetches the required JSON 3.12.0 header with a pinned SHA-256 checksum, builds the executable and validates the deployed configuration. A clean build needs network access to fetch the header and Debian packages.

## Sessions and health checks

Each Spring replica originally stored login state and CSRF tokens in its own memory. A token issued by one replica could fail on another. Probing `/api/csrf` also created sessions unnecessarily.

[Compose](../compose.yaml) enables [Spring Session with Redis](../src/main/java/com/example/PageTurner/config/NemesisConfig.java) on all three replicas. Only backend1 receives administrator bootstrap credentials. Health checks use the lightweight [GET /health handler](../src/main/java/com/example/PageTurner/controller/SessionController.java), which avoids session creation and the API rate limit. Losing Redis session data signs users out.

We verified registration, login, repeated account and page-access checks, bookshelf access, admin denial and logout. In a separate failover check, Nemesis marked a stopped replica unavailable and the other two served ten consecutive CSRF requests successfully.

## Spring responses returned 502

Spring could send chunked JSON. The [Nemesis HTTP parser](../deploy/nemesis/src/http.cpp) requires a known body length and logged `unsupported Transfer-Encoding`. Normal responses worked after buffering, but missing CSRF tokens and unknown routes still produced 502s because Spring dispatched those errors separately.

The [response filter](../src/main/java/com/example/PageTurner/config/NemesisConfig.java) buffers both `REQUEST` and `ERROR` dispatches so Spring can send a fixed length. The gateway test verifies that missing credentials, invalid CSRF and missing routes preserve their expected 401, 403 and 404 responses. Buffering consumes memory, and Nemesis still limits bodies to 1 MiB.

## Root traffic bypassed Nemesis

Originally, Nginx sent `GET /` directly to Next.js. Nemesis counters stayed flat. In a 30-second run, 14,564 of 42,790 responses fell outside the 2xx and 3xx ranges. Nginx logged `Address not available` while opening connections to the frontend on port 3000, consistent with local port exhaustion.

The [gateway](../deploy/nginx/default.conf) now sends the root request through Nemesis. A [Spring replica](../src/main/java/com/example/PageTurner/controller/PageAccessController.java) returns an empty 307 redirect to `/login`. The public redirect is exempt from the API quota. Next.js still renders the login page and serves assets. Nginx keeps frontend connections open for reuse, and Compose enables TCP port reuse inside the proxy containers.

The repeat run completed 212,412 requests without reported HTTP errors. The earlier Next.js response included HTML, so these two runs measured different amounts of work. To measure actual page loading, use the [Chromium test](../scripts/browser.js).

## A healthy replica stopped receiving traffic

In one run, the three replica counters increased by 106,102, 303 and 106,043. In another run, a different replica remained eligible with a 73 ms latency estimate while its peers were near 2 ms.

The [balancer](../deploy/nemesis/src/balancer.cpp) samples two eligible replicas and picks the lower score. A slow early response raised a replica's moving average. Losing subsequent comparisons left it with too few new samples to correct that estimate.

Every five seconds, Nemesis sends each enabled replica a health request. A successful HTTP probe replaces the latency estimate only if the replica is available, has no active requests and has had no completed request for at least one probe interval. Failed probes never supply a faster latency estimate. The interval is set in [LB.conf](../deploy/nemesis/LB.conf).

After warmup, a repeat run recorded 82,095, 81,831 and 82,329 requests. Equal shares are possible for similar replicas. The algorithm still favors better-performing replicas.

## Connection handling under load

### Repeated TCP setup and one event loop

The original proxy opened a new backend connection for each request. With 100 clients, the initial sample showed Nemesis using about 58% of one CPU core. That sample did not establish single-core saturation.

The [proxy](../deploy/nemesis/src/proxy.cpp) now runs two epoll workers with shared routing, health, rate limits and admission accounting. Each worker can retain 32 idle HTTP/1.1 sockets per backend for five seconds. It checks for closure or unread data before reuse and avoids replaying requests. During one 30-second run, 438,198 requests produced 4,455 outbound TCP opens in the Nemesis container. Both workers accumulated similar CPU time.

### Connection resets at the active limit

Nemesis used to accept a socket and immediately close it when all slots were busy. Completed requests could still occupy slots until the event batch finished. One instrumented run logged a connection-limit hit and an Nginx 502 reset together. Earlier logs had rotated, so the cause of all 76 unsuccessful responses in the original five-minute test remains unknown.

Workers now release completed slots before accepting more clients. They reserve a slot before calling `accept4` and pause acceptance at the shared limit. Pending connections wait in the kernel queue. A regression test sets the limit to one and verifies that two clients both complete.

The one-hour test with four threads and 100 connections completed 58,613,526 requests at 16,281 requests/sec. Average latency was 6.18 ms and P99 was 13.67 ms. `wrk` reported no HTTP errors. This run preceded the backlog increase.

### One-second latency spikes at 250 clients

The queue itself became the next constraint. A 30-second reproduction showed 741 listen overflows in Nemesis and 678 SYN retransmissions in Nginx. P99 reached 936 ms. The fix changed the requested listen backlog to 256. The [active-client limit](../deploy/nemesis/conf/nemesis.json) remained 128. Linux can cap the backlog at `somaxconn`.

| Five-minute run, 8 threads and 250 connections | Backlog 128 | Backlog 256 |
| --- | ---: | ---: |
| Requests per second | 17,077 | 15,270 |
| Average latency | 59.14 ms | 16.29 ms |
| Median latency | 13.14 ms | 15.75 ms |
| P99 latency | 934.59 ms | 33.48 ms |
| Maximum latency | 1.09 s | 105.59 ms |
| HTTP errors reported by wrk | 0 | 0 |

The final five-minute run recorded zero listen overflows and zero Nginx SYN retries. Ordinary TCP retransmissions still occurred. P99 fell 96.4%, while throughput was 10.6% lower and the median increased. Host CPU averaged 94.3%. These runs show a clear improvement in slow requests, but they do not isolate the cause of the throughput difference.

## Reproduce and diagnose

Run from the repository root against a local test stack. These examples use the measured gateway port. Substitute your `HOST_PORT` if it differs.

```sh
make run
python3 scripts/test-nemesis.py 8081
make -C deploy/nemesis test
```

The gateway smoke test needs Python 3. The native proxy tests also require Linux, Make, a C++17 compiler and nlohmann/json 3.12.0 headers. The Docker build supplies its own compiler and header.

Open the [dashboard](http://127.0.0.1:1337) to check that all three replicas are eligible. If Docker recreates a backend with a different IP, restart Nemesis so it resolves the new address. Allow time for health checks and warmup.

In a second terminal, run `docker stats`. Capture counters before and after the benchmark in the same shell. Use the change in each counter, since totals accumulate over the container's lifetime.

```sh
network_counters() {
  for service in nginx nemesis backend1 backend2 backend3; do
    echo "$service"
    docker compose exec -T "$service" cat /proc/net/netstat /proc/net/snmp |
      awk '/^(TcpExt|Tcp):/ {
        if ($2 !~ /^[0-9]+$/) {
          for (i = 2; i <= NF; i++) field[i] = $i
        } else {
          for (i = 2; i <= NF; i++)
            if (field[i] ~ /^(ListenOverflows|ListenDrops|TCPSynRetrans|RetransSegs|ActiveOpens)$/)
              print field[i], $i
        }
      }'
  done
}
network_counters
wrk -t8 -c250 -d5m --latency http://localhost:8081/
network_counters
```

High-volume access logs can rotate before a test ends. To retain errors, start this command before the run and stop it with Ctrl+C afterward.

```sh
docker compose logs --follow --since=1s nginx nemesis 2>&1 |
  grep --line-buffered -Ei 'error|crit|warn|HTTP/1\.[01]" 5[0-9][0-9]' |
  tee nemesis-errors.log
```

Match errors by timestamp. A 502 with a premature upstream close warrants checking Nemesis logs. A cluster of Nginx 499s at the exact end of a run can mean the load generator closed outstanding requests. Check whether they also occur during steady traffic.
