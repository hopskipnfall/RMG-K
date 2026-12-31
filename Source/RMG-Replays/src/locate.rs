//! Finds where a match is in a `.krec` recording. A match replay's inputs, in
//! the order they were played, are a contiguous one-to-one run of the
//! recording's input records, so the two are lined up by the inputs alone.

use std::collections::HashMap;
use std::sync::OnceLock;

use rmgr::{input_kind, InputKind, Replay, SlotType, PORT_COUNT};
use serde::Serialize;

use crate::summary::{input_sequences, processed};

/// A port with fewer input changes than this can't be placed by them.
const MIN_CHANGES: usize = 20;
/// How many of a port's changes vote for a position.
const VOTING_CHANGES: usize = 600;
/// Of a port's changes, and of all its frames, how many must be as recorded.
/// A run that isn't the match agrees on almost none of the changes; settings
/// that alter the recorded pad (input delay, remaps) end up unlinked.
const MIN_CHANGE_AGREEMENT: f64 = 0.90;
const MIN_FRAME_AGREEMENT: f64 = 0.98;
/// How far a match may run past the recording's end (3 s).
const MAX_OVERHANG: usize = 180;
/// The countdown a match is recorded from, for replays that leave it out.
const COUNTDOWN_RECORDS: usize = 390;
/// Name fields hold this many bytes.
const NAME_BYTES: usize = 31;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize)]
pub struct Link {
    /// The input record the match's first frame read.
    pub start: i64,
    /// Recorded frames, one per input record.
    pub length: i64,
    /// Placed by its time and players, nobody having pressed enough to tell.
    pub approximate: bool,
}

/// One player's inputs in the recording, and where each change between two of
/// them happens.
struct Column {
    values: Vec<u32>,
    changes: HashMap<(u32, u32), Vec<u32>>,
}

impl Column {
    fn new(values: Vec<u32>) -> Self {
        let mut changes: HashMap<(u32, u32), Vec<u32>> = HashMap::new();
        for i in 1..values.len() {
            if values[i] != values[i - 1] {
                changes
                    .entry((values[i - 1], values[i]))
                    .or_default()
                    .push(i as u32);
            }
        }
        Self { values, changes }
    }
}

pub struct Krec {
    columns: Vec<Column>,
    /// the columns as older recorders would have kept them, made when needed
    processed: OnceLock<Vec<Column>>,
    names: Vec<String>,
}

fn name_field(name: &str) -> &[u8] {
    &name.as_bytes()[..name.len().min(NAME_BYTES)]
}

/// The positions where a sequence differs from the one before.
fn changes(sequence: &[u32]) -> Vec<usize> {
    (1..sequence.len())
        .filter(|&i| sequence[i] != sequence[i - 1])
        .collect()
}

/// How much of a port's inputs a column holds from `offset` on: of its
/// changes, and of all its frames.
fn agreement(sequence: &[u32], changed: &[usize], column: &Column, offset: usize) -> (f64, f64) {
    let overlap = sequence
        .len()
        .min(column.values.len().saturating_sub(offset));
    if overlap == 0 {
        return (0.0, 0.0);
    }
    let recorded = &column.values[offset..offset + overlap];
    let frames = sequence[..overlap]
        .iter()
        .zip(recorded)
        .filter(|(a, b)| a == b)
        .count() as f64
        / overlap as f64;
    let (mut total, mut same) = (0usize, 0usize);
    for &i in changed.iter().take_while(|&&i| i < overlap) {
        total += 1;
        same += usize::from(recorded[i] == sequence[i] && recorded[i - 1] == sequence[i - 1]);
    }
    let changes = if total == 0 {
        1.0
    } else {
        same as f64 / total as f64
    };
    (changes, frames)
}

impl Krec {
    /// `records` holds records of `width` bytes, 4 per player; `names` the
    /// players' names, one per line.
    pub fn new(records: &[u8], width: usize, names: &str) -> Option<Self> {
        if width < 4 || width % 4 != 0 || width > 4 * PORT_COUNT || records.len() % width != 0 {
            return None;
        }
        let columns = (0..width / 4)
            .map(|player| {
                Column::new(
                    records
                        .chunks_exact(width)
                        .map(|record| {
                            let at = 4 * player;
                            u32::from_le_bytes([
                                record[at],
                                record[at + 1],
                                record[at + 2],
                                record[at + 3],
                            ])
                        })
                        .collect(),
                )
            })
            .collect();
        let names = names
            .lines()
            .filter(|name| !name.is_empty())
            .map(str::to_owned)
            .collect();
        Some(Self {
            columns,
            processed: OnceLock::new(),
            names,
        })
    }

    fn records(&self) -> usize {
        self.columns.first().map_or(0, |c| c.values.len())
    }

    /// Whether everyone the match names is one of the recording's players.
    fn names_agree(&self, replay: &Replay) -> bool {
        let mut named = 0;
        for name in replay
            .match_start
            .player_names
            .iter()
            .filter(|n| !n.is_empty())
        {
            if !self.names.iter().any(|n| name_field(n) == name_field(name)) {
                return false;
            }
            named += 1;
        }
        named > 0
    }

    pub fn locate(&self, replay: &Replay, estimate: i64) -> Option<Link> {
        let mut sequences = input_sequences(replay);
        // Older replays hold the game's processed input, so compare like with
        // like.
        let columns = if input_kind(replay, 1) == InputKind::Processed {
            for value in sequences.iter_mut().flatten() {
                *value = processed(*value);
            }
            self.processed.get_or_init(|| {
                self.columns
                    .iter()
                    .map(|c| Column::new(c.values.iter().map(|&v| processed(v)).collect()))
                    .collect()
            })
        } else {
            &self.columns
        };
        let slots = replay.match_start.slot_type;
        let mut humans: Vec<usize> = (0..PORT_COUNT)
            .filter(|&port| slots[port] == SlotType::Human)
            .collect();
        // Players can watch two CPUs fight, their pads still being recorded.
        if humans.is_empty() {
            humans = (0..PORT_COUNT)
                .filter(|&port| {
                    slots[port] == SlotType::Cpu && changes(&sequences[port]).len() >= MIN_CHANGES
                })
                .collect();
        }
        let length = sequences[0].len();
        if length == 0 || length > self.records() + MAX_OVERHANG {
            return None;
        }

        let changed: Vec<Vec<usize>> = humans.iter().map(|&p| changes(&sequences[p])).collect();
        let active: Vec<usize> = (0..humans.len())
            .filter(|&i| changed[i].len() >= MIN_CHANGES)
            .collect();
        if active.is_empty() {
            return self
                .locate_by_time(replay, length, estimate)
                .map(|link| with_countdown(replay, link));
        }

        // Each change of a port's inputs votes for every offset that puts it
        // on the same change in a column; a port counts its best column.
        let mut votes: HashMap<usize, u32> = HashMap::new();
        for &i in &active {
            let sequence = &sequences[humans[i]];
            let mut best: HashMap<usize, u32> = HashMap::new();
            for column in columns {
                let mut own: HashMap<usize, u32> = HashMap::new();
                for &at in changed[i].iter().take(VOTING_CHANGES) {
                    let pair = (sequence[at - 1], sequence[at]);
                    for &record in column.changes.get(&pair).into_iter().flatten() {
                        if let Some(offset) = (record as usize).checked_sub(at) {
                            if offset + length <= self.records() + MAX_OVERHANG {
                                *own.entry(offset).or_default() += 1;
                            }
                        }
                    }
                }
                for (offset, count) in own {
                    let entry = best.entry(offset).or_default();
                    *entry = (*entry).max(count);
                }
            }
            for (offset, count) in best {
                *votes.entry(offset).or_default() += count;
            }
        }
        let mut ranked: Vec<(usize, u32)> = votes.into_iter().collect();
        ranked.sort_by_key(|&(offset, count)| (std::cmp::Reverse(count), offset));

        ranked
            .iter()
            .take(3)
            .find(|&&(offset, _)| agrees(columns, &sequences, &humans, &changed, offset))
            .map(|&(offset, _)| {
                with_countdown(
                    replay,
                    Link {
                        start: offset as i64,
                        length: length as i64,
                        approximate: false,
                    },
                )
            })
    }

    fn locate_by_time(&self, replay: &Replay, length: usize, estimate: i64) -> Option<Link> {
        if !self.names_agree(replay) {
            return None;
        }
        let last = (self.records() + MAX_OVERHANG).checked_sub(length)? as i64;
        // a little early is still this match; far outside it isn't
        if estimate < -600 || estimate > last + 600 {
            return None;
        }
        Some(Link {
            start: estimate.clamp(0, last),
            length: length as i64,
            approximate: true,
        })
    }
}

/// Replays of older recorders start at the match, not at its countdown: play
/// and skip from where the countdown began.
fn with_countdown(replay: &Replay, link: Link) -> Link {
    if !replay.countdown_frames.is_empty() {
        return link;
    }
    let before = link.start.min(COUNTDOWN_RECORDS as i64);
    Link {
        start: link.start - before,
        length: link.length + before,
        ..link
    }
}

/// Whether every human port's inputs are in a column of their own from
/// `offset` on. The port and the column needn't match: ports get swapped.
fn agrees(
    columns: &[Column],
    sequences: &[Vec<u32>; PORT_COUNT],
    humans: &[usize],
    changed: &[Vec<usize>],
    offset: usize,
) -> bool {
    let mut used = vec![false; columns.len()];
    // the ports that pressed the most choose first
    let mut order: Vec<usize> = (0..humans.len()).collect();
    order.sort_by_key(|&i| std::cmp::Reverse(changed[i].len()));
    order.into_iter().all(|i| {
        let found = columns
            .iter()
            .enumerate()
            .filter(|&(c, _)| !used[c])
            .map(|(c, column)| {
                (
                    c,
                    agreement(&sequences[humans[i]], &changed[i], column, offset),
                )
            })
            .filter(|&(_, (changes, frames))| {
                frames >= MIN_FRAME_AGREEMENT
                    && (changed[i].len() < MIN_CHANGES || changes >= MIN_CHANGE_AGREEMENT)
            })
            .max_by(|a, b| {
                (a.1 .0 + a.1 .1)
                    .partial_cmp(&(b.1 .0 + b.1 .1))
                    .unwrap_or(std::cmp::Ordering::Equal)
            });
        match found {
            Some((column, _)) => {
                used[column] = true;
                true
            }
            None => false,
        }
    })
}
