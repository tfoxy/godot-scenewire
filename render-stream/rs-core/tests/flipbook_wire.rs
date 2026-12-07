use std::path::Path;

use render_stream_core::{canon, flipbooks::Event, goldens, validate, wire};

#[test]
fn flipbook_goldens() {
    let protocol = Path::new(env!("CARGO_MANIFEST_DIR")).join("../protocol");
    let read = |name: &str| std::fs::read(protocol.join(name)).ok();
    let data = read("golden-22/begin-cancel.rs22").unwrap();
    assert_eq!(wire::version_of_magic(&data), Some(22));
    let checks = goldens::run_golden(22, &read, Default::default());
    let failures: Vec<_> = checks.iter().filter(|check| !check.ok).collect();
    assert_eq!(checks.len(), 70);
    assert!(failures.is_empty(), "{failures:?}");

    let decoded = canon::decoded_recording(&data, 22).unwrap();
    let records = wire::split_records(&data, 22).unwrap();
    let mut validator = validate::Validator::new(
        records[0].bytes(&data),
        records[0].offset,
        validate::Options::new(22),
    )
    .unwrap();
    let first = records[1];
    assert!(matches!(
        validator.accept(first.bytes(&data), first.offset).unwrap(),
        validate::Accepted::Flipbook
    ));
    assert_eq!(validator.state().seq, 0);
    assert!(validator.flipbook_record().is_none());
    let transaction = records[2];
    validator
        .accept(transaction.bytes(&data), transaction.offset)
        .unwrap();
    let record = validator.flipbook_record().unwrap();
    let [Event::Begin(begin)] = record.events.as_slice() else {
        panic!("expected one begin event");
    };
    assert_eq!((record.seq, record.frame, record.time), (1, 1, 1000));
    assert_eq!((begin.id, begin.item, begin.command), (i64::MIN, 2, 0));
    assert_eq!(
        (begin.begin_us, begin.fps, begin.looping),
        (100, 12.5, true)
    );
    assert_eq!(begin.frames[1].texture, 2);
    assert_eq!(begin.frames[1].source, [1.25, 2.0, 3.0, 4.0]);
    assert_eq!(begin.frames[1].destination, [-2.5, 5.0, 9.0, 12.0]);
    for span in &records[3..5] {
        validator.accept(span.bytes(&data), span.offset).unwrap();
    }
    assert_eq!(
        validator.flipbook_record().unwrap().events,
        [Event::Cancel(i64::MIN)]
    );
    assert_eq!(decoded["schema"], "render-stream-22-decoded/1");
    assert_eq!(
        decoded["records"][1]["meta"]["events"][0]["flipbook_id"],
        "-9223372036854775808"
    );
}

#[test]
fn ungranted_flipbook_recording_keeps_v21_records() {
    let v21 = include_bytes!("../../protocol/golden-21/one.rs21");
    let v22 = include_bytes!("../../protocol/golden-22/no-request.rs22");
    let old = wire::split_records(v21, 21).unwrap();
    let new = wire::split_records(v22, 22).unwrap();
    assert_eq!(old.len(), new.len());
    for (old, new) in old.iter().zip(&new).skip(1) {
        assert_eq!(old.bytes(v21), new.bytes(v22));
    }
}

#[test]
fn full_flipbook_transactions_replace_the_entire_registry() {
    let data = include_bytes!("../../protocol/golden-22/begin-cancel.rs22");
    let records = wire::split_records(data, 22).unwrap();

    for reuse in [true, false] {
        let mut validator = validate::Validator::new(
            records[0].bytes(data),
            records[0].offset,
            validate::Options::new(22),
        )
        .unwrap();
        for span in &records[1..3] {
            validator.accept(span.bytes(data), span.offset).unwrap();
        }
        assert_eq!(validator.flipbook_begins().count(), 1);

        if reuse {
            // The cancel was lost before resync. Change only the association and target
            // in the original begin, retaining the old ID and identical framing lengths.
            let mut begin = records[1].bytes(data).to_vec();
            for (from, to) in [
                (br#""seq":1"#.as_slice(), br#""seq":2"#.as_slice()),
                (br#""frame":1"#, br#""frame":2"#),
                (br#""t_us":1000"#, br#""t_us":2000"#),
                (br#""item":2"#, br#""item":1"#),
            ] {
                let offset = begin
                    .windows(from.len())
                    .position(|part| part == from)
                    .unwrap();
                begin[offset..offset + from.len()].copy_from_slice(to);
            }
            validator.accept(&begin, records[3].offset).unwrap();
        }
        validator
            .accept(records[4].bytes(data), records[4].offset)
            .unwrap();
        let items: Vec<_> = validator.flipbook_begins().map(|book| book.item).collect();
        assert_eq!(items, if reuse { vec![1] } else { vec![] });
    }
}
