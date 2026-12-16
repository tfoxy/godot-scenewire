use crate::wire;
use serde_json::Value;

/// Enable the optional identity flag on scene item 18 at seq 22. The next
/// update of that item in the frozen recording clears it by omitting the key.
pub fn enable_identity_at_22(data: &[u8]) -> Vec<u8> {
    let mut out = data[..wire::MAGIC_LEN].to_vec();
    let mut sizes = Vec::new();
    let mut changed = false;
    for span in wire::split_records(data, 24).unwrap() {
        let rec = span.bytes(data);
        let frame = wire::frame(rec, span.offset).unwrap();
        let mut meta: Value = serde_json::from_slice(frame.meta).unwrap();
        if meta["type"] == "end" {
            let delta: i64 = sizes.iter().map(|(old, new)| new - old).sum();
            let stats = &mut meta["stats"];
            stats["bytes_total"] = (stats["bytes_total"].as_i64().unwrap() + delta).into();
            let (input_max, output_max) = sizes.iter().fold((0, 0), |(i, o), &(a, b)| (i.max(a), o.max(b)));
            if stats["max_record_bytes"].as_i64() == Some(input_max) {
                stats["max_record_bytes"] = output_max.into();
            }
        } else if meta["type"] != "transaction" || meta["seq"] != 22 {
            out.extend_from_slice(rec);
            sizes.push((rec.len() as i64, rec.len() as i64));
            continue;
        }
        if meta["type"] == "transaction" {
        let item = meta["items"]
            .as_array_mut()
            .unwrap()
            .iter_mut()
            .find(|item| item["id"] == 18)
            .unwrap()
            .as_object_mut()
            .unwrap();
        let position = item.keys().position(|key| key == "content_version").unwrap();
        assert!(!item.contains_key("use_identity_transform"));
        item.shift_insert(position, "use_identity_transform".into(), true.into());
        changed = true;
        }
        let meta = serde_json::to_vec(&meta).unwrap();
        let body = &rec[frame.body..];
        out.extend_from_slice(&((4 + meta.len() + body.len()) as u32).to_le_bytes());
        out.extend_from_slice(&(meta.len() as u32).to_le_bytes());
        out.extend_from_slice(&meta);
        out.extend_from_slice(body);
        sizes.push((rec.len() as i64, (8 + meta.len() + body.len()) as i64));
    }
    assert!(changed, "scene transaction 22 is missing");
    out
}
