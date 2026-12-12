# EutherSphere

**EutherSphere** is a 100% clean-room, zero-dependency **C99 cross-play networking middleware** connecting **PC** and **PlayStation 4 (homebrew/recomp)** games over LAN and Internet.

Built to power classic PC-to-PS4 ports — starting with **StarCraft II: Wings of Liberty (`SC2_2_PS4`)** and extending cleanly to RTS, Virtual LAN, and Client/Server titles (*StarCraft I*, *Submarine Titans*, *Dungeon Keeper 2*, *Dark Messiah*, *Jazz Jackrabbit 2*, and more).

---

## Why EutherSphere?

Classic PC games rely on legacy networking layers (Battle.net, DirectPlay, GameSpy, WinSock LAN broadcasts) that no longer exist or don't translate to PlayStation 4. EutherSphere solves this once, generically:

- **Pure C99 Server (`euthersphere-server`):** Compiles with zero external dependencies on Linux, macOS, Windows, Raspberry Pi, or **even directly on a PS4**.
- **Portable C99 Client SDK (`libeuthersphere`):** Drop-in header + source supporting POSIX sockets, Winsock2, and PS4 OpenOrbis (`sceNet`).
- **Three Pluggable Netcode Modes:**
  1. **`LOCKSTEP`** — Deterministic turn-barrier + command-bundle broadcast + state-hash desync detection (*StarCraft II, StarCraft I, Submarine Titans*).
  2. **`VIRTUAL_LAN`** — Virtual LAN packet relay so legacy broadcast/peer-to-peer LAN games see PC and PS4 on the same virtual switch (*Dungeon Keeper 2, Jazz Jackrabbit 2*).
  3. **`RELAY`** — Low-latency Client/Server datagram relay (*Dark Messiah*, etc.).
- **Embedded Live Web Dashboard:** Built-in HTTP status & lobby monitor (`http://<server>:24880/`) + JSON API (`/api/status`) showing connected `[PS4]` and `[PC]` players, rooms, modes, and tick rates.
- **100% Zero-Copyright:** Clean-room protocol and implementation; contains zero proprietary game assets or protocols.

---

## Architecture

```
  +----------------------+          +----------------------+
  |   PC Client / Port   |          |  PS4 Port (Orbis)    |
  |  (e.g. sc2_recomp)   |          |  (e.g. SC2_2_PS4)    |
  +----------+-----------+          +----------+-----------+
             | Game Adapter                    | Game Adapter
             | (e.g. adapters/sc2)             | (e.g. adapters/sc2)
             v                                 v
  +----------+-----------+          +----------+-----------+
  |   libeuthersphere    |          |   libeuthersphere    |
  | (POSIX / Winsock2)   |          | (PS4 sceNet / POSIX) |
  +----------+-----------+          +----------+-----------+
             | TCP :24800 (Lobby/Control/Lockstep)         |
             | UDP :24801 (Low-latency Gameplay Relay)     |
             +-------------------+-------------------------+
                                 v
                  +--------------+---------------+
                  |     euthersphere-server      |
                  |  - Rooms, Presence & Chat    |
                  |  - Map SHA-256 Verification  |
                  |  - Lockstep Turn Barrier     |
                  |  - Virtual LAN / UDP Relay   |
                  |  - HTTP Dashboard (:24880)   |
                  +------------------------------+
```

---

## Quick Start

### Build everything (Server + C99 SDK + Integration Tests)
```bash
make
```

### Run the EutherSphere Server
```bash
./build/euthersphere-server
# TCP Control : 0.0.0.0:24800
# UDP Relay   : 0.0.0.0:24801
# Web UI      : http://localhost:24880/
```

### Run the PC <-> PS4 Lockstep & Virtual LAN Test
```bash
make test
```

---

## Repository Structure

| Path | Description |
|---|---|
| `include/euthersphere_proto.h` | Shared C99 binary wire protocol & little-endian helpers |
| `server/es_server.c` | Pure C99 multi-mode server + embedded HTTP dashboard |
| `sdk/c/euthersphere.h` | Public C99 Client SDK API (PC + PS4) |
| `sdk/c/euthersphere.c` | Portable C99 Client SDK implementation |
| `adapters/sc2/` | StarCraft II (`SC2_2_PS4`) Battle.net shim adapter interface |
| `tests/test_lockstep.c` | Automated PC ↔ PS4 lockstep, desync, and Virtual LAN test suite |
| `docs/PROTOCOL.md` | Full binary wire protocol and JSON API specification |

---

## Roadmap

- [x] **v0.1 Core:** Pure C99 server (TCP control, UDP relay, embedded Web Dashboard), C99 Client SDK, `LOCKSTEP` + `VIRTUAL_LAN` + `RELAY` modes, automated PC ↔ PS4 test suite.
- [ ] **v0.2 StarCraft II Adapter (Step 1):** Hook `SC2_2_PS4` Battle.net shim (`0xF20F0000`) for `sc2_recomp` (PC) ↔ `sc2_recomp` (PS4) 1v1 / 2v2 skirmish & custom maps.
- [ ] **v0.3 LAN Auto-Discovery:** UDP broadcast beacon so PS4 clients auto-detect a local PC EutherSphere server with zero IP typing.
- [ ] **v0.4 Original Windows SC2 Bridge (Step 2):** Clean-room proxy DLL bridging retail Windows `SC2.exe` to EutherSphere rooms.
- [ ] **v0.5 Multi-Game Adapters:** `sc1-bw`, `subtitans`, `dk2`, `dark-messiah`, `jazz2`.

## License

MIT License — see [LICENSE](LICENSE).

See [Online alpha](online/README.md) for the TLS service and console bridge.
