# EutherSphere Online alpha

One Linux server runs the C relay on loopback behind a TLS listener. The container has no game data. For a private pilot, provide a certificate for your DNS name and its key as fullchain.pem and privkey.pem in a dedicated directory readable by container UID 10001. Keep the key outside the checkout.

    ES_TLS_DIR=/absolute/path/to/tls docker compose up -d --build

Expose TCP 24443 only. Restart after certificate rotation. For a native test with Python 3.11+ on Linux, from the repository root use

    make
    python3 online/relay.py serve --cert /path/fullchain.pem --key /path/privkey.pem

Each player runs a bridge on their computer with the same server name, replacing the example below.

    python3 online/relay.py bridge --remote play.example.org

Connect the game to 127.0.0.1:24800. For a console, add --lan on one computer per trusted LAN and leave that computer running. This exposes TCP 24800 and UDP discovery 24802 on all local IPv4 interfaces. Keep them on the private network. Stop any other EutherSphere LAN relay first. The console-to-bridge hop is plaintext. The bridge verifies the remote certificate against system trust or a CA file supplied via --ca. Only TCP game traffic crosses the tunnel. Rooms live in memory. Restarting ends matches.

Run tests/online.sh with OpenSSL, timeout and Python 3.11+ on an isolated test network. It temporarily binds 35565 and 35570/35572, rejects an untrusted certificate and runs the C test peers through TLS.

Invite codes hide rooms from listings and are easy to guess. For now restrict the server to invited testers. There is no account authentication, abuse protection for public matchmaking, saved game recovery or reconnect. The server sees all game traffic. The 64-client cap applies after TLS negotiation.

## Public WebSocket transport

The public alpha accepts lockstep clients at `wss://apothictech.se/euthersphere/v1`.
A room code selects a room. Anyone with the code may try to join. Use a
nickname and avoid sensitive information. The HTTPS proxy terminates TLS.
An interruption can end the current match. There is no account system,
automatic reconnect, or saved match recovery.

On a trusted PS4 LAN, use Python 3.11+ with `websockets>=17,<18` installed
in a virtual environment. Start one bridge per network.

    python online/wss.py bridge --remote apothictech.se --lan --local-port 24810 --discover-port 24812

The SC2 EutherPort launcher supplies these options. Keep the LAN ports
private. The console link is unencrypted. Omit the LAN options for a
private client on 127.0.0.1:24811. Legacy direct TLS remains available.

### Service layout

Build `make build/euthersphere-server` as an ordinary user. Place the
binary, online/wss.py, online/relay.py and the installed websockets
package directory under /opt/euthersphere, readable by the service and
writable only by root. Install the two units from online/systemd and
enable both. Each service runs with a separate dynamic identity. Ports
35400 through 35404 are for loopback only. Keep the status API private.
Route only the game endpoint from your HTTPS site, for example in Caddy

    @eutherSphereGame {
        host apothictech.se
        path /euthersphere/v1
        method GET
        header Upgrade websocket
    }
    handle @eutherSphereGame {
        reverse_proxy 127.0.0.1:35404
    }

Validate the site configuration before reload. Run `python tests/test_wss.py`
for isolated checks. WSS carries one binary protocol packet per message.
The gateway admits up to 48 concurrent sessions, limits new admissions
globally and bounds traffic and room operations per connection. It does
not accept VLAN frames. The limits apply after the HTTP upgrade. Monitor
load and apply additional traffic controls at the edge for larger events.
A service restart disconnects players and a relay restart clears rooms.

For a separate private gateway, supply `--invite-file` to both ends with
the same random 32–128 character ASCII key in protected files. The
challenge is per session. The public deployment omits this option.
