//! What the Replays window shows of a match replay.

use rmgr::constants::{ButtonBit, FORMAT_VERSION};
use rmgr::{
    assess_emulator_replayability, derive_processed_input, get_character_name_for_rom,
    get_stage_name, parse_header, ControllerInput, GameEndReason, Language, Replay,
    ReplayError, ReplayabilityStatus, RomPatch, SlotType, PORT_COUNT,
};
use rmgr_analysis::detectors::{assess_desync, DesyncAssessment};
use rmgr_analysis::DesyncVerdict;
use serde::Serialize;
use serde_json::{json, Value};

#[derive(Debug, Serialize)]
pub struct Port {
    pub slot: &'static str,
    pub name: String,
    pub character: String,
    pub team: Option<u8>,
    /// Stocks left (0 when out), when the file says.
    pub stocks: Option<u32>,
    pub damage: Option<u32>,
}

/// A change made to the ROM in memory before the match booted.
#[derive(Debug, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct Patch {
    /// 1 a game fix, 2 a game option.
    pub kind: u8,
    pub fix_number: u8,
    pub hash: String,
    pub id: String,
    pub param: String,
}

fn patches(list: &[RomPatch]) -> Vec<Patch> {
    list.iter()
        .map(|p| Patch {
            kind: p.kind,
            fix_number: p.fix_number,
            hash: format!("{:016x}", p.hash),
            id: p.id.clone(),
            param: p.param.clone(),
        })
        .collect()
}

#[derive(Debug, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct Summary {
    pub file_id: String,
    pub client: String,
    pub good_name: String,
    pub recorded_at: u64,
    pub stage: String,
    pub game_type: u8,
    pub teams: bool,
    pub aborted: bool,
    /// Emulated frames recorded, countdown and pause frames included.
    pub frames: u64,
    /// A hash of every recorded input, the same in each player's file of a
    /// match.
    pub inputs: String,
    /// Whether the players did enough for the inputs to tell this match from
    /// another.
    pub pressed: bool,
    /// "notChecked", "noSigns" or "possible".
    pub desync: &'static str,
    /// Where a possible desync seems to start: a 0-based index into the frames
    /// from the match's first (the countdown and pauses left out), 60 a second.
    pub desync_frame: Option<usize>,
    pub replayability: &'static str,
    pub reasons: Vec<String>,
    /// Whether the file says which ROM patches were applied; older ones don't.
    pub rom_patches_declared: bool,
    pub rom_patches: Vec<Patch>,
    /// The patches replaying the match needs.
    pub required_rom_patches: Vec<Patch>,
    pub ports: Vec<Port>,
}

fn file_id(header: &rmgr::ReplayHeader) -> String {
    header
        .file_id
        .as_ref()
        .map(rmgr::format_file_id)
        .unwrap_or_default()
}

/// `{"error": ..}` for a file that can't be read: "truncated", "newer",
/// "older" or "damaged".
pub fn error_json(error: &ReplayError) -> Value {
    let kind = match error {
        ReplayError::Truncated(_) => "truncated",
        ReplayError::UnsupportedVersion(v) if *v > FORMAT_VERSION => "newer",
        ReplayError::UnsupportedVersion(_) => "older",
        _ => "damaged",
    };
    json!({ "error": kind })
}

pub fn header_json(data: &[u8]) -> Value {
    let header = match parse_header(data) {
        Ok(header) => header,
        Err(error) => return error_json(&error),
    };
    json!({
        "fileId": file_id(&header),
        "client": header.client_name,
        "goodName": header.good_name,
        "recordedAt": header.recorded_at_epoch_millis,
    })
}

/// Whether the file was made by re-running a recording, which can drift from
/// what was played. RMG-K's conversion runs with its null video plugin, which
/// nobody plays with; the Project64k converter names itself.
fn converted(replay: &Replay) -> bool {
    replay.header.client_name.starts_with("PJ64KVE converter")
        || replay
            .session_settings
            .as_ref()
            .and_then(|s| s.gfx_plugin.as_deref())
            .is_some_and(|plugin| plugin.starts_with("RMG-Video-Null"))
}

/// Only the library's firm verdict is shown: its "possible" is usually just
/// odd play.
fn desync(replay: &Replay) -> (&'static str, Option<usize>) {
    if !converted(replay) {
        return ("notChecked", None);
    }
    match assess_desync(replay) {
        DesyncAssessment::Applicable {
            verdict,
            region_start,
            ..
        } => match verdict {
            DesyncVerdict::Desync => ("possible", Some(region_start)),
            DesyncVerdict::Good | DesyncVerdict::Possible => ("noSigns", None),
        },
        _ => ("notChecked", None),
    }
}

pub fn summarize(replay: &Replay) -> Summary {
    let good_name = replay.header.good_name.as_str();
    let settings = replay.match_settings.as_ref();
    let teams = settings.is_some_and(|s| s.teams_enabled);

    let ports = (0..PORT_COUNT)
        .map(|port| {
            let slot = replay.match_start.slot_type[port];
            let seated = slot != SlotType::Empty;
            // the last frame the fighter was there for
            let state = replay
                .frames
                .iter()
                .rev()
                .chain(replay.countdown_frames.iter().rev())
                .find_map(|frame| frame.ports[port].as_ref()?.state.as_ref());
            // both are 0-based, and negative once out
            let stocks = replay
                .match_result
                .as_ref()
                .map(|result| result.placements[port])
                .or_else(|| state.map(|s| s.stocks_remaining))
                .map(|stocks| u32::try_from(i32::from(stocks) + 1).unwrap_or(0));
            Port {
                slot: match slot {
                    SlotType::Human => "human",
                    SlotType::Cpu => "cpu",
                    SlotType::Empty => "empty",
                },
                name: replay.match_start.player_names[port].clone(),
                character: settings
                    .filter(|_| seated)
                    .map(|s| {
                        let id = s.character_id[port];
                        get_character_name_for_rom(id, Language::En, Some(good_name)).into_owned()
                    })
                    .unwrap_or_default(),
                team: settings
                    .filter(|_| seated && teams)
                    .map(|s| s.port_team[port]),
                stocks: stocks.filter(|_| seated),
                damage: state.filter(|_| seated).map(|s| s.damage_percent),
            }
        })
        .collect();

    let report = assess_emulator_replayability(replay);
    let (desync, desync_frame) = desync(replay);
    let sequences = input_sequences(replay);
    let pause_frames: usize = replay.pauses.iter().map(|p| p.frames.len()).sum();
    Summary {
        file_id: file_id(&replay.header),
        client: replay.header.client_name.clone(),
        good_name: good_name.to_owned(),
        recorded_at: replay.header.recorded_at_epoch_millis,
        stage: settings
            .map(|s| get_stage_name(s.stage_id, Language::En, Some(good_name)).into_owned())
            .unwrap_or_default(),
        game_type: settings.map_or(0, |s| s.game_type),
        teams,
        aborted: replay.match_end.end_reason != GameEndReason::Normal,
        frames: (replay.countdown_frames.len() + replay.frames.len() + pause_frames) as u64,
        inputs: fingerprint(&sequences),
        pressed: presses(&sequences, &humans(replay)) >= ENOUGH_PRESSES,
        desync,
        desync_frame,
        replayability: match report.status {
            ReplayabilityStatus::Replayable => "replayable",
            ReplayabilityStatus::Unsupported => "unsupported",
            _ => "unknown",
        },
        reasons: report.reasons.into_iter().map(|r| r.message).collect(),
        rom_patches_declared: replay.has_rom_patch_data,
        rom_patches: patches(&replay.rom_patches),
        required_rom_patches: patches(&report.required_rom_patches),
        ports,
    }
}

/// Fewer presses than this could be a controller left alone.
const ENOUGH_PRESSES: usize = 30;
/// A stick this far from the middle is being held, not drifting.
const HELD: u8 = 16;

fn humans(replay: &Replay) -> [bool; PORT_COUNT] {
    std::array::from_fn(|port| replay.match_start.slot_type[port] == SlotType::Human)
}

/// How often a human player's inputs changed to something other than leaving
/// the pad alone.
fn presses(sequences: &[Vec<u32>; PORT_COUNT], humans: &[bool; PORT_COUNT]) -> usize {
    sequences
        .iter()
        .zip(humans)
        .filter(|(_, human)| **human)
        .map(|(port, _)| {
            port.windows(2)
                .filter(|pair| {
                    let [stick_y, stick_x, low, high] = pair[1].to_le_bytes();
                    pair[0] != pair[1]
                        && (low != 0
                            || high != 0
                            || (stick_x as i8).unsigned_abs() > HELD
                            || (stick_y as i8).unsigned_abs() > HELD)
                })
                .count()
        })
        .sum()
}

/// Whether `shorter`'s inputs, over its whole length and every human port, are
/// those `longer` starts with, and hold enough presses to mean something.
pub fn begins_with(longer: &Replay, shorter: &Replay) -> bool {
    let players = humans(shorter);
    if players != humans(longer) {
        return false;
    }
    let (long, short) = (input_sequences(longer), input_sequences(shorter));
    presses(&short, &players) >= ENOUGH_PRESSES
        && (0..PORT_COUNT)
            .filter(|&port| players[port])
            .all(|port| long[port].starts_with(&short[port]))
}

/// FNV-1a over the ports' inputs.
fn fingerprint(sequences: &[Vec<u32>; PORT_COUNT]) -> String {
    let hash = sequences
        .iter()
        .flatten()
        .flat_map(|input| input.to_le_bytes())
        .fold(0xcbf2_9ce4_8422_2325u64, |hash, byte| {
            (hash ^ u64::from(byte)).wrapping_mul(0x100_0000_01b3)
        });
    format!("{hash:016x}")
}

pub(crate) fn pack(buttons: u16, stick_x: i8, stick_y: i8) -> u32 {
    let [low, high] = buttons.to_le_bytes();
    u32::from_le_bytes([stick_y as u8, stick_x as u8, low, high])
}

/// A record's inputs as older recorders kept them: what the game made of the
/// pad, without Start. Applying it twice changes nothing.
pub(crate) fn processed(value: u32) -> u32 {
    let [stick_y, stick_x, low, high] = value.to_le_bytes();
    let input = derive_processed_input(
        ControllerInput {
            buttons: u16::from_le_bytes([low, high]),
            stick_x: stick_x as i8,
            stick_y: stick_y as i8,
        },
        0,
    );
    pack(
        input.buttons & !ButtonBit::START,
        input.stick_x,
        input.stick_y,
    )
}

/// Each port's inputs on every recorded frame in the order they were played
/// (countdown, then the match with its pauses), as a `.krec` record holds one
/// player's: stick Y, stick X, then the two button bytes. A port without an
/// input on a frame keeps its last one.
pub fn input_sequences(replay: &Replay) -> [Vec<u32>; PORT_COUNT] {
    let mut sequences: [Vec<u32>; PORT_COUNT] = Default::default();
    let mut last = [0u32; PORT_COUNT];
    let mut push = |inputs: [Option<u32>; PORT_COUNT]| {
        for port in 0..PORT_COUNT {
            last[port] = inputs[port].unwrap_or(last[port]);
            sequences[port].push(last[port]);
        }
    };

    let mut pauses: Vec<_> = replay.pauses.iter().collect();
    pauses.sort_by_key(|span| span.after_frame);
    let mut pauses = pauses.into_iter().peekable();

    for frame in replay.countdown_frames.iter().chain(&replay.frames) {
        push(std::array::from_fn(|port| {
            frame.ports[port]
                .as_ref()
                .map(|data| pack(data.input.buttons, data.input.stick_x, data.input.stick_y))
        }));
        while let Some(span) = pauses.next_if(|span| span.after_frame <= frame.frame) {
            for paused in &span.frames {
                push(std::array::from_fn(|port| {
                    paused.ports[port]
                        .as_ref()
                        .map(|input| pack(input.buttons, input.stick_x, input.stick_y))
                }));
            }
        }
    }
    sequences
}
