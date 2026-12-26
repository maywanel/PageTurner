#!/usr/bin/env python3
"""Local-only black-box checks. No packages, external services, or network downloads."""
import contextlib
import json
import os
import pathlib
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

BINARY = str(pathlib.Path(sys.argv[1]).resolve())
BASE = json.loads(pathlib.Path('conf/nemesis.json').read_text())
BASE.pop("upstreams", None)
BASE.update(listen_address="127.0.0.1", upstream_host="127.0.0.1", upstream_port=9000)
BASE["lb_config"] = str(pathlib.Path("LB.conf").resolve())
REQUEST = b'GET /test HTTP/1.1\r\nHost: original.example\r\n\r\n'


def free_port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def receive(s):
    result = b''
    while True:
        try:
            data = s.recv(65536)
        except ConnectionResetError:
            break
        if not data:
            break
        result += data
    return result


def connect(port):
    return socket.create_connection(('127.0.0.1', port), timeout=3)


def request(port, data=REQUEST, fragmented=False):
    with connect(port) as s:
        if fragmented:
            for start in range(0, len(data), 397):
                s.sendall(data[start:start + 397])
                time.sleep(.0002)
        else:
            s.sendall(data)
        return receive(s)


class Backend:
    def __init__(self, response=None, delay=0, fragmented=False):
        self.response = response or b'HTTP/1.1 201 Created\r\nContent-Length: 5\r\nX-Test: yes\r\nConnection: x-remove\r\nX-Remove: hidden\r\nSet-Cookie: a=1\r\nSet-Cookie: b=2\r\n\r\nhello'
        self.delay = delay
        self.fragmented = fragmented
        self.requests = []
        self.errors = []
        self.stop = threading.Event()
        self.sock = socket.socket()
        self.sock.bind(('127.0.0.1', 0))
        self.port = self.sock.getsockname()[1]
        self.sock.listen()
        self.sock.settimeout(.1)
        self.thread = threading.Thread(target=self.run)
        self.thread.start()

    def run(self):
        while not self.stop.is_set():
            try:
                s, _ = self.sock.accept()
            except socket.timeout:
                continue
            with s:
                s.settimeout(2)
                try:
                    data = b''
                    while b'\r\n\r\n' not in data:
                        part = s.recv(4096)
                        if not part:
                            break
                        data += part
                    if b'\r\n\r\n' not in data:
                        continue
                    header, body = data.split(b'\r\n\r\n', 1)
                    length = 0
                    for line in header.split(b'\r\n')[1:]:
                        if line.lower().startswith(b'content-length:'):
                            length = int(line.split(b':', 1)[1])
                    while len(body) < length:
                        part = s.recv(min(4096, length - len(body)))
                        if not part:
                            break
                        body += part
                    self.requests.append(header + b'\r\n\r\n' + body)
                    self.stop.wait(self.delay)
                    response = self.response(header) if callable(self.response) else self.response
                    if self.fragmented:
                        for start in range(0, len(response), 307):
                            s.sendall(response[start:start + 307])
                            time.sleep(.0002)
                    else:
                        s.sendall(response)
                except (BrokenPipeError, ConnectionResetError):
                    pass
                except Exception as exc:
                    self.errors.append(exc)

    def close(self):
        self.stop.set()
        self.thread.join(4)
        self.sock.close()
        assert not self.thread.is_alive()
        assert not self.errors, self.errors


@contextlib.contextmanager
def proxy(backend_port, policy=None, capture_log=None, **settings):
    config = dict(BASE, listen_port=free_port(), upstream_port=backend_port,
                  rate_limit_enabled=False, request_timeout_ms=1500)
    if "upstreams" in settings:
        del config["upstream_host"], config["upstream_port"]
    config.update(settings)
    with tempfile.TemporaryDirectory() as directory:
        path = pathlib.Path(directory) / 'config.json'
        if policy is not None:
            policy_path = path.with_name('LB.conf')
            policy_path.write_text(json.dumps(policy))
            config['lb_config'] = policy_path.name
        path.write_text(json.dumps(config))
        with tempfile.TemporaryFile(mode='w+') as log:
            process = subprocess.Popen([BINARY, '--config', str(path)], stderr=log)
            try:
                for _ in range(200):
                    assert process.poll() is None, 'proxy exited during startup'
                    try:
                        with connect(config['listen_port']):
                            pass
                        break
                    except OSError:
                        time.sleep(.01)
                else:
                    raise AssertionError('proxy did not listen')
                yield config['listen_port'], process
            finally:
                if process.poll() is None:
                    process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
                    raise AssertionError('shutdown deadline exceeded')
                log.seek(0)
                text = log.read()
                if capture_log is not None:
                    capture_log.append(text)
                assert process.returncode == 0, (process.returncode, text)
                assert 'AddressSanitizer' not in text and 'runtime error:' not in text, text


def status(data, code):
    assert data.startswith(f'HTTP/1.1 {code} '.encode()), data[:300]


def config_tests():
    with tempfile.TemporaryDirectory() as directory:
        p = pathlib.Path(directory) / 'config.json'
        for key, value in [('version', 2), ('workers', 0), ('workers', 17), ('listen_port', 0), ('listen_port', 1.5), ('listen_port', 18446744073709551615), ('listen_port', True), ('listen_address', 'hostname'), ('upstream_host', 'bad\r\nhost'), ('buffer_limit', 2048), ('header_limit', -1), ('rate_limit_enabled', 'true'), ('capacity', 0), ('refill_per_second', 0), ('max_identities', 0), ('identity_idle_seconds', 1), ('log_level', 'verbose'), ('unknown', True)]:
            config = dict(BASE)
            config[key] = value
            p.write_text(json.dumps(config))
            result = subprocess.run([BINARY, '--check-config', str(p)], capture_output=True)
            assert result.returncode == 1, (key, result)
            assert key.encode() in result.stderr, result.stderr
        for raw in ['{}', '[]', '{bad}', json.dumps(BASE)[:-1] + ',"version":1}', json.dumps(BASE) + '{}']:
            p.write_text(raw)
            assert subprocess.run([BINARY, '--check-config', str(p)], capture_output=True).returncode == 1
        pool_config = dict(BASE)
        del pool_config["upstream_host"], pool_config["upstream_port"]
        endpoint = {"host": "localhost", "port": 9000}
        for pool in [[], endpoint, [{}], [endpoint, endpoint], [dict(endpoint, max_connections=0)], [dict(endpoint, draining=1)], [dict(endpoint, port=0)], [dict(endpoint, weight=2)], [dict(endpoint, host="bad host")]]:
            p.write_text(json.dumps(dict(pool_config, upstreams=pool)))
            assert subprocess.run([BINARY, '--check-config', str(p)], capture_output=True).returncode == 1
        p.write_text(json.dumps(dict(BASE, upstreams=[endpoint])))
        assert subprocess.run([BINARY, '--check-config', str(p)], capture_output=True).returncode == 1
        for path in [False, "", "ready", "/bad path", "/a#b", "/bad\r\nHost: x", "/" + "a" * 2048]:
            p.write_text(json.dumps(dict(pool_config, upstreams=[dict(endpoint, readiness_path=path)])))
            assert subprocess.run([BINARY, '--check-config', str(p)], capture_output=True).returncode == 1
        valid = json.dumps(dict(pool_config, upstreams=[endpoint, dict(endpoint, port=9001)]))
        p.write_text(valid.replace('"host":', '"host":"duplicate","host":', 1))
        assert subprocess.run([BINARY, '--check-config', str(p)], capture_output=True).returncode == 1
        p.write_text(valid)
        assert subprocess.run([BINARY, '--check-config', str(p)], capture_output=True).returncode == 0
        policy = p.with_name('LB.conf')
        p.write_text(json.dumps(dict(BASE, lb_config=policy.name)))
        for invalid in [{'alpha': 0}, {'alpha': 1.1}, {'reference_latency_ms': 0}, {'error_threshold': -1},
                        {'cpu_weight': 1, 'connection_weight': 0, 'latency_weight': 0, 'error_weight': 0},
                        {'health_interval_ms': 0}, {'min_samples': 1.5}, {'unknown': True}]:
            policy.write_text(json.dumps(invalid))
            assert subprocess.run([BINARY, '--check-config', str(p)], capture_output=True).returncode == 1
        p.write_text(json.dumps(BASE))
        assert subprocess.run([BINARY, '--check-config', str(p)], capture_output=True).returncode == 0
        assert subprocess.run([BINARY, '--help'], capture_output=True).returncode == 0
        assert subprocess.run([BINARY], capture_output=True).returncode == 2
    print('configuration validation passed')


def balancing_tests():
    with contextlib.ExitStack() as stack:
        backends = [stack.enter_context(contextlib.closing(Backend())) for _ in range(3)]
        pool = [dict(host='127.0.0.1', port=b.port) for b in backends]
        # Equal scores keep traffic randomized. Capacity and telemetry are
        # exercised deterministically with a seeded generator in the unit tests.
        policy = dict(connection_weight=1, latency_weight=0, error_weight=0, cpu_weight=0)
        with proxy(None, upstreams=pool, policy=policy) as (port, _):
            for _ in range(90):
                status(request(port), 201)
            assert sum(len(b.requests) for b in backends) == 90
            for b in backends:
                assert b.requests
                assert all(f'Host: 127.0.0.1:{b.port}\r\n'.encode() in r for r in b.requests)
        pool[0]['disabled'] = True
        pool[1]['draining'] = True
        pool[2]['max_connections'] = 1
        backend = backends[2]
        backend.delay = .15
        with proxy(None, upstreams=pool, policy={'warmup_ms': 0}) as (port, _):
            count = len(backend.requests)
            with connect(port) as client:
                client.sendall(REQUEST)
                for _ in range(100):
                    if len(backend.requests) > count:
                        break
                    time.sleep(.002)
                status(request(port), 503)
                client.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
            time.sleep(.04)
            status(request(port), 201)

    with contextlib.closing(Backend(delay=.12)) as backend:
        pool = [dict(host='127.0.0.1', port=backend.port)]
        policy = dict(health_interval_ms=30, cooldown_ms=40, recovery_successes=2)
        with proxy(None, upstreams=pool, policy=policy) as (port, process):
            path = pathlib.Path(process.args[-1])
            config = json.loads(path.read_text())
            with connect(port) as client:
                client.sendall(REQUEST)
                for _ in range(100):
                    if backend.requests:
                        break
                    time.sleep(.002)
                config['upstreams'][0]['draining'] = True
                path.write_text(json.dumps(config))
                process.send_signal(signal.SIGHUP)
                status(receive(client), 201)
            status(request(port), 503)
            config['upstreams'][0]['draining'] = False
            path.write_text(json.dumps(config))
            process.send_signal(signal.SIGHUP)
            time.sleep(.22)
            status(request(port), 201)

    # Start with an unreachable endpoint, let active checks exclude it before
    # the first user request, then bring it up on the same port.
    with socket.socket() as listener:
        listener.bind(('127.0.0.1', 0))
        policy = dict(health_interval_ms=30, health_timeout_ms=100, health_failures=1,
                      cooldown_ms=100, recovery_successes=2, min_samples=1, error_window_ms=64)
        with proxy(listener.getsockname()[1], policy=policy, request_timeout_ms=180) as (port, _):
            time.sleep(.18)
            status(request(port), 503)
            listener.listen(32)
            time.sleep(.22)
            # TCP checks pass but the application now stalls. One real timeout
            # opens the passive circuit; no request is replayed.
            status(request(port), 504)
            status(request(port), 503)
    with contextlib.closing(Backend(b'HTTP/1.1 500 Error\r\nContent-Length: 0\r\n\r\n')) as backend:
        with proxy(backend.port, policy={'min_samples': 1}) as (port, _):
            status(request(port, REQUEST.replace(b'GET', b'POST')), 500)
            status(request(port), 503)
            assert len(backend.requests) == 1
    print('adaptive routing, saturation, cancellation, active and passive recovery gates passed')


def readiness_tests():
    ready = b'HTTP/1.1 200 OK\r\nX-Check: ' + b'a' * 450 + b'\r\n\r\n'
    unavailable = b'HTTP/1.1 503 Starting\r\nContent-Length: 0\r\n\r\n'
    application = b'HTTP/1.1 201 Created\r\nContent-Length: 0\r\n\r\n'
    probe_reply = unavailable
    slow = False

    def reply(header):
        if header.startswith(b'GET /ready?db=1 HTTP/1.1\r\n'):
            if slow:
                time.sleep(.15)
            return probe_reply
        return application

    def wait_status(port, code):
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            result = request(port)
            if result.startswith(f'HTTP/1.1 {code} '.encode()):
                return
            time.sleep(.01)
        status(result, code)

    with contextlib.closing(Backend(reply, fragmented=True)) as b:
        node = dict(host='127.0.0.1', port=b.port, readiness_path='/ready?db=1')
        policy = dict(health_interval_ms=50, health_timeout_ms=100, health_failures=2,
                      recovery_successes=2, cooldown_ms=100)
        with proxy(None, upstreams=[node], policy=policy) as (port, _):
            status(request(port), 503)
            time.sleep(.2)
            status(request(port), 503)
            assert len(b.requests) >= 2
            assert all(r.startswith(b'GET /ready?db=1 HTTP/1.1\r\n') and
                       f'Host: 127.0.0.1:{b.port}\r\n'.encode() in r for r in b.requests)
            probe_reply = ready
            wait_status(port, 201)
            probe_reply = unavailable
            wait_status(port, 503)
            probe_reply = ready
            wait_status(port, 201)
            slow = True
            wait_status(port, 503)
    print('HTTP readiness startup gate, fragmented success, failures, cooldown recovery and timeout passed')


def timing_tests():
    logs = []
    with contextlib.closing(Backend(delay=.15)) as backend:
        with proxy(backend.port, capture_log=logs) as (port, _):
            status(request(port), 201)
    lines = [line for line in logs[0].splitlines() if 'total_ms=' in line]
    assert len(lines) == 1, logs
    fields = dict(part.split('=', 1) for part in lines[0].split() if '=' in part)
    assert fields['outcome'] == '201' and fields['phase'] == 'read', fields
    assert float(fields['first_byte_ms']) >= 100, fields
    for key in ['total_ms', 'connect_ms', 'write_ms', 'read_ms']:
        assert float(fields[key]) >= 0, fields

    logs = []
    with contextlib.closing(Backend(delay=.3)) as backend:
        with proxy(backend.port, capture_log=logs, request_timeout_ms=100) as (port, _):
            status(request(port), 504)
    assert 'outcome=504 timeout=exchange phase=read' in logs[0], logs
    assert 'first_byte_ms=na read_ms=na' in logs[0], logs
    logs = []
    with proxy(free_port(), capture_log=logs) as (port, _):
        status(request(port), 502)
    assert 'outcome=502 phase=connect' in logs[0], logs
    assert 'connect_ms=na write_ms=na' in logs[0], logs
    print('slow response timing, response timeout and connect failure diagnostics passed')


def worker_tests():
    from concurrent.futures import ThreadPoolExecutor
    with contextlib.closing(Backend(response=b'HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 0\r\n\r\n')) as backend:
        with proxy(backend.port, workers=2, policy={"warmup_ms": 0}, rate_limit_enabled=True, capacity=6,
                   refill_per_second=.01, identity_idle_seconds=1000) as (port, process):
            assert len(os.listdir(f'/proc/{process.pid}/task')) == 2
            with ThreadPoolExecutor(8) as clients:
                codes = [int(r.split()[1]) for r in clients.map(request, [port] * 24)]
            assert codes.count(200) == 6 and codes.count(429) == 18, codes
        with proxy(backend.port, workers=2, max_connections=1) as (port, _):
            with connect(port) as first, connect(port) as second:
                first.sendall(REQUEST[:-2])
                second.sendall(REQUEST)
                first.sendall(REQUEST[-2:])
                status(receive(first), 200)
                status(receive(second), 200)
    print('two workers share rate and connection limits, queued requests complete')


def keepalive_tests():
    from concurrent.futures import ThreadPoolExecutor
    with socket.socket() as server, ThreadPoolExecutor(1) as client:
        server.bind(('127.0.0.1', 0))
        server.listen()
        server.settimeout(3)
        with proxy(server.getsockname()[1], workers=1) as (port, _):
            pending = client.submit(request, port)
            with server.accept()[0] as stream:
                stream.settimeout(3)
                for i, directive in enumerate((b'keep-alive', b'Close')):
                    data = b''
                    while b'\r\n\r\n' not in data:
                        part = stream.recv(4096)
                        assert part
                        data += part
                    assert b'Connection: keep-alive' in data
                    stream.sendall(b'HTTP/1.1 200 OK\r\nConnection: ' + directive +
                                   b'\r\nContent-Length: 1\r\n\r\n' + bytes([65 + i]))
                    assert pending.result().endswith(bytes([65 + i]))
                    if not i:
                        pending = client.submit(request, port)
                assert stream.recv(1) == b''
    print('upstream socket reuse and Connection: close passed')


def main():
    worker_tests()
    keepalive_tests()
    config_tests()
    timing_tests()
    balancing_tests()
    readiness_tests()
    backend = Backend()
    try:
        with proxy(backend.port) as (port, _):
            response = request(port)
            status(response, 201)
            assert response.endswith(b'hello') and b'x-test: yes' in response
            assert b'hidden' not in response and response.count(b'set-cookie:') == 2
            assert f'Host: 127.0.0.1:{backend.port}'.encode() in backend.requests[-1]
            count = len(backend.requests)
            for h in [b'Content-Length: 1\r\nContent-Length: 2', b'Content-Length: 0\r\nContent-Length: 0', b'Transfer-Encoding: chunked', b'Transfer-Encoding: chunked\r\nContent-Length: 0', b'Content-Length: 1, 1', b'Connection: content-length', b' Bad: fold', b'X: bad\nline']:
                status(request(port, b'POST / HTTP/1.1\r\nHost: x\r\n' + h + b'\r\n\r\n'), 400)
            status(request(port, b'CONNECT x:80 HTTP/1.1\r\nHost: x\r\n\r\n'), 501)
            status(request(port, b'POST / HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\n\r\n'), 417)
            status(request(port, b'GET / HTTP/1.1\r\nHost: x\r\nX: ' + b'a' * 17000), 431)
            status(request(port, b'POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 1048577\r\n\r\n'), 413)
            assert len(backend.requests) == count
            # A partial header must not open an upstream connection.
            with connect(port) as s:
                s.sendall(b'GET / HTTP/1.1\r\nHost: x\r\n')
                time.sleep(.05)
                assert len(backend.requests) == count
            body = bytes(range(256)) * 1024
            status(request(port, b'POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 262144\r\n\r\n' + body, True), 201)
            assert backend.requests[-1].endswith(body)
            # TCP write-half-close still permits a response.
            with connect(port) as s:
                s.sendall(REQUEST)
                s.shutdown(socket.SHUT_WR)
                status(receive(s), 201)
        with proxy(backend.port, rate_limit_enabled=True, capacity=1, refill_per_second=.001, identity_idle_seconds=1000) as (port, _):
            status(request(port), 201)
            count = len(backend.requests)
            denied = request(port, REQUEST.replace(b'Host:', b'X-Forwarded-For: 8.8.8.8\r\nHost:'))
            status(denied, 429)
            assert b'Retry-After:' in denied and len(backend.requests) == count
        print('forwarding, framing, request fragmentation, half-close, and rate limiting passed')
    finally:
        backend.close()

    with proxy(free_port()) as (port, _):
        status(request(port), 502)
    backend = Backend(delay=.5)
    try:
        with proxy(backend.port, request_timeout_ms=150) as (port, _):
            status(request(port), 504)
        with proxy(backend.port, request_timeout_ms=150) as (port, _):
            status(request(port, b'GET / HTTP/1.1\r\n'), 408)
    finally:
        backend.close()
    print('connection refusal and request/upstream timeouts passed')

    for raw in [b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n', b'HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\nx', b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 0\r\n\r\n', b'HTTP/1.1 200 OK\r\n\r\nclose body', b'HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nx']:
        backend = Backend(raw)
        try:
            with proxy(backend.port) as (port, _):
                status(request(port), 502)
        finally:
            backend.close()
    body = bytes(range(256)) * 2048
    backend = Backend(b'HTTP/1.1 200 OK\r\nContent-Length: 524288\r\n\r\n' + body, fragmented=True)
    try:
        with proxy(backend.port, request_timeout_ms=5000) as (port, process):
            baseline = len(os.listdir(f'/proc/{process.pid}/fd'))
            for _ in range(30):
                with connect(port) as s:
                    s.sendall(b'GET / HTTP/1.1\r\n')
            time.sleep(.15)
            assert len(os.listdir(f'/proc/{process.pid}/fd')) <= baseline + 1
            with connect(port) as s:
                s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 32768)
                s.sendall(REQUEST)
                time.sleep(.7)
                result = receive(s)
                status(result, 200)
                assert result.split(b'\r\n\r\n', 1)[1] == body
            # Reset while the upstream is active; both descriptors must be reclaimed.
            with connect(port) as s:
                s.sendall(REQUEST)
                time.sleep(.03)
                s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
            time.sleep(.7)
            assert len(os.listdir(f'/proc/{process.pid}/fd')) <= baseline + 1
    finally:
        backend.close()
    print('upstream framing, response fragmentation, slow consumer, and disconnect cleanup passed')

    backend = Backend(delay=.2)
    try:
        with proxy(backend.port, shutdown_timeout_ms=1000) as (port, process):
            with connect(port) as s:
                s.sendall(REQUEST)
                for _ in range(100):
                    if backend.requests:
                        break
                    time.sleep(.005)
                process.send_signal(signal.SIGTERM)
                status(receive(s), 201)
                process.wait(timeout=2)
        with proxy(backend.port, shutdown_timeout_ms=100, request_timeout_ms=5000) as (port, process):
            with connect(port) as s:
                s.sendall(b'GET / HTTP/1.1\r\n')
                time.sleep(.03)
                start = time.monotonic()
                process.send_signal(signal.SIGINT)
                time.sleep(.05)
                try:
                    connect(port).close()
                    raise AssertionError('listener still accepting during drain')
                except OSError:
                    pass
                process.wait(timeout=1)
                assert time.monotonic() - start < 1
                assert receive(s) == b''
    finally:
        backend.close()
    print('graceful SIGTERM completion and bounded SIGINT drain passed')


if __name__ == '__main__':
    if '--config-only' in sys.argv[2:]:
        config_tests()
    else:
        main()
