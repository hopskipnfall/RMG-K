# `familyVersion 5` Candidate Fields — Empirical Results & ROM-Verified Address Map

Reference findings for future `familyVersion 5` / backlog planning across Vanilla J, Vanilla US, Smash Remix 2.0.1, and 19XXTE 1.6. Every address below was verified directly against the live ROM binaries (`Smash_Remix_2.0.1.z64` with `origin 0x02C00000 -> base 0x80400000`, `19XXTE_16.z64` md5 `c963d69990f4d7755d83e052e8158330`, and `ssb-decomp-re`).

---

## 1. Empirically Proven Fields (A/B Tested Against C++ `RMG-K` Exports)

### 1.1 Item Switch Bitmask (`itemToggles`, `u64` — deferred to backlog)

- **Low 32 bits (`SCBattleState.item_toggles`):** `*MATCH_INFO_PTR + 0x0C` (`u32`, all ROM variants: Vanilla J, Vanilla US, Smash Remix 2.0.1, 19XXTE 1.6).
  - Bits `0..3`: containers (Crate, Barrel, Capsule, Egg).
  - Bits `4..19`: 16 vanilla items.
  - Bits `20..31` (Smash Remix 2.0.1 only): first 12 custom items (`Item.asm:18`, `MAX_NUM_STANDARD_ITEMS = 12`).
- **High 32 bits (Smash Remix 2.0.1 only):** `Item.EXTENDED_ENABLED_BITMASK` at **`0x8044571C`** (`u32` live in-match; `0x80445720` saved copy; ROM default `0x00000001`).
  - Bit `0` (bit `32` of the `u64`): 13th custom item, **Stopwatch** (`0x39` = `57`).
  - Zero on Vanilla J, Vanilla US, and 19XXTE 1.6.

**Empirical A/B results** (real in-game VS Options -> Item Switch navigation, Very High `freq = 5`, Route A exported by C++ `RMG-K` PR #32, replayed from Route B `+37` Title delay):

| ROM | Stage | Recorded Bitmask | Without `itemToggles` | With `itemToggles` |
|---|---|---|---|---|
| Vanilla J | Dream Land | `0xFFF0007F` | Diverges at **f602 (`items`)**, 185 frames differ | **IDENTICAL (787 frames)** |
| Vanilla US | Dream Land | `0xFFF0007F` | Diverges at **f602 (`items`)**, 642 frames differ | **IDENTICAL (1244 frames)** |
| Smash Remix 2.0.1 | Hyrule Castle | low `0xFFF0007F`, high `0x1` | Diverges at **f603 (`items`)**, 685 frames differ | **IDENTICAL (1314 frames)** |
| Smash Remix 2.0.1 | Dream Land (Stopwatch only) | low `0x0000000F`, high `0x1` | Diverges at **f607 (`items`)**, 1594 frames differ | **IDENTICAL (2201 frames)** *(with matching `frame_counter`)* |

---

### 1.2 Smash Remix 2.0.1 `Global.frame_counter` (`sceneFrameCounter`, `u32`)

- **Address:** **`0x8003CB30`** (`Global.asm:54`, `u32`, Smash Remix 2.0.1 only; `0` on vanilla/19XXTE).
- **Capture point:** Exact same `CURRENT_SCREEN == 0x16` transition callback as `MatchSettings.sceneSeed`.
- **Why it affects simulation:** `Global.get_random_int_safe_` (`Global.asm:248-278`) reads `0x8003CB30`, masks `frame_counter & 0x3F`, and advances `sSYUtilsRandomSeed` `(frame_counter & 0x3F) + 1` extra times before drawing. In-match callers:
  - `items/Stopwatch.asm:72,110,235,308,350` (`pickup_stopwatch`)
  - `Wario/Wario.asm:448` (Ebisumaru Neutral-B `_create_food`)
  - `KingOfTheHill.asm:944,1151` (hill placement)
  - `TwelveCharBattle.asm:4471` (random next character)
  - `BGM.asm:670,678,686` / `Toggles.asm:1937,1949,1957,1973` (random music when enabled)

**Empirical 4-way A/B test** (Smash Remix 2.0.1 Dream Land, Stopwatch-only `itemToggles = 0x00000001_0000000F`, Stopwatch spawned at f1819 and picked up at **f2068**):

| Run | `itemToggles` | `0x8003CB30` at scene entry | LCG draws at f2068 | Result |
|---|---|---|---|---|
| (a) Baseline | Default | Route B natural (`724`) | — | Diverges at **f607 (`items`)**, 1594 frames differ |
| (b) Toggles only | Restored | Route B natural (`724`) | 30 (`0x1A6BD314`) | Diverges at **f2068 (`action_frame,buttons`)**, 133 frames differ (wrong slowdown speed) |
| (c) Toggles + `fc=1640` (+1 off) | Restored | `1640` | 90 (`0x158D5B90`) | Diverges at **f2068 (`action_frame,buttons`)**, 133 frames differ (triggered backfire) |
| (d) Toggles + `fc=1639` (exact) | Restored | **`1639`** | **58 (`0xD4CAEA70`)** | **IDENTICAL (2201 frames)**, `rng_seeds_diff=null`, `pauses_diff=null` |

---

### 1.3 `Replay.cpp` Countdown Bug (`portHandicap` & `portCpuLevel`)

- In `familyVersion 4`, `Replay.cpp` opens the file during pre-match countdown (`game_status == 0`) before fighters spawn, then reads `portHandicap` and `portCpuLevel` via `ReadPortPlayerState()` (which chases `playerObject -> playerStruct` and returns `valid = false`). As a result, `MatchSettings.portHandicap` and `MatchSettings.portCpuLevel` are written as `[0, 0, 0, 0]`.
- Reading `SCPlayerData.level` (`base + 0x00`) and `SCPlayerData.handicap` (`base + 0x01`) directly in `ReadPortMatchInfo()` captures the true values during countdown (and fixes both vanilla Handicap/CPU matches and 19XXTE 1.6's handicap-as-starting-stocks hook without changing the wire format).
- Writing `0` back into `SCPlayerData.handicap` during replay breaks hitbox/knockback calculation (every attack passes through for 0 damage); normal default handicap is `9` (`FTCOMMON_HANDICAP_DEFAULT`).

---

## 2. ROM-Verified Unrecorded Remix 2.0.1 & 19XXTE 1.6 Fields (Static Audit)

Every address below is verified in the ROM binary (`entry + 0x4` live value word for `Toggles.asm` entries). Not yet A/B tested with the emulator.

### 2.1 Smash Remix 2.0.1 — Simulation-Affecting `Toggles.asm` Entries

| Field | RDRAM Address | Type / Default | Simulation Effect |
|---|---|---|---|
| `holdToPause` (`entry_hold_to_pause`) | `0x80461CAC` | `u32` bool, default `0` | `Pause.asm:35`: requires holding START instead of instant tap to pause |
| `neutralSpawns` (`entry_neutral_spawns`) | `0x80461FF4` | `u32` bool, default `1` | `Spawn.asm:185`: overrides stage initial spawn positions |
| `pkThunderReflectCrashFix` (`entry_pk_thunder_reflect_crash_fix`) | `0x80462310` | `u32` bool, default `1` | `nessshared.asm:18,42`: discards trail objects & rotates reflected PK Thunder |
| `pokemonToggles` (13 entries, `u16` bitmask) | See below | 13 × `u32` bool, default `0x1FFF` | Controls which Pokémon can spawn from Poké Balls |

Pokemon Settings live value addresses (bit `0..12`):
- Bit 0 `Onix`: `0x80469108`
- Bit 1 `Snorlax`: `0x80469138`
- Bit 2 `Goldeen`: `0x80469168`
- Bit 3 `Meowth`: `0x80469198`
- Bit 4 `Charizard`: `0x804691C8`
- Bit 5 `Beedrill`: `0x804691FC`
- Bit 6 `Blastoise`: `0x80469230`
- Bit 7 `Chansey`: `0x80469264`
- Bit 8 `Starmie`: `0x80469294`
- Bit 9 `Hitmonlee`: `0x804692C4`
- Bit 10 `Koffing`: `0x804692F8`
- Bit 11 `Clefairy`: `0x80469328`
- Bit 12 `Mew`: `0x8046935C`

Audited as **non-simulation / UI-only** (do NOT need recording):
- `entry_salty_runback` (`0x8046202C`): checked only in `GameEnd.asm:87` on the results/no-contest screen after the match has already ended.
- `entry_cinematic_entry` (`0x80461D54`): checked in `Camera.asm:503` after `get_random_int_` has already run; camera zoom only, same RNG draws.
- `entry_skip_start_cheer` (`0x804621C8`): Training/Bonus SFX only (`Training.asm:2750`).
- Remaining Remix Settings (HUD, overlays, FPS, model display, widescreen, screenshake, etc.): visual/SFX/menu only.

### 2.2 Smash Remix 2.0.1 — VS Modes & Per-Port CSS Panel Overrides

| Field | RDRAM Address | Type / Default | Notes |
|---|---|---|---|
| `VsRemixMenu.vs_mode_flag` | `0x804F7568` | `u32`, default `0` | `0=Default, 1=12CB, 2=TagTeam, 3=KOTH, 4=Smashketball, 5=TugOfWar` |
| `TwelveCharBattle.twelve_cb_flag` | `0x804F7F58` | `u32`, default `0` | Set when `vs_mode_flag == 1` |
| `KingOfTheHill.time` / `.teams` | `0x80502304` / `0x80502308` | `u32` (`30`) / `u32` (`0`) | KOTH win timer (seconds) and team flag |
| `Stamina.TOTAL_HP` | `0x8050CE6C` | `u32`, default `0xC7` (199 -> 200 HP) | Active when `MatchSettings.gameType == 0x05` (`STAMINA_MODE`) |
| `StockMode.stockmode_table` | `0x8050CD40` | `u32[4]`, default `[0,0,0,0]` | `0=Default, 1=Last, 2=Manual` |
| `StockMode.stock_count_table` | `0x8050CD50` | `s8[4]`, default `[-1,-1,-1,-1]` | Manual starting stock override per port |
| `StockMode.previous_stock_count_table` | `0x8050CD54` | `s8[4]`, default `[-1,-1,-1,-1]` | Last-match stock count per port (used when mode == `1`) |
| `Size.state_table` / `match_state_table` | `0x80504F74` / `0x80504F84` | `u32[4]`, default `[0,0,0,0]` | Per-port `0=Normal, 1=Giant, 2=Tiny` (`multiplier_table` at `0x80504F54`) |
| Other CSS Panel Menu per-port overrides | `src/css/*.asm` | per-port arrays | `Damage` (Initial Damage `0..999%`), `PoisonDmg`, `Knockback`, `Shield`, `StartWith`, `TauntItem`, `KirbyHat`, `Handicap.override_table`, `InputDelay`, `DpadControl`, `DpadFunctions`, `TauntButton` |

### 2.3 19XXTE 1.6 (`19XXTE_16.z64`, GoodName `"19XX TE 1.6"`)

| Field | RDRAM Address | Type / Default | Notes |
|---|---|---|---|
| `Stages.frozen_mode` | `0x8038D7A8` | `u32` bool, default `0` | Verified 10 ROM refs (`0x100DA38..0x100E4C4`); toggled on Stage Select via `0x2400` (`Z + D-Down` at ROM `0x100DC10`) |
| Handicap-as-starting-stocks hook | `SCPlayerData.handicap` (`base + 0x01`) | `u8` (`stocks = handicap - 1`) | Automatically covered once `Replay.cpp` reads `portHandicap` directly from `SCPlayerData` during countdown (§1.3) |
