//! Matching and summaries on made-up matches.

use rmgk_replays::{
    header_json, input_sequences, rmgk_replays_header, rmgk_replays_krec_free,
    rmgk_replays_krec_new, rmgk_replays_locate, rmgk_replays_string_free, rmgk_replays_summary,
    begins_with, summarize, Krec,
};
use rmgr::{
    derive_processed_input, get_character_name, serialize_replay, ControllerInput, Frame,
    FramePortData, GameEndReason, InputFrame, Language, MatchEnd, MatchResult, MatchSettings,
    MatchStart, PauseFrame, PauseSpan, PausedFrame, Replay, RomPatch, SerializableReplay, SessionSettings,
    SlotType,
};

/// A made-up pad: changes every few frames, differently for each seed.
fn pad(seed: u64, frame: i64) -> (u16, i8, i8) {
    let mut x = seed
        .wrapping_mul(0x9e37_79b9_7f4a_7c15)
        .wrapping_add((frame.div_euclid(3) as u64).wrapping_mul(0xbf58_476d_1ce4_e5b9));
    x ^= x >> 29;
    x = x.wrapping_mul(0x94d0_49bb_1331_11eb);
    x ^= x >> 32;
    (x as u16, (x >> 16) as i8, (x >> 24) as i8)
}

struct Made {
    replay: SerializableReplay,
    /// per recorded frame, both players' krec bytes
    records: Vec<[u8; 8]>,
}

const COUNTDOWN: i32 = 100;

/// A match of `frames` frames with a pause in it, and the records a recording
/// of it holds. `seeds` of 0 press nothing.
fn make(seeds: [u64; 2], frames: i32, pause_after: Option<i32>) -> Made {
    let mut records = Vec::new();
    let mut countdown_frames = Vec::new();
    let mut ongoing = Vec::new();
    let mut pauses = Vec::new();
    let mut record = |time: i64| {
        let mut bytes = [0u8; 8];
        let inputs: [(u16, i8, i8); 2] = std::array::from_fn(|p| {
            let input = if seeds[p] == 0 {
                (0, 0, 0)
            } else {
                pad(seeds[p], time)
            };
            let [low, high] = input.0.to_le_bytes();
            bytes[4 * p..4 * p + 4].copy_from_slice(&[input.2 as u8, input.1 as u8, low, high]);
            input
        });
        records.push(bytes);
        inputs
    };
    let mut times = 0i64..;
    for frame in -COUNTDOWN..frames {
        let inputs = record(times.next().unwrap());
        let mut ports: [Option<FramePortData>; 4] = Default::default();
        for p in 0..2 {
            ports[p] = Some(FramePortData {
                input: InputFrame {
                    frame,
                    port: p as u8,
                    buttons: inputs[p].0,
                    stick_x: inputs[p].1,
                    stick_y: inputs[p].2,
                },
                state: None,
            });
        }
        let made = Frame {
            frame,
            ports,
            ..Default::default()
        };
        if frame < 0 {
            countdown_frames.push(made);
        } else {
            ongoing.push(made);
        }
        if Some(frame) == pause_after {
            let paused = (0..50u32)
                .map(|pause_index| {
                    let inputs = record(times.next().unwrap());
                    let mut ports: [Option<PauseFrame>; 4] = Default::default();
                    for p in 0..2 {
                        ports[p] = Some(PauseFrame {
                            frame,
                            pause_index,
                            port: p as u8,
                            buttons: inputs[p].0,
                            stick_x: inputs[p].1,
                            stick_y: inputs[p].2,
                            pausing_port: 0,
                        });
                    }
                    PausedFrame {
                        frame,
                        pause_index,
                        pausing_port: 0,
                        ports,
                    }
                })
                .collect();
            pauses.push(PauseSpan {
                after_frame: frame,
                pausing_port: 0,
                frames: paused,
            });
        }
    }

    let replay = SerializableReplay {
        game_family: "smash64".into(),
        good_name: "SmashRemix2.0.1".into(),
        client_name: "RMG-K test".into(),
        recorded_at_epoch_millis: 1_800_000_000_000,
        match_start: MatchStart {
            player_names: ["Alice".into(), "Bob".into(), "".into(), "".into()],
            slot_type: [
                SlotType::Human,
                SlotType::Human,
                SlotType::Empty,
                SlotType::Empty,
            ],
        },
        match_settings: Some(MatchSettings {
            stage_id: 6,
            game_type: 2,
            character_id: [1, 8, 0, 0],
            ..Default::default()
        }),
        input_kind: Some(rmgr::InputKind::Raw),
        has_pause_data: Some(true),
        countdown_frames,
        frames: ongoing,
        pauses,
        match_end: MatchEnd {
            final_frame: frames - 1,
            end_reason: GameEndReason::Normal,
        },
        match_result: Some(MatchResult {
            placements: [1, -1, -1, -1],
        }),
        ..Default::default()
    };
    Made { replay, records }
}

fn parsed(replay: &SerializableReplay) -> (Vec<u8>, Replay) {
    let bytes = serialize_replay(replay).expect("serialize");
    let replay = rmgr::parse_replay(&bytes).expect("parse");
    (bytes, replay)
}

/// `lead` records of menus, the match, then more menus.
fn recording(lead: usize, matches: &[&Made]) -> Vec<u8> {
    let mut records = Vec::new();
    let mut time = 0;
    let mut menus = |records: &mut Vec<u8>, count: usize| {
        for _ in 0..count {
            time += 1;
            let a = pad(1000, time);
            let b = pad(2000, time);
            for input in [a, b] {
                let [low, high] = input.0.to_le_bytes();
                records.extend([input.2 as u8, input.1 as u8, low, high]);
            }
        }
    };
    menus(&mut records, lead);
    for made in matches {
        records.extend(made.records.concat());
        menus(&mut records, 500);
    }
    records
}

#[test]
fn finds_matches_with_pauses_by_their_inputs() {
    let first = make([1, 2], 900, Some(300));
    let second = make([3, 4], 700, None);
    let records = recording(1234, &[&first, &second]);
    let krec = Krec::new(&records, 8).expect("krec");

    let (_, replay) = parsed(&first.replay);
    let link = krec.locate(&replay).expect("first");
    assert_eq!((link.start, link.length), (1234, 1050));

    let (_, replay) = parsed(&second.replay);
    let link = krec.locate(&replay).expect("second");
    assert_eq!((link.start, link.length), (1234 + 1050 + 500, 800));
}

#[test]
fn follows_swapped_ports() {
    let made = make([5, 6], 900, None);
    let mut swapped = recording(300, &[&made]);
    for record in swapped.chunks_exact_mut(8) {
        record.rotate_left(4);
    }
    let krec = Krec::new(&swapped, 8).expect("krec");
    let (_, replay) = parsed(&made.replay);
    assert_eq!(krec.locate(&replay).expect("linked").start, 300);
}

#[test]
fn another_recording_does_not_link() {
    let made = make([7, 8], 900, None);
    let other = make([9, 10], 900, None);
    let records = recording(300, &[&other]);
    let krec = Krec::new(&records, 8).expect("krec");
    let (_, replay) = parsed(&made.replay);
    assert_eq!(krec.locate(&replay), None);
}

#[test]
fn altered_inputs_do_not_link() {
    let made = make([11, 12], 900, None);
    let mut records = recording(300, &[&made]);
    // as an input delay would: one player's inputs come two records late
    let before = records.clone();
    for i in 2..records.len() / 8 {
        records[8 * i..8 * i + 4].copy_from_slice(&before[8 * (i - 2)..8 * (i - 2) + 4]);
    }
    let krec = Krec::new(&records, 8).expect("krec");
    let (_, replay) = parsed(&made.replay);
    assert_eq!(krec.locate(&replay), None);
}

#[test]
fn a_match_nobody_pressed_in_is_left_unlinked() {
    let made = make([0, 0], 600, None);
    let records = recording(400, &[&made]);
    let (_, replay) = parsed(&made.replay);
    let krec = Krec::new(&records, 8).expect("krec");
    assert_eq!(krec.locate(&replay), None);
}

#[test]
fn a_match_longer_than_the_recording_does_not_link() {
    let made = make([13, 14], 900, None);
    let records = recording(0, &[&made]);
    let krec = Krec::new(&records[..8 * 200], 8).expect("krec");
    let (_, replay) = parsed(&made.replay);
    assert_eq!(krec.locate(&replay), None);
}

#[test]
fn summary_counts_frames_and_stocks() {
    let made = make([1, 2], 900, Some(300));
    let (_, replay) = parsed(&made.replay);
    let summary = summarize(&replay);
    assert_eq!(summary.frames, 1050);
    assert_eq!(input_sequences(&replay)[0].len(), 1050);
    assert!(!summary.aborted);
    assert_eq!(summary.ports[0].stocks, Some(2));
    assert_eq!(summary.ports[1].stocks, Some(0));
    assert_eq!(summary.ports[2].stocks, None);
    assert_eq!(summary.ports[0].name, "Alice");
    assert_eq!(summary.ports[2].slot, "empty");
    assert!(!summary.stage.is_empty());
}

#[test]
fn an_unreadable_file_says_why() {
    let (bytes, _) = parsed(&make([1, 2], 300, None).replay);
    let why = |data: &[u8]| {
        let summary = rmgr::parse_replay(data).map(|_| ());
        rmgk_replays::error_json(&summary.expect_err("unreadable"))["error"].clone()
    };
    assert_eq!(why(&[]), "truncated");
    assert_eq!(why(&bytes[..bytes.len() / 2]), "truncated");
    assert_eq!(header_json(&[])["error"], "truncated");
    let random: Vec<u8> = (0..4000u32).map(|i| (i * 31 + 7) as u8).collect();
    assert_eq!(why(&random), "damaged");
    assert_eq!(header_json(&random)["error"], "damaged");
    let mut newer = bytes.clone();
    newer[4] = 8;
    assert_eq!(why(&newer), "newer");
    assert_eq!(header_json(&newer)["error"], "newer");
    newer[4] = 4;
    assert_eq!(why(&newer), "older");
}

#[test]
fn copies_of_a_match_have_the_same_inputs_hash() {
    let hash = |made: &Made| summarize(&parsed(&made.replay).1).inputs;
    assert_eq!(hash(&make([1, 2], 300, None)), hash(&make([1, 2], 300, None)));
    assert_ne!(hash(&make([1, 2], 300, None)), hash(&make([3, 4], 300, None)));
}

#[test]
fn damaged_files_are_refused() {
    let made = make([1, 2], 300, None);
    let (bytes, _) = parsed(&made.replay);
    assert!(header_json(&bytes)["recordedAt"].is_u64());

    let records = recording(0, &[&made]);
    let krec = unsafe {
        rmgk_replays_krec_new(records.as_ptr(), records.len() / 8, 8)
    };
    assert!(!krec.is_null());
    let mut damaged: Vec<Vec<u8>> = vec![
        Vec::new(),
        b"not a replay".to_vec(),
        bytes[..100].to_vec(),
        bytes[..bytes.len() / 2].to_vec(),
    ];
    for at in [4, 100, 120, 160, bytes.len() - 3] {
        let mut flipped = bytes.clone();
        flipped[at] ^= 0xff;
        damaged.push(flipped);
    }
    // Whatever they give, they give it back over the C interface in one piece.
    for data in &damaged {
        unsafe {
            for string in [
                rmgk_replays_header(data.as_ptr(), data.len()),
                rmgk_replays_summary(data.as_ptr(), data.len()),
                rmgk_replays_locate(krec, data.as_ptr(), data.len()),
            ] {
                rmgk_replays_string_free(string);
            }
        }
    }
    for data in &damaged[..4] {
        unsafe {
            let summary = rmgk_replays_summary(data.as_ptr(), data.len());
            let text = std::ffi::CStr::from_ptr(summary).to_string_lossy();
            assert!(text.starts_with("{\"error\":"), "{text}");
            rmgk_replays_string_free(summary);
            assert!(rmgk_replays_locate(krec, data.as_ptr(), data.len()).is_null());
        }
    }
    unsafe { rmgk_replays_krec_free(krec) };
}

#[test]
fn nonsense_records_make_no_handle() {
    assert!(Krec::new(&[0; 10], 8).is_none());
    assert!(Krec::new(&[0; 12], 6).is_none());
    assert!(Krec::new(&[0; 40], 20).is_none());
}

#[test]
fn a_match_between_cpus_is_found_by_the_watchers_inputs() {
    let mut made = make([15, 16], 900, None);
    made.replay.match_start.slot_type[0] = SlotType::Cpu;
    made.replay.match_start.slot_type[1] = SlotType::Cpu;
    let records = recording(200, &[&made]);
    let krec = Krec::new(&records, 8).expect("krec");
    let (_, replay) = parsed(&made.replay);
    assert_eq!(krec.locate(&replay).expect("linked").start, 200);
}

#[test]
fn processed_inputs_of_older_replays_are_still_found() {
    let mut made = make([17, 18], 1500, None);
    // what an older recorder kept: the processed input, and no countdown
    made.replay.input_kind = None;
    made.replay.countdown_frames.clear();
    for data in made
        .replay
        .frames
        .iter_mut()
        .flat_map(|f| f.ports.iter_mut().flatten())
    {
        let raw = ControllerInput::from(&data.input);
        let kept = derive_processed_input(raw, 0);
        data.input.buttons = kept.buttons & !0x1000;
        data.input.stick_x = kept.stick_x;
        data.input.stick_y = kept.stick_y;
    }
    let records = recording(500, &[&made]);
    let krec = Krec::new(&records, 8).expect("krec");
    let (_, replay) = parsed(&made.replay);
    let link = krec.locate(&replay).expect("linked");
    // the records hold the countdown the replay left out
    assert_eq!(
        link.start,
        500 + i64::from(COUNTDOWN) - 390.min(500 + i64::from(COUNTDOWN))
    );
    assert_eq!(link.start + link.length, 500 + i64::from(COUNTDOWN) + 1500);
}

#[test]
fn stages_are_named_by_the_build_and_names_stay_utf8() {
    let mut made = make([1, 2], 300, None);
    made.replay.match_start.player_names[0] = "テスト".into();
    for (game, id, name) in [
        ("SmashRemix2.0.1", 0x37, "Fray's Stage"),
        ("SmashRemix1.5.2", 0x37, "Fray's Stage"),
        ("SmashRemix2.0.1", 0x42, "Mushroom Kingdom \u{3a9}"),
    ] {
        made.replay.good_name = game.into();
        if let Some(settings) = made.replay.match_settings.as_mut() {
            settings.stage_id = id;
        }
        let (bytes, _) = parsed(&made.replay);
        // as the window gets it, over the C interface
        let text = unsafe {
            let string = rmgk_replays_summary(bytes.as_ptr(), bytes.len());
            let text = std::ffi::CStr::from_ptr(string).to_str().expect("UTF-8").to_owned();
            rmgk_replays_string_free(string);
            text
        };
        assert!(text.contains(&format!("\"stage\":\"{name}\"")), "{text}");
        assert!(text.contains("\"name\":\"テスト\""), "{text}");
    }
}

/// A match whose players press as `seed` says, after `quiet` frames of
/// leaving the pads alone.
fn played(seed: u32, quiet: usize, frames: i32) -> Replay {
    let mut replay = make([1, 2], frames, None).replay;
    let all = replay.countdown_frames.iter_mut().chain(&mut replay.frames);
    for (at, frame) in all.enumerate() {
        for data in frame.ports.iter_mut().flatten() {
            data.input.buttons = 0;
            data.input.stick_x = 0;
            data.input.stick_y = 0;
            if at >= quiet && (at as u32 / 7 + seed) % 2 == 0 {
                data.input.stick_x = 60 + ((at as u32 / 7 * seed) % 20) as i8;
            }
        }
    }
    parsed(&replay).1
}

#[test]
fn only_a_file_that_starts_the_same_way_throughout_is_a_copy() {
    let whole = played(3, 200, 2000);
    assert!(summarize(&whole).pressed);
    assert!(begins_with(&whole, &played(3, 200, 900)));
    assert!(begins_with(&whole, &whole));
    assert!(!begins_with(&played(3, 200, 900), &whole));
    // two short matches, and a rematch, that start without a press
    assert!(!begins_with(&played(5, 200, 900), &played(3, 200, 700)));
    assert!(!begins_with(&whole, &played(5, 200, 900)));
    // nothing but the neutral start to compare
    assert!(!begins_with(&whole, &played(5, 200, 150)));
    // nobody there
    let idle = played(3, 100_000, 2000);
    assert!(!summarize(&idle).pressed);
    assert!(!begins_with(&idle, &idle));
    assert!(!begins_with(&idle, &played(3, 100_000, 900)));
}

/// The summary's desync fields for a match of the original game.
fn desync_of(change: impl FnOnce(&mut SerializableReplay), frames: i32) -> (String, Option<usize>) {
    let mut replay = make([1, 2], frames, None).replay;
    replay.good_name = rmgr::GoodName::SUPER_SMASH_BROS_U.into();
    change(&mut replay);
    let summary = summarize(&parsed(&replay).1);
    (summary.desync.into(), summary.desync_frame)
}

fn converted_by_rmgk(replay: &mut SerializableReplay) {
    replay.session_settings = Some(SessionSettings {
        gfx_plugin: Some("RMG-Video-Null".into()),
        ..Default::default()
    });
}

#[test]
fn only_converted_files_are_checked_for_desyncs() {
    let checked = ("noSigns".to_string(), None);
    let not = ("notChecked".to_string(), None);
    assert_eq!(desync_of(converted_by_rmgk, 2000), checked);
    assert_eq!(
        desync_of(|r| r.client_name = "PJ64KVE converter 2".into(), 2000),
        checked
    );
    // a live recording
    assert_eq!(desync_of(|_| {}, 2000), not);
    // shorter than the check was tried on
    assert_eq!(desync_of(converted_by_rmgk, 900), not);
    // another game
    assert_eq!(
        desync_of(
            |r| {
                converted_by_rmgk(r);
                r.good_name = "SmashRemix2.0.1".into();
            },
            2000
        ),
        not
    );
}

#[test]
fn a_smash_remix_1_5_2_character_is_named_by_that_build() {
    let mut made = make([1, 2], 300, None);
    made.replay.good_name = "SmashRemix1.5.2".into();
    made.replay.match_settings.as_mut().unwrap().character_id = [0x48, 1, 0, 0];
    let (_, replay) = parsed(&made.replay);
    let summary = summarize(&replay);
    // that build's ids from 0x48 on are five short of the later ones
    assert_eq!(
        summary.ports[0].character,
        get_character_name(0x4d, Language::En)
    );
    assert_eq!(
        summary.ports[1].character,
        get_character_name(1, Language::En)
    );
}

#[test]
fn rom_patches_are_passed_through() {
    let mut made = make([1, 2], 300, None);
    made.replay.has_rom_patch_data = Some(true);
    made.replay.rom_patches = vec![
        RomPatch {
            kind: 1,
            fix_number: 3,
            hash: 0xab,
            ..Default::default()
        },
        RomPatch {
            kind: 2,
            hash: u64::MAX,
            id: "option".into(),
            param: "choice".into(),
            ..Default::default()
        },
    ];
    let (_, replay) = parsed(&made.replay);
    let summary = summarize(&replay);
    assert!(summary.rom_patches_declared);
    assert_eq!(summary.rom_patches.len(), 2);
    assert_eq!(summary.rom_patches[0].fix_number, 3);
    assert_eq!(summary.rom_patches[0].hash, "00000000000000ab");
    assert_eq!(summary.rom_patches[1].hash, "ffffffffffffffff");
    assert_eq!(summary.rom_patches[1].param, "choice");
    assert_eq!(summary.required_rom_patches.len(), 2);
}

#[test]
fn no_patches_differs_from_not_saying() {
    let mut made = make([1, 2], 300, None);
    made.replay.has_rom_patch_data = Some(true);
    let (_, replay) = parsed(&made.replay);
    let summary = summarize(&replay);
    assert!(summary.rom_patches_declared && summary.rom_patches.is_empty());

    // as files from before the event
    made.replay.has_rom_patch_data = Some(false);
    let (_, replay) = parsed(&made.replay);
    let summary = summarize(&replay);
    assert!(!summary.rom_patches_declared && summary.rom_patches.is_empty());
}

/// Makes a replay what an older recorder kept: processed input, with neither
/// countdown nor pauses.
fn as_older_recorders_did(replay: &mut SerializableReplay) {
    replay.input_kind = None;
    replay.has_pause_data = None;
    replay.countdown_frames.clear();
    replay.pauses.clear();
    for data in replay
        .frames
        .iter_mut()
        .flat_map(|f| f.ports.iter_mut().flatten())
    {
        let kept = derive_processed_input(ControllerInput::from(&data.input), 0);
        data.input.buttons = kept.buttons & !0x1000;
        data.input.stick_x = kept.stick_x;
        data.input.stick_y = kept.stick_y;
    }
}

#[test]
fn an_older_replay_is_found_around_a_pause_it_did_not_keep() {
    // early and late in the match, so the longer part is on either side
    for pause_after in [200, 1300] {
        let mut made = make([19, 20], 1500, Some(pause_after));
        as_older_recorders_did(&mut made.replay);
        let records = recording(500, &[&made]);
        let krec = Krec::new(&records, 8).expect("krec");
        let (_, replay) = parsed(&made.replay);
        let link = krec.locate(&replay).expect("linked");
        let first = 500 + i64::from(COUNTDOWN);
        assert_eq!(
            link.start,
            first - 390.min(first),
            "pause after {pause_after}"
        );
        // the pause's 50 records are part of the match, so it plays to its end
        assert_eq!(link.start + link.length, first + 1550);
    }
}

#[test]
fn an_older_replay_may_have_one_port_that_agrees_a_little_less() {
    let mut made = make([21, 22], 1500, None);
    as_older_recorders_did(&mut made.replay);
    let records = recording(500, &[&made]);
    // as hitlag does: a stretch of one port's frames isn't what the pad says
    let spoil = |replay: &mut SerializableReplay, port: usize| {
        for frame in replay.frames.iter_mut().skip(600).take(50) {
            frame.ports[port].as_mut().unwrap().input.stick_x ^= 1;
        }
    };
    spoil(&mut made.replay, 1);
    let krec = Krec::new(&records, 8).expect("krec");
    let (_, replay) = parsed(&made.replay);
    assert!(krec.locate(&replay).is_some());
    // not two of them
    spoil(&mut made.replay, 0);
    let (_, replay) = parsed(&made.replay);
    assert!(krec.locate(&replay).is_none());
}

#[test]
fn an_older_replay_still_needs_its_own_recording() {
    let mut made = make([23, 24], 1500, None);
    as_older_recorders_did(&mut made.replay);
    let other = make([25, 26], 3000, None);
    let records = recording(500, &[&other]);
    let krec = Krec::new(&records, 8).expect("krec");
    let (_, replay) = parsed(&made.replay);
    assert!(krec.locate(&replay).is_none());
}

/// A `.krec` of two players holding `records`.
fn krec_file(records: &[u8], timestamp: i32) -> Vec<u8> {
    let mut file = vec![0u8; 400];
    file[..4].copy_from_slice(b"KRC1");
    file[132..135].copy_from_slice(b"SSB");
    file[260..264].copy_from_slice(&timestamp.to_le_bytes());
    file[264..268].copy_from_slice(&1i32.to_le_bytes());
    file[268..272].copy_from_slice(&2i32.to_le_bytes());
    file[272..277].copy_from_slice(b"Alice");
    file[304..307].copy_from_slice(b"Bob");
    for record in records.chunks_exact(8) {
        file.push(0x12);
        file.extend(8u16.to_le_bytes());
        file.extend(record);
    }
    file
}

/// Writes the files the scanner's test reads:
/// `cargo test -- --ignored write_scanner_fixtures`.
#[test]
#[ignore]
fn write_scanner_fixtures() {
    const START: u64 = 1_800_000_000;
    let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../Tests/Replay/data");
    let write = |name: &str, data: &[u8]| {
        let path = root.join(name);
        std::fs::create_dir_all(path.parent().expect("folder")).expect("folder");
        std::fs::write(path, data).expect("write");
    };
    let replay = |name: &str, made: &Made, seconds: u64, client: &str| {
        let mut replay = made.replay.clone();
        replay.recorded_at_epoch_millis = (START + seconds) * 1000;
        replay.client_name = client.into();
        write(name, &parsed(&replay).0);
    };

    let first = make([1, 2], 300, None);
    let second = make([3, 4], 300, None);
    let unrecorded = make([5, 6], 300, None);
    let older = make([7, 8], 300, None);
    write(
        "Records/game.krec",
        &krec_file(&recording(100, &[&first, &second]), START as i32),
    );
    replay("Replays/2027/session/first.rmgr", &first, 2, "RMG-K test");
    replay("Replays/2027/session/second.rmgr", &second, 20, "RMG-K test");
    replay("Replays/2027/session/extra.rmgr", &unrecorded, 40, "RMG-K test");
    // the other player's file of a match the recording has
    replay("Replays/other/first.rmgr", &first, 3, "RMG-K other");
    // the day before the recording
    let mut before = older.replay.clone();
    before.recorded_at_epoch_millis = (START - 86_400) * 1000;
    write("Replays/old/older.rmgr", &parsed(&before).0);
}
