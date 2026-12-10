# StarCraft II Adapter (`sc2-wol`)

This adapter bridges **StarCraft II: Wings of Liberty** (`SC2_2_PS4` static recompilation on PC & PS4) into **EutherSphere**'s `ES_MODE_LOCKSTEP` engine.

## Integration Phases

### Phase 1 — `sc2_recomp` (PC) ↔ `sc2_recomp` (PS4)
- Plugs directly into `SC2_2_PS4`'s Battle.net shim (`0xF20F0000` / `EventDispatcher::Pump` at `0x00bc3130`).
- **Lobby:** Uses EutherSphere rooms (`game_id = "sc2-wol"`, `mode = ES_MODE_LOCKSTEP`) with map SHA-256 verification so both PC and PS4 load the exact same `.SC2Map`.
- **Match Start:** Server distributes a shared `random_seed` and `player_count`, initializing SC2's deterministic simulation RNG identically on both platforms.
- **Per-Tick Lockstep:** Each simulation step (~16 Hz), the adapter submits the local player's command queue + simulation checksum (`state_hash`) via `es_send_lockstep_turn()`, waits for `ES_EVT_LOCKSTEP_BUNDLE`, and injects all peers' commands in deterministic slot order.

### Phase 2 — Original Windows `SC2.exe` ↔ PS4
- A clean-room `Battle.net.dll` proxy DLL on Windows translates retail SC2's lobby & game-command hooks into the exact same EutherSphere `sc2-wol` protocol, allowing an unmodified Windows install to play against a PS4 over LAN or Internet.
