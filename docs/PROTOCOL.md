# EutherSphere Wire Protocol Specification (v1)

All multi-byte integers are **little-endian**. Strings are UTF-8, NUL-padded in fixed fields or length-prefixed in variable payloads.

## 1. Transport Ports (Defaults)

| Service | Protocol | Default Port | Purpose |
|---|---|---|---|
| Control / Lobby / Reliable Lockstep | TCP | `24800` | Handshake, rooms, chat, ready check, lockstep turn barrier, reliable VLAN |
| Gameplay Relay | UDP | `24801` | Low-latency unreliable/sequenced gameplay datagrams |
| Web Dashboard & API | HTTP | `24880` | Live HTML status page (`/`) and JSON state (`/api/status`) |

## 2. TCP Frame Header (12 bytes)

Every TCP message starts with a 12-byte header followed by `length` payload bytes (`0 <= length <= 8192`):

```
Offset  Size  Field
0       4     magic    (0x53455545 = "EUES")
4       2     version  (1)
6       2     type     (es_msg_type_t)
8       4     length   (payload byte count)
```

## 3. Message Types

### Session & Presence
- `0x0001 ES_MSG_HELLO` (C→S): `platform (u8: 1=PC, 2=PS4, 3=LINUX, 4=MAC)`, `reserved (u8[3])`, `name (char[32])`, `game_id (char[32])`
- `0x0002 ES_MSG_WELCOME` (S→C): `peer_id (u32)`, `server_tick_hz (u16)`, `max_rooms (u16)`, `udp_port (u16)`, `reserved (u16)`
- `0x0003 ES_MSG_PING` (C→S) / `0x0004 ES_MSG_PONG` (S→C): `timestamp_ms (u64)`
- `0x0005 ES_MSG_ERROR` (S→C): `code (u32)`, `message (char[128])`

### Rooms & Matchmaking
- `0x0010 ES_MSG_LIST_ROOMS` (C→S): empty
- `0x0011 ES_MSG_ROOM_LIST` (S→C): `count (u16)`, `reserved (u16)`, followed by `count` entries of `es_room_info_t`
- `0x0012 ES_MSG_CREATE_ROOM` (C→S): `mode (u8: 1=LOCKSTEP, 2=VIRTUAL_LAN, 3=RELAY)`, `max_players (u8)`, `tick_hz (u16)`, `room_name (char[32])`, `game_id (char[32])`, `map_name (char[64])`, `map_hash (u8[32])`
- `0x0013 ES_MSG_JOIN_ROOM` (C→S): `room_id (u32)`, `map_hash (u8[32])` (all-zero skips hash check; non-zero must match host's map hash!)
- `0x0014 ES_MSG_LEAVE_ROOM` (C→S): empty
- `0x0015 ES_MSG_ROOM_STATE` (S→C): Full room snapshot (`es_room_info_t` + player slots with `peer_id`, `platform`, `ready`, `slot`, `name`)
- `0x0016 ES_MSG_SET_READY` (C→S): `ready (u8)`
- `0x0017 ES_MSG_CHAT` (C↔S): `peer_id (u32)`, `name (char[32])`, `text (char[160])`
- `0x0018 ES_MSG_START_MATCH` (C→S): host requests match start
- `0x0019 ES_MSG_MATCH_STARTED` (S→C): `room_id (u32)`, `random_seed (u32)`, `tick_hz (u16)`, `player_count (u16)`

### Lockstep Mode (`ES_MODE_LOCKSTEP`)
- `0x0020 ES_MSG_LOCKSTEP_TURN` (C→S):
  - `tick (u32)` — simulation tick number (`0, 1, 2, ...`)
  - `state_hash (u32)` — deterministic simulation checksum for desync detection (`0` if omitted)
  - `cmd_len (u16)` — length of opaque game command bytes for this player
  - `reserved (u16)`
  - `cmd_bytes[cmd_len]`
- `0x0021 ES_MSG_LOCKSTEP_BUNDLE` (S→C):
  - Sent once **all active players** in the room have submitted `tick`!
  - `tick (u32)`, `player_count (u16)`, `flags (u16: bit 0 = DESYNC_DETECTED)`
  - Repeated `player_count` times: `slot (u8)`, `reserved (u8)`, `cmd_len (u16)`, `peer_id (u32)`, `state_hash (u32)`, `cmd_bytes[cmd_len]`
- `0x0022 ES_MSG_DESYNC` (S→C):
  - `tick (u32)`, `expected_hash (u32)`, `bad_peer_id (u32)`, `bad_hash (u32)`

### Virtual LAN / Relay Mode (`ES_MODE_VIRTUAL_LAN` / `ES_MODE_RELAY`)
- `0x0030 ES_MSG_VLAN_FRAME` (C↔S):
  - `src_peer_id (u32)` (filled by server on relay)
  - `dst_peer_id (u32)` (`0 = broadcast to all other peers in room`)
  - `channel (u16)` (virtual port / sub-channel)
  - `data_len (u16)`
  - `data[data_len]`

## 4. UDP Gameplay Datagram Format (Port 24801)

```
Offset  Size  Field
0       4     magic       (0x53455545)
4       4     room_id     (u32)
8       4     src_peer_id (u32)
12      4     dst_peer_id (u32, 0 = broadcast to room)
16      4     seq         (u32)
20      2     channel     (u16)
22      2     data_len    (u16)
24      N     data[data_len]
```

Sending a UDP datagram with `data_len = 0` registers/refreshes the client's UDP endpoint with the server (NAT punch / keepalive).

## 5. HTTP Dashboard JSON API (`GET /api/status`)

Returns live server telemetry as JSON:
```json
{
  "name": "EutherSphere",
  "version": "0.1.0",
  "uptime_sec": 42,
  "peers_online": 2,
  "rooms_active": 1,
  "lockstep_bundles": 120,
  "vlan_frames": 8,
  "udp_packets": 0,
  "rooms": [ ... ],
  "peers": [ ... ]
}
```

### Invite rooms

Bit 0 of the little-endian WELCOME capability word at offset 10 signals support.
Set bit 7 of the CREATE_ROOM mode byte to create an unlisted room. Clients
must wait for this capability before requesting an invite. Invite rooms are
omitted from LIST_ROOMS, require JOIN_BY_CODE and show code 0 on the dashboard.
A four-digit code is a room selector. Use trusted playtest groups.
Lockstep participants must share the HELLO game ID and all be ready before
the host starts the match. A match in progress cannot be restarted by START_MATCH.

### Read-only spectators

WELCOME capability bit 0x02 enables WATCH_BY_CODE (0x001D), with the same payload as JOIN_BY_CODE. The host opts in with both CREATE_INVITE and CREATE_WATCHABLE (0x40) on a lockstep room. The observer must connect before match start with a matching game ID and room code. It stays outside the player slots and receives ROOM_STATE, MATCH_STARTED and the ordered LOCKSTEP_BUNDLE stream. Only ping and leave are accepted while watching. Disconnecting or falling behind never adds a turn dependency. The server closes a stalled stream. An observer must stop on error or disconnect. No mid-match replay is provided.

ROOM_STATE summary byte 11 uses bit 6 to indicate that at least one spectator is present. The relay refreshes this flag on join, leave and disconnect. The player count excludes observers.

### Rematch discovery

WELCOME bit 0x04 enables CREATE_REMATCH (0x20). On an invite-only lockstep room, this lets clients with the same nonempty session-specific game ID discover the new code via LIST_ROOMS. Regular invitations remain unlisted. Clients still join by code and both players must confirm Ready. The filter prevents accidental pairing and provides no authentication.
