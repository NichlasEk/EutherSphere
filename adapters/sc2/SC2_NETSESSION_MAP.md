# StarCraft II (`Base15405`) — `INetSession` Lockstep Reverse-Engineering Map

Discovered live from `SC2.exe` (`Base15405`) for **EutherSphere** PC ↔ PS4 cross-play multiplayer.

## 1. Core Singletons

| Global VA | Size | Role |
|---|---|---|
| `0x01777020` | ptr → `0x01763510` (`0x13b08` B) | `CGameSession` singleton (`vtable @ 0x01429188`, ctor `fn_00a1c380`). Contains SC2's complete lockstep simulation, desync checker (`fn_00a1cb10`), and send/recv turn ring buffers (`+0x1d58`, `+0x8a30`). |
| `0x02f77054` | ptr | Active `INetSession` transport (`CLocalNetSession` or `CBattleNetSession`), created by `fn_00ed35c0(mode, ...)`! |
| `0x01b9d4a0` | ptr | `Battle.net` client dummy (`0xF20F0000`), pumped per-frame via `0x00bc3130`. |
| `0x019322a0` | ptr | `GlueUI` screen manager (`fn_00b0a040(glue, screenIdx)`). |

## 2. `INetSession` Factory (`fn_00ed35c0`)

- `mode == 1` → allocates `0x1e4` B, constructs **`CLocalNetSession`** (`fn_00ed5140`, vtable `0x014a0db8`)
- `mode == 3` → allocates `0x414` B, constructs **`CBattleNetSession`** (`fn_00ed3fe0`, vtable `0x014a0d38`)
- Destroyed by `fn_00ed3650` (`vtable[31]` at `+0x7c`).

## 3. Complete `INetSession` Vtable (32 Slots, `+0x00..+0x7c`)

Only ~12 methods differ between Single-Player (`CLocalNetSession`) and Full Multiplayer (`CBattleNetSession`):

| Slot | Offset | `CBattleNetSession` | `CLocalNetSession` | Purpose |
|---|---|---|---|---|
| `[ 0]` | `+0x00` | `0x00ed36d0` | `0x00ed51c0` | `GetSessionConfig(out_cfg)` (copies 5 DWORDs `+12..+28`) |
| `[ 6]` | `+0x18` | `0x00ed38e0` | `0x00ed53d0` | `PopSystemEvent(out_evt)` (pops from `+0x1d4` queue) |
| `[ 8]` | `+0x20` | `0x00ed40e0` | `0x00ed5400` | **`AdvanceTurn(activeMask, readyMask, syncMask, latencies, out_turn_ms)`** — lockstep turn barrier! Returns `1` when turn is ready, `0` while waiting for peers. |
| `[ 9]` | `+0x24` | `0x00ed42d0` | `0x00ed5210` | `GetNetworkStats(...)` |
| `[12]` | `+0x30` | `0x00ed3940` | `0x00ed5540` | **`PopReceivedCommand(CNetMessage **out_msg)`** — pops next player command from `+0x1cc` queue & stamps `senderSlot` (`+24`). |
| `[13]` | `+0x34` | `0x00ed3730` | `0x00ed5250` | `StartSession()` (sets active flag `+8 = 1`) |
| `[16]` | `+0x40` | `0x00ed4680` | `0x00ed5640` | `PushSystemEvent()` |
| `[17]` | `+0x44` | `0x00ed4ba0` | `0x00ed5260` | `StopSession()` (clears queues & resets `+8 = 0`, `+32 = 0`) |
| `[19]` | `+0x4c` | `0x00ed39d0` | `0x00ed5280` | `ComputeTurnChecksum(uint32_t *hash)` (CRC32 over `currentTurn`) |
| `[21]` | `+0x54` | `0x00ed46f0` | `0x00ed52d0` | **`CommitLocalTurn()`** — marks local player's turn complete (`+0x1dc`) |
| `[23]` | `+0x5c` | `0x00ed4890` | `0x00ed5340` | **`SendCommand(BitMask *targets, CNetMessage *msg)`** — serializes & transmits local player order! |
| `[28]` | `+0x70` | `0x00ed3790` | `0x00ed52e0` | `GetLocalPlayerSlot()` (`0` for single-player; `es_local_slot` for EutherSphere!) |
| `[31]` | `+0x7c` | `0x00ed5110` | `0x00ed53a0` | `~INetSession(bool deleteSelf)` |

## 4. EutherSphere `CEutherSphereNetSession` Plan

Because SC2 routes **every** gameplay command and lockstep turn barrier through `0x02f77054`, plugging EutherSphere into SC2 requires implementing only **4 core hooks** on top of `CLocalNetSession`:

1. **`SendCommand` (`vtable[23]`):** Serialize `CNetMessage` using SC2's existing serializer (from `fn_00ed4890`) into the current tick's outgoing buffer.
2. **`CommitLocalTurn` (`vtable[21]`):** Flush the outgoing buffer + `state_hash` to EutherSphere via `es_send_lockstep_turn(client, tick, state_hash, buf, len)`.
3. **`AdvanceTurn` (`vtable[8]`):** Return `0` until `ES_EVT_LOCKSTEP_BUNDLE` for `tick` arrives; then deserialize each peer's `CNetMessage` bytes into `rxQueue` (stamping `msg->senderSlot = entry.slot`), set `activeMask`/`readyMask`/`syncMask` for all room peers, and return `1`!
4. **`GetLocalPlayerSlot` (`vtable[28]`):** Return `es_local_slot` (`0` = PS4 host, `1` = PC guest, etc.) and initialize `GameInitData` with the shared `random_seed` + 2 human slots!
