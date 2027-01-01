//! Everything needed to play a match from its `.rmgr` alone
//! (`docs/RMGR_SPEC.md` §5.1): the settings to start it with, and its inputs
//! as a flat tape, one record per emulated frame.

use rmgr::{
    assess_emulator_replayability, Replay, RemixSettingsData, ReplayabilityStatus, SlotType,
    PORT_COUNT,
};
use serde_json::{json, Value};

use crate::summary::error_json;

/// The action state of a fighter that hasn't entered the stage yet.
const ACTION_ENTRY_NULL: u16 = 5;

/// `None` when the file doesn't say enough to play it.
fn build(replay: &Replay) -> Result<Value, &'static str> {
    let header = &replay.header;
    if header.game_family != "smash64" || header.family_version < 6 {
        return Err("the replay is too old to play");
    }
    let settings = replay
        .match_settings
        .as_ref()
        .ok_or("the replay has no match settings")?;
    let (Some(scene_seed), Some(true)) = (settings.scene_seed, settings.scene_seed_valid) else {
        return Err("the replay has no usable random seed");
    };
    let session = replay
        .session_settings
        .as_ref()
        .ok_or("the replay has no emulator settings")?;
    if !replay.malformed_save_data_kinds.is_empty() {
        return Err("the replay's save data is damaged");
    }
    // kind 1's fixes are bits of a 32-bit set
    let known = |kind, fix| kind == 2 || (kind == 1 && fix < 32);
    if replay.rom_patches.iter().any(|p| !known(p.kind, p.fix_number)) {
        return Err("the replay changed the game in a way this version doesn't know");
    }
    let remix = if header.good_name.starts_with("SmashRemix") {
        Some(remix_json(replay.remix_settings.as_ref())?)
    } else {
        None
    };

    let seated: Vec<usize> = (0..PORT_COUNT)
        .filter(|&port| replay.match_start.slot_type[port] != SlotType::Empty)
        .collect();
    let anchor = replay
        .countdown_frames
        .iter()
        .position(|frame| {
            seated.iter().any(|&port| {
                frame.ports[port]
                    .as_ref()
                    .and_then(|data| data.state.as_ref())
                    .is_some_and(|state| state.action_state_id != ACTION_ENTRY_NULL)
            })
        })
        .ok_or("the replay has no countdown to start from")?;

    let ports: Vec<Value> = (0..PORT_COUNT)
        .map(|port| {
            json!({
                "slot": replay.match_start.slot_type[port].to_wire(),
                "name": replay.match_start.player_names[port],
                "character": settings.character_id[port],
                "costume": settings.costume_id[port],
                "team": settings.port_team[port],
                "teamColor": settings.team_color[port],
                "handicap": settings.port_handicap[port],
                "cpuLevel": settings.port_cpu_level[port],
            })
        })
        .collect();

    // the match as it started; the current recorder writes nothing later
    let first_cheats = replay.cheat_codes.iter().map(|c| c.frame).min();
    let cheats: Vec<Value> = replay
        .cheat_codes
        .iter()
        .filter(|c| Some(c.frame) == first_cheats && c.cheat_index != 0xFFFF)
        .map(|c| json!({ "index": c.cheat_index, "address": c.address, "value": c.value }))
        .collect();
    let save_data: Vec<Value> = [0u8, 1, 2]
        .iter()
        .filter_map(|&kind| {
            replay
                .save_data
                .iter()
                .filter(|g| g.kind == kind)
                .min_by_key(|g| g.frame)
        })
        .map(|g| json!({ "kind": g.kind, "data": hex(&g.data) }))
        .collect();
    // 64-bit values as hex text: JSON numbers can't hold them
    let patches: Vec<Value> = replay
        .rom_patches
        .iter()
        .map(|p| {
            json!({
                "kind": p.kind,
                "fixNumber": p.fix_number,
                "hash": format!("{:016x}", p.hash),
                "id": p.id,
                "param": p.param,
            })
        })
        .collect();

    let report = assess_emulator_replayability(replay);
    let (tape, records) = tape(replay);
    Ok(json!({
        "replayability": match report.status {
            ReplayabilityStatus::Replayable => "replayable",
            ReplayabilityStatus::Unsupported => "unsupported",
            _ => "unknown",
        },
        "reasons": report.reasons.iter().map(|r| r.message.as_str()).collect::<Vec<_>>(),
        "goodName": header.good_name,
        "recordedAt": header.recorded_at_epoch_millis,
        "aborted": replay.match_end.end_reason != rmgr::GameEndReason::Normal,
        "settings": {
            "stage": settings.stage_id,
            "gameType": settings.game_type,
            "timeLimit": settings.time_limit_minutes,
            "stockSetting": settings.stock_count_setting,
            "handicapMode": settings.handicap_mode.to_wire(),
            "teamAttack": settings.team_attack.unwrap_or(false),
            "teams": settings.teams_enabled,
            "damageRatio": settings.damage_ratio,
            "itemFrequency": settings.item_frequency,
            "itemToggles": format!("{:016x}", settings.item_toggles.unwrap_or(0)),
            "sceneSeed": scene_seed as u32,
            "sceneFrameCounter": settings.scene_frame_counter.unwrap_or(0),
        },
        "ports": ports,
        "remix": remix,
        "session": {
            "countPerOp": session.count_per_op,
            "countPerOpDenomPot": session.count_per_op_denom_pot,
            "siDmaDuration": session.si_dma_duration,
            "expansionPak": session.expansion_pak,
            "saveType": session.save_type,
            "saveSource": session.save_source,
            "randomizeInterrupt": session.randomize_interrupt,
        },
        "cheats": cheats,
        "saveData": save_data,
        "romPatches": patches,
        "countdown": replay.countdown_frames.len(),
        "anchor": anchor,
        "records": records,
        "tape": tape,
    }))
}

/// The three `RemixSettings` groups, as captured at the switch to the battle
/// screen; anything else can't be written back.
fn remix_json(remix: Option<&RemixSettingsData>) -> Result<Value, &'static str> {
    const MISSING: &str = "the replay's Smash Remix settings are missing or damaged";
    let remix = remix.ok_or(MISSING)?;
    if !remix.malformed_kinds.is_empty() {
        return Err(MISSING);
    }
    let (Some(toggles), Some(css), Some(modes)) = (
        &remix.toggles,
        &remix.css_debug_menu,
        &remix.mode_globals,
    ) else {
        return Err(MISSING);
    };
    let sources = [
        remix.toggles_capture_source,
        remix.css_debug_menu_capture_source,
        remix.mode_globals_capture_source,
    ];
    if sources.iter().any(|&s| s != Some(0)) {
        return Err("the replay's Smash Remix settings were read too late to be used");
    }
    Ok(json!({ "toggles": toggles, "cssMenu": css, "modeGlobals": modes }))
}

/// `buttons << 16 | stickX << 8 | stickY`, as a controller replies.
fn word(buttons: u16, stick_x: i8, stick_y: i8) -> u32 {
    u32::from(buttons) << 16 | u32::from(stick_x as u8) << 8 | u32::from(stick_y as u8)
}

/// The countdown, then each frame followed by its pause frames; per record, 4
/// ports of 8 hex digits. A port without an input is a pad left alone.
fn tape(replay: &Replay) -> (String, usize) {
    let mut text = String::new();
    let mut records = 0;
    let mut push = |words: [u32; PORT_COUNT]| {
        for word in words {
            text.push_str(&format!("{word:08x}"));
        }
        records += 1;
    };

    let mut pauses: Vec<_> = replay.pauses.iter().collect();
    pauses.sort_by_key(|span| span.after_frame);
    let mut pauses = pauses.into_iter().peekable();

    for frame in replay.countdown_frames.iter().chain(&replay.frames) {
        push(std::array::from_fn(|port| {
            frame.ports[port].as_ref().map_or(0, |data| {
                word(data.input.buttons, data.input.stick_x, data.input.stick_y)
            })
        }));
        while let Some(span) = pauses.next_if(|span| span.after_frame <= frame.frame) {
            for paused in &span.frames {
                push(std::array::from_fn(|port| {
                    paused.ports[port]
                        .as_ref()
                        .map_or(0, |i| word(i.buttons, i.stick_x, i.stick_y))
                }));
            }
        }
    }
    (text, records)
}

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

/// What `rmgk_replays_playback` returns.
pub fn playback_json(data: &[u8]) -> Value {
    match rmgr::parse_replay(data) {
        Ok(replay) => build(&replay).unwrap_or_else(|error| json!({ "error": error })),
        Err(error) => error_json(&error),
    }
}
