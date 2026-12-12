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
