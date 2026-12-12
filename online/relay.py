"""TLS transport for EutherSphere TCP lockstep. Python 3.11+."""
import argparse
import asyncio
import contextlib
import os
import signal
import ssl
import struct


class Discovery(asyncio.DatagramProtocol):
    def __init__(self, port):
        self.response = struct.pack("<I6H32s", 0x52534555, 1, port, 0, 0, 0, 0, b"EutherSphere Online")

    def connection_made(self, transport):
        self.transport = transport

    def datagram_received(self, data, addr):
        if data == struct.pack("<IHH", 0x51534555, 1, 0):
            self.transport.sendto(self.response, addr)


async def pump(reader, writer):
    while chunk := await asyncio.wait_for(reader.read(32768), 180):
        writer.write(chunk)
        await asyncio.wait_for(writer.drain(), 15)


async def main(args):
    loop = asyncio.get_running_loop()
    stop = asyncio.Event()
    for sig in (signal.SIGTERM, signal.SIGINT):
        loop.add_signal_handler(sig, stop.set)
    process = discovery = None
    inbound = outbound = None
    bind = "127.0.0.1"
    if args.mode == "serve":
        inbound = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        inbound.load_cert_chain(args.cert, args.key)
        host, port = bind, args.base
        bind, listen = "0.0.0.0", args.port
    else:
        outbound = ssl.create_default_context(cafile=args.ca)
        host, port = args.remote, args.port
        listen = args.local_port
        if args.lan:
            bind = "0.0.0.0"

    async def connect():
        return await asyncio.wait_for(asyncio.open_connection(host, port, ssl=outbound), 8)

    clients = set()

    async def forward(reader, writer):
        if len(clients) >= 64:
            writer.close()
            return
        task = asyncio.current_task()
        clients.add(task)
        upstream = None
        jobs = []
        try:
            source, upstream = await connect()
            jobs = [asyncio.create_task(pump(reader, upstream)),
                    asyncio.create_task(pump(source, writer))]
            await asyncio.wait(jobs, return_when=asyncio.FIRST_COMPLETED)
        except OSError as err:
            print("Connection failed", err, flush=True)
        finally:
            for job in jobs:
                job.cancel()
            writer.close()
            if upstream:
                upstream.close()
            await asyncio.gather(*jobs, return_exceptions=True)
            clients.discard(task)

    try:
        if inbound:
            options = []
            for offset, kind in enumerate(("tcp", "udp", "discover", "http")):
                options.extend(["--" + kind + "-port", str(port + offset)])
            process = await asyncio.create_subprocess_exec(
                args.relay, *options, env=dict(os.environ, ES_LOOPBACK_ONLY="1"))
            for _ in range(50):
                await asyncio.sleep(.05)
                if process.returncode is not None:
                    raise SystemExit("Local relay failed to start")
                try:
                    _, probe = await connect()
                    probe.close()
                    break
                except ConnectionRefusedError:
                    continue
            else:
                raise SystemExit("Local relay unavailable")
        else:
            _, probe = await connect()  # Check certificate before advertising the bridge.
            probe.close()
            if args.lan:
                discovery, _ = await loop.create_datagram_endpoint(
                    lambda: Discovery(listen), local_addr=(bind, args.discover_port))

        async with await asyncio.start_server(forward, bind, listen, ssl=inbound,
                                             ssl_handshake_timeout=6 if inbound else None):
            print(f"READY {args.mode} {bind}:{listen}", flush=True)
            if process:
                await asyncio.wait([asyncio.create_task(process.wait()), asyncio.create_task(stop.wait())],
                                   return_when=asyncio.FIRST_COMPLETED)
                if not stop.is_set():
                    raise SystemExit("Local relay exited")
            else:
                await stop.wait()
    finally:
        if discovery:
            discovery.close()
        for task in clients:
            task.cancel()
        await asyncio.gather(*clients, return_exceptions=True)
        if process and process.returncode is None:
            process.terminate()
            await process.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="mode", required=True)
    serve = modes.add_parser("serve")
    serve.add_argument("--relay", default="build/euthersphere-server")
    serve.add_argument("--base", type=int, default=24800)
    serve.add_argument("--cert", required=True)
    serve.add_argument("--key", required=True)
    bridge = modes.add_parser("bridge")
    bridge.add_argument("--remote", required=True)
    bridge.add_argument("--ca")
    bridge.add_argument("--lan", action="store_true", help="Advertise on a trusted LAN for PS4")
    bridge.add_argument("--local-port", type=int, default=24800)
    bridge.add_argument("--discover-port", type=int, default=24802)
    for mode in (serve, bridge):
        mode.add_argument("--port", type=int, default=24443)
    try:
        asyncio.run(main(parser.parse_args()))
    except OSError as error:
        parser.exit(1, f"Transport unavailable: {error}\n")
