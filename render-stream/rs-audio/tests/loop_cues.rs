//! Lanes gated by loop cues, over the sequence the capture sends a listener that joins while
//! loops run and hears its effects muted and restored. The capture's cue test builds the same
//! messages from its own output and holds them to the included file.

#[path = "common/session.rs"]
mod session;

use serde_json::Value;
use session::Client;

const SEQUENCE: &str = include_str!("../../capture/test/rs_audio_loop_cues.inc");

/// The lane of each group in the client's `track-ready`.
const MUSIC: u8 = 1;
const SFX: u8 = 2;

fn heard(client: &mut Client, lane: u8, epoch: u32) -> bool {
    client.lane_block(lane, epoch, 0);
    client.play(100)
}

#[test]
fn lanes_stay_open_while_a_loop_runs() {
    let mut client = Client::started();
    let mut steps = Vec::new();
    let mut epoch = 0;
    for line in SEQUENCE.lines() {
        if line.starts_with('{') {
            let mut text: Value = serde_json::from_str(line).expect("message");
            let members = text.as_object_mut().expect("object");
            let kind = members.remove("type").expect("type");
            client.event(kind.as_str().expect("a type"), text);
        } else if let Some(step) = line.strip_prefix("# ") {
            let (name, want) = step.split_once(' ').expect("a step and its lanes");
            epoch += 1;
            let sfx = u8::from(heard(&mut client, SFX, epoch));
            let music = u8::from(heard(&mut client, MUSIC, epoch));
            assert_eq!(format!("sfx={sfx} music={music}"), want, "{name}");
            steps.push(name);
            client.assert_open();
        }
    }
    assert_eq!(
        steps,
        [
            "connected",
            "one-stopped",
            "music-muted",
            "music-restored",
            "sfx-muted",
            "sfx-restored",
            "all-stopped"
        ]
    );
}
