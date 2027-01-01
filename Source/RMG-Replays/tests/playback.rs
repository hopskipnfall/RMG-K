//! What a player of a match replay gets, on a made-up match.

use rmgk_replays::{playback_json, rmgk_replays_playback, rmgk_replays_string_free};
use rmgr::{
    serialize_replay, Frame, FramePortData, GameEndReason, InputFrame, InputKind, MatchEnd, MatchResult, MatchSettings,
    MatchStart, PauseFrame, PauseSpan, PausedFrame, SerializableReplay, SessionSettings, SlotType,
    StateFrame,
};

fn frame(number: i32, action: u16) -> Frame {
    let mut ports: [Option<FramePortData>; 4] = Default::default();
    ports[0] = Some(FramePortData {
        input: InputFrame {
            frame: number,
            port: 0,
            buttons: 0x8000,
            stick_x: -1,
            stick_y: 2,
        },
        state: Some(StateFrame {
            frame: number,
            action_state_id: action,
            ..Default::default()
        }),
    });
    Frame {
        frame: number,
        ports,
        ..Default::default()
    }
}

fn made() -> SerializableReplay {
    let mut paused: [Option<PauseFrame>; 4] = Default::default();
    paused[3] = Some(PauseFrame {
        port: 3,
        buttons: 0x1000,
        pausing_port: 3,
        ..Default::default()
    });
    SerializableReplay {
        game_family: "smash64".into(),
        input_kind: Some(InputKind::Raw),
        good_name: "Super Smash Bros. (U) [!]".into(),
        client_name: "RMG-K v0.9.16".into(),
        match_start: MatchStart {
            player_names: ["One".into(), "".into(), "".into(), "".into()],
            slot_type: [SlotType::Human, SlotType::Empty, SlotType::Empty, SlotType::Empty],
        },
        session_settings: Some(SessionSettings {
            count_per_op: 2,
            ..Default::default()
        }),
        match_settings: Some(MatchSettings {
            stage_id: 6,
            scene_seed: Some(-1),
            scene_seed_valid: Some(true),
            item_toggles: Some(0x0000_0001_8000_0000),
            ..Default::default()
        }),
        countdown_frames: vec![frame(-2, 5), frame(-1, 6)],
        frames: vec![frame(0, 10), frame(1, 10)],
        pauses: vec![PauseSpan {
            after_frame: 0,
            pausing_port: 3,
            frames: vec![PausedFrame {
                frame: 0,
                pause_index: 0,
                pausing_port: 3,
                ports: paused,
            }],
        }],
        has_pause_data: Some(true),
        match_end: MatchEnd {
            final_frame: 1,
            end_reason: GameEndReason::Normal,
        },
        match_result: Some(MatchResult::default()),
        ..Default::default()
    }
}

#[test]
fn a_tape_of_the_countdown_the_frames_and_their_pauses() {
    let bytes = serialize_replay(&made()).unwrap();
    let json = playback_json(&bytes);
    assert_eq!(json["error"], serde_json::Value::Null);
    assert_eq!(json["countdown"], 2);
    assert_eq!(json["anchor"], 1);
    assert_eq!(json["records"], 5);
    assert_eq!(json["settings"]["sceneSeed"], 0xFFFF_FFFFu32);
    assert_eq!(json["settings"]["itemToggles"], "0000000180000000");
    let tape = json["tape"].as_str().unwrap();
    assert_eq!(tape.len(), 5 * 32);
    assert_eq!(&tape[..32], "8000ff02000000000000000000000000");
    // the pause frame follows frame 0
    assert_eq!(&tape[3 * 32..4 * 32], "00000000000000000000000010000000");
}

#[test]
fn a_file_without_a_usable_seed_is_refused() {
    let mut replay = made();
    replay.match_settings.as_mut().unwrap().scene_seed_valid = Some(false);
    let bytes = serialize_replay(&replay).unwrap();
    assert!(playback_json(&bytes)["error"].is_string());
    assert!(playback_json(b"nonsense")["error"].is_string());
}

#[test]
fn a_remix_match_needs_its_settings() {
    let mut replay = made();
    replay.good_name = "SmashRemix2.0.1".into();
    let bytes = serialize_replay(&replay).unwrap();
    assert!(playback_json(&bytes)["error"].is_string());
}

#[test]
fn the_c_interface_returns_the_same() {
    let bytes = serialize_replay(&made()).unwrap();
    // SAFETY: a live buffer, and the returned string is freed once
    unsafe {
        let string = rmgk_replays_playback(bytes.as_ptr(), bytes.len());
        let text = std::ffi::CStr::from_ptr(string).to_str().unwrap();
        assert_eq!(
            serde_json::from_str::<serde_json::Value>(text).unwrap(),
            playback_json(&bytes)
        );
        rmgk_replays_string_free(string);
    }
}
