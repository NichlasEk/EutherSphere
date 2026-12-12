"""Public lockstep gateway behind a local HTTPS proxy, or LAN/PC bridge."""
import argparse
import asyncio
import contextlib
import os
import ssl
import struct
import time
from pathlib import Path

from websockets.asyncio.client import connect
from websockets.asyncio.server import serve
from websockets.exceptions import ConnectionClosed, WebSocketException
from relay import Discovery

PATH = "/euthersphere/v1"
HEADER = struct.Struct("<IHHI")
MAX = 8192
CLIENT = {1, 3, 16, 18, 19, 20, 22, 23, 24, 26, 27, 28, 29, 32}
OPTIONS = dict(compression=None, max_size=MAX + HEADER.size, max_queue=8,
               open_timeout=6, close_timeout=2, ping_interval=20, ping_timeout=20)


class Budget:
    def __init__(self, burst, rate):
        self.burst = self.left = burst
        self.rate = rate
        self.last = time.monotonic()

    def take(self, amount=1):
        now = time.monotonic()
        self.left = min(self.burst, self.left + (now - self.last) * self.rate)
        self.last = now
        if self.left < amount:
            return False
        self.left -= amount
        return True


def unpack(header):
    magic, version, kind, size = HEADER.unpack(header)
    if magic != 0x53455545 or version != 1 or size > MAX:
        raise ValueError("Invalid protocol header")
    return kind, size


async def to_ws(reader, ws):
    while True:
        header = await reader.readexactly(HEADER.size)
        _, size = unpack(header)
        data = await reader.readexactly(size)
        await asyncio.wait_for(ws.send(header + data), 15)


async def to_tcp(ws, writer, public):
    packets, traffic, joins = Budget(240, 120), Budget(524288, 262144), Budget(8, 1)
    first = True
    while True:
        data = await asyncio.wait_for(ws.recv(), 10 if first else 180)
        if not isinstance(data, bytes) or len(data) < HEADER.size:
            raise ValueError("Expected binary packet")
        kind, size = unpack(data[:HEADER.size])
        if len(data) != HEADER.size + size:
            raise ValueError("Invalid packet size")
        if public:
            if kind not in CLIENT or (kind == 1) != first or (first and size != 68):
                raise ValueError("Expected a single initial hello")
            if kind == 18 and (size < 164 or data[12] & 31 != 1):
                raise ValueError("Lockstep rooms only")
            if not packets.take() or not traffic.take(len(data)):
                raise ValueError("Traffic limit")
            if kind in (18, 19, 26, 29) and not joins.take():
                raise ValueError("Room request limit")
        first = False
        writer.write(data)
        await asyncio.wait_for(writer.drain(), 15)


async def exchange(reader, writer, ws, public):
    jobs = [asyncio.create_task(to_ws(reader, ws)), asyncio.create_task(to_tcp(ws, writer, public))]
    try:
        await asyncio.wait(jobs, return_when=asyncio.FIRST_COMPLETED)
    finally:
        for job in jobs:
            job.cancel()
        await asyncio.gather(*jobs, return_exceptions=True)


async def gateway(args):
    # Only the local reverse proxy should connect here. No forwarded IP trust.
    active = 0
    opens = Budget(48, 8)
    key = Path(args.invite_file).read_text().strip() if args.invite_file else None
    if key is not None and not (32 <= len(key) <= 128 and key.isascii()):
        raise ValueError("Invalid pilot key")

    async def accept(ws):
        nonlocal active
        if ws.request.path != PATH or active >= 48 or not opens.take():
            await ws.close(1008)
            return
        active += 1
        writer = None
        try:
            if key is not None:
                import hmac
                challenge = os.urandom(32)
                await ws.send(challenge)
                proof = await asyncio.wait_for(ws.recv(), 5)
                if not isinstance(proof, bytes) or not hmac.compare_digest(
                        proof, hmac.digest(key.encode(), challenge, "sha256")):
                    await ws.close(1008)
                    return
            reader, writer = await asyncio.wait_for(asyncio.open_connection("127.0.0.1", args.base), 3)
            await ws.send("ready")
            await exchange(reader, writer, ws, True)
        except (OSError, ConnectionClosed):
            pass
        finally:
            if writer:
                writer.close()
            active -= 1

    async with serve(accept, "127.0.0.1", args.port, origins=[None], **OPTIONS):
        print("READY gateway", flush=True)
        await asyncio.Future()


async def bridge(args):
    context = ssl.create_default_context(cafile=args.ca)
    uri = f"wss://{args.remote}:{args.port}{PATH}"

    @contextlib.asynccontextmanager
    async def session():
        async with connect(uri, ssl=context, proxy=None, **OPTIONS) as ws:
            reply = await asyncio.wait_for(ws.recv(), 5)
            if args.invite_file:
                import hmac
                if not isinstance(reply, bytes) or len(reply) != 32:
                    raise ValueError("Expected pilot challenge")
                key = Path(args.invite_file).read_text().strip()
                await ws.send(hmac.digest(key.encode(), reply, "sha256"))
                reply = await asyncio.wait_for(ws.recv(), 5)
            if reply != "ready":
                raise ValueError("Gateway unavailable or invitation required")
            yield ws

    async with session():
        pass
    active = 0

    async def forward(reader, writer):
        nonlocal active
        active += 1
        try:
            if active <= 16:
                async with session() as ws:
                    await exchange(reader, writer, ws, False)
        except (OSError, WebSocketException, ValueError):
            pass
        finally:
            active -= 1
            writer.close()

    bind = "0.0.0.0" if args.lan else "127.0.0.1"
    async with await asyncio.start_server(forward, bind, args.local_port):
        if args.lan:
            await asyncio.get_running_loop().create_datagram_endpoint(
                lambda: Discovery(args.local_port), local_addr=(bind, args.discover_port))
        print(f"READY bridge {bind}:{args.local_port}", flush=True)
        await asyncio.Future()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    modes = parser.add_subparsers(dest="mode", required=True)
    server = modes.add_parser("serve")
    server.add_argument("--base", type=int, default=35400)
    server.add_argument("--port", type=int, default=35404)
    client = modes.add_parser("bridge")
    client.add_argument("--port", type=int, default=443)
    client.add_argument("--remote", required=True)
    client.add_argument("--ca")
    client.add_argument("--lan", action="store_true")
    client.add_argument("--local-port", type=int, default=24811)
    client.add_argument("--discover-port", type=int, default=24812)
    for mode in (server, client):
        mode.add_argument("--invite-file")
    args = parser.parse_args()
    try:
        asyncio.run(gateway(args) if args.mode == "serve" else bridge(args))
    except (OSError, WebSocketException, ValueError) as error:
        parser.exit(1, f"Transport unavailable: {error}\n")
