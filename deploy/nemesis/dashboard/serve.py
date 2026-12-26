"""Serve the read-only Nemesis monitor and stream local telemetry to browsers."""
import argparse
import asyncio
from collections import deque
from contextlib import suppress
import json
import os
import signal
from pathlib import Path
import socket
import tempfile

from aiohttp import web

ROOT = Path(__file__).resolve().parent
ASSETS = ('index.html', 'app.js', 'style.css', 'recording.json', 'assets/emblem.svg',
          'assets/button.css', 'assets/select.css', 'assets/daisyui-LICENSE')


async def serve(port, ready_fd=None):
    history = deque(maxlen=121)
    clients = {}

    def snapshot():
        return {'type': 'history', 'samples': list(history)}

    def receive():
        try:
            sample = json.loads(sock.recv(131072))
            if not isinstance(sample, dict) or not isinstance(sample.get('instance'), str) or not isinstance(sample.get('nodes'), list):
                return
        except (ValueError, BlockingIOError):
            return
        restarted = bool(history) and history[-1]['instance'] != sample['instance']
        if restarted:
            history.clear()
        history.append(sample)
        for queue in clients:
            if queue.full():
                queue.get_nowait()
                queue.put_nowait(snapshot())
            else:
                queue.put_nowait(snapshot() if restarted else {'type': 'sample', 'sample': sample})

    async def stream(request):
        if request.headers.get('Origin') not in (None, f'http://127.0.0.1:{bound_port}', f'http://localhost:{bound_port}'):
            raise web.HTTPForbidden()
        ws = web.WebSocketResponse(heartbeat=20, max_msg_size=4096)
        await ws.prepare(request)
        queue = asyncio.Queue(maxsize=1)
        clients[queue] = ws
        queue.put_nowait(snapshot())

        async def send():
            while True:
                await ws.send_json(await queue.get())

        sender = asyncio.create_task(send())
        try:
            async for _ in ws:
                await ws.close(code=1008, message=b'Read-only telemetry')
        finally:
            clients.pop(queue, None)
            sender.cancel()
            with suppress(asyncio.CancelledError, ConnectionError):
                await sender
        return ws

    async def samples(request):
        return web.json_response(list(history), headers={'Cache-Control': 'no-store'})

    async def asset(request):
        path = request.path.lstrip('/') or 'index.html'
        if path not in ASSETS:
            raise web.HTTPNotFound()
        return web.FileResponse(ROOT / path)

    async def shutdown(app):
        await asyncio.gather(*(ws.close(code=1001) for ws in list(clients.values())))

    app = web.Application()
    app.on_shutdown.append(shutdown)
    app.router.add_get('/ws', stream)
    app.router.add_get('/api/samples', samples)
    app.router.add_get('/{path:.*}', asset)
    runner = web.AppRunner(app)
    with tempfile.TemporaryDirectory(prefix='nemesis-monitor-') as tmp, socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
        address = str(Path(tmp) / 'telemetry.sock')
        sock.bind(address)
        sock.setblocking(False)
        await runner.setup()
        loop = asyncio.get_running_loop()
        loop.add_reader(sock.fileno(), receive)
        stopped = asyncio.Event()
        loop.add_signal_handler(signal.SIGTERM, stopped.set)
        try:
            await web.TCPSite(runner, os.getenv('NEMESIS_DASHBOARD_HOST', '127.0.0.1'), port).start()
            bound_port = runner.addresses[0][1]
            if ready_fd is not None:
                os.write(ready_fd, (address + '\n').encode())
                os.close(ready_fd)
            print(f'Dashboard: http://127.0.0.1:{bound_port}', flush=True)
            if ready_fd is None:
                print(f'Live proxy: NEMESIS_MONITOR_SOCKET={address} ./nemesis --config conf/nemesis.json', flush=True)
            await stopped.wait()
        finally:
            loop.remove_reader(sock.fileno())
            await runner.cleanup()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', type=int, default=8081)
    parser.add_argument('--ready-fd', type=int, help=argparse.SUPPRESS)
    args = parser.parse_args()
    try:
        asyncio.run(serve(args.port, args.ready_fd))
    except KeyboardInterrupt:
        pass
