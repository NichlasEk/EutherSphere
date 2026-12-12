"""Isolated round trips for public and invite-only gateway modes."""
import asyncio
import contextlib
import os
from pathlib import Path
import socket
import sys
import tempfile
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "online"))
from wss import Budget, HEADER, PATH, gateway, unpack
from websockets.asyncio.client import connect
from websockets.exceptions import ConnectionClosed


async def echo(reader, writer):
    try:
        while packet := await reader.read(8192):
            writer.write(packet)
            await writer.drain()
    finally:
        writer.close()


async def run():
    limit = Budget(2, 0)
    assert limit.take() and limit.take() and not limit.take()
    hello = HEADER.pack(0x53455545, 1, 1, 68) + bytes(68)
    assert unpack(hello[:12]) == (1, 68)
    async with await asyncio.start_server(echo, "127.0.0.1", 0) as backend:
        with tempfile.TemporaryDirectory() as tmp:
            key = Path(tmp) / "invite"
            key.write_text(os.urandom(32).hex())
            for invite in (None, key):
                with socket.socket() as sock:
                    sock.bind(("127.0.0.1", 0))
                    port = sock.getsockname()[1]
                args = SimpleNamespace(base=backend.sockets[0].getsockname()[1],
                                       port=port, invite_file=invite)
                task = asyncio.create_task(gateway(args))
                uri = f"ws://127.0.0.1:{port}{PATH}"
                try:
                    for _ in range(50):
                        await asyncio.sleep(.02)
                        if task.done():
                            task.result()
                        try:
                            ws = await connect(uri, proxy=None)
                            break
                        except ConnectionRefusedError:
                            continue
                    else:
                        raise TimeoutError("Gateway startup")
                    async with ws:
                        if invite:
                            import hmac
                            nonce = await ws.recv()
                            await ws.send(hmac.digest(key.read_bytes(), nonce, "sha256"))
                        assert await ws.recv() == "ready"
                        await ws.send(hello)
                        assert await ws.recv() == hello
                    if invite:
                        async with connect(uri, proxy=None) as ws:
                            await ws.recv()
                            await ws.send(bytes(32))
                            try:
                                await ws.recv()
                            except ConnectionClosed as err:
                                assert err.rcvd.code == 1008
                            else:
                                raise AssertionError("Wrong pilot key accepted")
                finally:
                    task.cancel()
                    with contextlib.suppress(asyncio.CancelledError):
                        await task
    print("Public, private, incorrect invitation, and budget checks passed")


asyncio.run(asyncio.wait_for(run(), 10))
