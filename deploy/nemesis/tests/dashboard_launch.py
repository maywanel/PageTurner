"""Verify the integrated dashboard command, telemetry wiring and cleanup."""
import json
import pathlib
import signal
import socket
import subprocess
import tempfile
import time
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[1]


def free_port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


with tempfile.TemporaryDirectory() as tmp:
    config = json.loads((ROOT / 'conf/nemesis.json').read_text())
    config['lb_config'] = str(ROOT / 'LB.conf')
    config['listen_port'] = free_port()
    config['listen_address'] = '127.0.0.1'
    config['upstreams'] = [{'host': '127.0.0.1', 'port': free_port()}]
    path = pathlib.Path(tmp) / 'config with spaces.json'
    path.write_text(json.dumps(config))
    command = [str(ROOT / 'nemesis'), '--config', str(path), '--dashboard']
    for invalid in ['0', '65536', 'abc', '80x']:
        assert subprocess.run(command + [invalid], capture_output=True).returncode != 0
    port = free_port()
    process = subprocess.Popen(command + [str(port)], cwd=tmp, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        deadline = time.monotonic() + 12
        while True:
            assert process.poll() is None
            try:
                with urllib.request.urlopen(f'http://127.0.0.1:{port}/api/samples', timeout=1) as response:
                    if json.load(response):
                        break
            except OSError:
                pass
            assert time.monotonic() < deadline
            time.sleep(.05)
        children = pathlib.Path(f'/proc/{process.pid}/task/{process.pid}/children').read_text().split()
        assert len(children) == 1
        process.send_signal(signal.SIGTERM)
        process.wait(timeout=5)
        assert process.returncode == 0
        assert not pathlib.Path('/proc/' + children[0]).exists()
    finally:
        if process.poll() is None:
            process.terminate()
            process.wait(timeout=5)
    with socket.socket() as occupied:
        port = free_port()
        occupied.bind(('127.0.0.1', port))
        occupied.listen()
        assert subprocess.run(command + [str(port)], capture_output=True, timeout=12).returncode != 0
print('Integrated launch, telemetry, CLI validation, busy port and shutdown passed')
