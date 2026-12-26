"""Loopback smoke test for the live dashboard stream. Run from the repo root."""
import asyncio
import json
import socket
import sys

from aiohttp import ClientSession, WSServerHandshakeError


async def check():
    proc = await asyncio.create_subprocess_exec(
        sys.executable, 'dashboard/serve.py', '--port', '0', stdout=asyncio.subprocess.PIPE)
    try:
        url = (await proc.stdout.readline()).decode().split()[1]
        address = (await proc.stdout.readline()).decode().split('=', 1)[1].split()[0]
        async with ClientSession() as session:
            try:
                await session.ws_connect(url+'/ws', origin='http://unrelated.example')
            except WSServerHandshakeError as exc:
                assert exc.status == 403
            else:
                raise AssertionError('foreign browser origin accepted')
            with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
                sample = {'instance': 'first', 'uptime': 1000, 'nodes': []}
                async with session.ws_connect(url+'/ws', origin=url) as client:
                    assert await client.receive_json() == {'type': 'history', 'samples': []}
                    sock.sendto(json.dumps(sample).encode(), address)
                    assert await client.receive_json() == {'type': 'sample', 'sample': sample}
                async with session.ws_connect(url+'/ws') as client:
                    assert (await client.receive_json())['samples'] == [sample]
                    sample = dict(sample, instance='restarted')
                    sock.sendto(json.dumps(sample).encode(), address)
                    assert await client.receive_json() == {'type': 'history', 'samples': [sample]}
    finally:
        proc.terminate()
        await proc.wait()


if __name__ == '__main__':
    asyncio.run(asyncio.wait_for(check(), timeout=10))
    print('WebSocket delivery, history, restart and origin checks passed')
