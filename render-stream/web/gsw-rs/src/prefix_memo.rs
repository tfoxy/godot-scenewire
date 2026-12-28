//! Verified payloads and record digests reused only during an unmeasured replay prefix.

use render_stream_core::apply::payloads::{verify_decode_levels, Decoded, HashBuild, PayloadStage};
use render_stream_core::state::Hash;
use render_stream_core::wire;
use std::collections::HashMap;

struct MemoEntry {
    decoded: Decoded,
    bytes: usize,
    had_opacity: bool,
}

#[derive(Default)]
pub(crate) struct PrefixMemo {
    payloads: HashMap<Hash, MemoEntry, HashBuild>,
    digests: Vec<Option<Hash>>,
    payload_hits: u64,
    digest_hits: u64,
}

impl PrefixMemo {
    pub fn reset_hits(&mut self) {
        self.payload_hits = 0;
        self.digest_hits = 0;
    }

    pub fn stage(
        &mut self,
        stage: &mut PayloadStage,
        bytes: &[u8],
        hash: &Hash,
        version: u8,
    ) -> Result<(), wire::Error> {
        let decoded = match verify_decode_levels(bytes, hash, version, true, stage.lower_levels) {
            Ok(decoded) => decoded,
            Err(error) => {
                stage.take(hash);
                stage.refused_count += 1;
                return Err(error);
            }
        };
        let mut saved = decoded.clone();
        let had_opacity = if let Decoded::Texture(t) = &mut saved {
            t.opacity.take().is_some()
        } else {
            false
        };
        self.payloads.insert(
            *hash,
            MemoEntry {
                decoded: saved,
                bytes: bytes.len(),
                had_opacity,
            },
        );
        stage.put(*hash, decoded, bytes.len(), true);
        Ok(())
    }

    pub fn stage_hit(&mut self, stage: &mut PayloadStage, hash: &Hash) -> bool {
        let Some(entry) = self.payloads.get(hash) else {
            return false;
        };
        let fresh = match entry.decoded.clone() {
            Decoded::Texture(t) if entry.had_opacity => Decoded::Texture(t.with_opacity()),
            decoded => decoded,
        };
        stage.put(*hash, fresh, entry.bytes, true);
        self.payload_hits += 1;
        true
    }

    pub fn digest(&mut self, index: usize, bytes: &[u8]) -> Hash {
        if self.digests.len() <= index {
            self.digests.resize(index + 1, None);
        }
        if let Some(hash) = self.digests[index] {
            self.digest_hits += 1;
            hash
        } else {
            let hash = wire::record_sha256(bytes);
            self.digests[index] = Some(hash);
            hash
        }
    }

    pub fn json(&self, enabled: bool) -> String {
        let bytes: usize = self.payloads.values().map(|entry| entry.bytes).sum();
        format!(
            "{{\"enabled\":{enabled},\"payload_hits\":{},\"payload_entries\":{},\"payload_bytes\":{bytes},\"digest_hits\":{}}}",
            self.payload_hits, self.payloads.len(), self.digest_hits,
        )
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;
    use crate::GswRs;
    use render_stream_core::validate::{DigestPolicy, Options, Validator};
    use std::sync::Arc;

    fn receiver(options: &str) -> GswRs {
        std::panic::set_hook(Box::new(|p| {
            web_sys::console::error_1(&p.to_string().into())
        }));
        GswRs::new_without_canvas(options).unwrap()
    }

    fn stage(g: &mut GswRs, bytes: &[u8], hash: &Hash) -> i32 {
        g.alloc_payload(bytes.len());
        g.payload_buf.copy_from_slice(bytes);
        g.stage_payload(bytes.len(), &hash.to_hex())
    }

    fn provide(g: &mut GswRs, hash: Hash) {
        g.needed = vec![hash];
        g.provide_cursor = 0;
        assert_eq!(g.provide_staged(), 0, "{}", g.error());
    }

    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_prefix_memo_payload_repeats() {
        let bytes = include_bytes!("../../../protocol/golden-24/sha256/e65a0caf1a46175e39e501f3000016c9b56958648fda140874f93c9fcbd03fa9.grt");
        let hash = wire::sha256(bytes);
        let mut g = receiver("{}");
        g.framed_stream = true;
        g.set_prefix_memo(true);
        g.set_no_execute(true);
        assert_eq!(g.memo_stage(&hash.to_hex()), 0);
        assert_eq!(g.memo_stage("bad"), -1);
        assert_eq!(stage(&mut g, bytes, &hash), 0);
        provide(&mut g, hash);
        let first = g.payloads.textures[&hash].clone();
        let opacity = first.opacity.as_ref().unwrap();
        assert_eq!(opacity.heap_bytes(), 0);
        opacity.region(0, 0, first.width as i64 - 1, first.height as i64 - 1);
        assert!(opacity.heap_bytes() > 0);
        let expected_verify = g.payload_verify_json();
        assert_eq!(g.reset(), 0);
        assert!(g.ff_no_execute, "reset keeps the caller's ff toggle");
        assert_eq!(g.memo_stage(&hash.to_hex()), 1);
        assert_eq!(g.stage.staged_count, 1);
        provide(&mut g, hash);
        assert_eq!(g.payload_verify_json(), expected_verify);
        let second = &g.payloads.textures[&hash];
        let Decoded::Texture(fresh) =
            render_stream_core::apply::payloads::verify_decode(bytes, &hash, 8, true).unwrap()
        else {
            panic!()
        };
        assert_eq!(second.rgba, fresh.rgba);
        assert!(Arc::ptr_eq(&first.rgba, &second.rgba));
        assert_eq!(second.compressed, fresh.compressed);
        assert_eq!(second.half, fresh.half);
        assert_eq!(second.floats, fresh.floats);
        assert_eq!(second.format, fresh.format);
        assert_eq!((second.width, second.height), (fresh.width, fresh.height));
        assert_eq!(second.mipmaps, fresh.mipmaps);
        assert_eq!(second.data_len, fresh.data_len);
        let second_opacity = second.opacity.as_ref().unwrap();
        assert!(!Arc::ptr_eq(opacity, second_opacity));
        assert_eq!(
            second_opacity.heap_bytes(),
            0,
            "memo hit starts with a lazy table"
        );
        let mut baseline = receiver("{}");
        baseline.framed_stream = true;
        assert_eq!(stage(&mut baseline, bytes, &hash), 0);
        provide(&mut baseline, hash);
        assert_eq!(g.payload_verify_json(), baseline.payload_verify_json());
        assert_eq!(g.prefix_memo.payload_hits, 1);
        g.reset();
        assert_eq!(g.prefix_memo.payload_hits, 0);
        assert_eq!(g.prefix_memo.payloads.len(), 1);
        // Replacing the recording invalidates decoded values as well as digests.
        g.alloc_recording(0);
        assert_eq!(g.memo_stage(&hash.to_hex()), 0);
    }

    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_prefix_memo_prefix_only_and_verified() {
        let bytes = include_bytes!("../../../protocol/golden-24/sha256/e65a0caf1a46175e39e501f3000016c9b56958648fda140874f93c9fcbd03fa9.grt");
        let hash = wire::sha256(bytes);
        for options in ["{}", r#"{"sabotage":["skip-payload-hash"]}"#] {
            let mut g = receiver(options);
            g.framed_stream = true;
            g.set_prefix_memo(true);
            assert_eq!(stage(&mut g, bytes, &hash), 0);
            assert!(
                g.prefix_memo.payloads.is_empty(),
                "paced staging must not populate"
            );
            g.set_no_execute(true);
            if options != "{}" {
                assert_eq!(stage(&mut g, bytes, &hash), 0);
                assert!(
                    g.prefix_memo.payloads.is_empty(),
                    "unverified payloads cannot populate"
                );
                continue;
            }
            assert_eq!(stage(&mut g, bytes, &hash), 0);
            assert_eq!(g.prefix_memo.payloads.len(), 1);
            g.set_no_execute(false);
            assert_eq!(g.memo_stage(&hash.to_hex()), 0, "paced lookup must miss");
            assert_eq!(g.prefix_memo.payload_hits, 0);
            g.set_no_execute(true);
            g.set_prefix_memo(false);
            assert_eq!(g.memo_stage(&hash.to_hex()), 0, "disabled memo must miss");
            g.set_prefix_memo(true);
            let before = g.prefix_memo.payloads.len();
            assert_eq!(stage(&mut g, bytes, &Hash([0; 32])), -1);
            assert_eq!(g.prefix_memo.payloads.len(), before);
            assert_eq!(g.verify.refused, 1);
            assert_eq!(g.stage.refused_count, 1);
            assert!(!g.stage.has(&Hash([0; 32])));
        }
    }

    fn recording(g: &mut GswRs) {
        let data = include_bytes!("../../../protocol/golden-24/scene-full.rs24");
        g.alloc_recording(data.len());
        g.data.copy_from_slice(data);
        assert!(g.load(data.len()) > 0);
    }

    fn accept_records(g: &mut GswRs) {
        let opts = Options {
            digest: DigestPolicy::Deferred,
            ..Options::new(24)
        };
        let span = g.spans[0];
        let mut validator = Validator::new(span.bytes(&g.data), span.offset, opts).unwrap();
        for span in &g.spans[1..4] {
            validator.accept(span.bytes(&g.data), span.offset).unwrap();
        }
        g.validator = Some(validator);
        g.accepted = (0..4).collect();
    }

    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_prefix_memo_record_digests() {
        let mut g = receiver("{}");
        recording(&mut g);
        g.set_prefix_memo(true);
        g.set_no_execute(true);
        for repeat in 0..3 {
            g.reset();
            accept_records(&mut g);
            assert_eq!(g.digest(), 4);
            assert_eq!(g.digest(), 0);
            assert_eq!(g.prefix_memo.digest_hits, if repeat == 0 { 0 } else { 4 });
            for (index, digest) in g
                .validator
                .as_ref()
                .unwrap()
                .record_digests()
                .iter()
                .enumerate()
            {
                assert_eq!(
                    *digest,
                    Some(wire::record_sha256(g.spans[index].bytes(&g.data)))
                );
            }
            assert_eq!(g.stats.digests_pending, 0);
        }
        g.reset();
        g.set_no_execute(false);
        accept_records(&mut g);
        assert_eq!(g.digest(), 4);
        assert_eq!(
            g.prefix_memo.digest_hits, 0,
            "paced digest cannot read the memo"
        );
        g.set_no_execute(true);
        let bytes = include_bytes!("../../../protocol/golden-24/sha256/e65a0caf1a46175e39e501f3000016c9b56958648fda140874f93c9fcbd03fa9.grt");
        let hash = wire::sha256(bytes);
        assert_eq!(stage(&mut g, bytes, &hash), 0);
        assert_eq!(g.prefix_memo.payloads.len(), 1);
        let len = g.data.len();
        assert!(g.load(len) > 0);
        assert!(g.prefix_memo.digests.is_empty());
        assert!(g.prefix_memo.payloads.is_empty());
        g.set_no_execute(false);
        g.reset();
        accept_records(&mut g);
        assert_eq!(g.digest(), 4);
        assert!(
            g.prefix_memo.digests.is_empty(),
            "paced digest cannot populate"
        );
        g.reset();
        g.set_no_execute(true);
        g.opts.digest_skip = true;
        accept_records(&mut g);
        assert_eq!(g.digest(), 3);
        assert_eq!(g.stats.digests_pending, 1);
        assert_eq!(
            g.prefix_memo.digests.len(),
            3,
            "digest-skip must still leave the newest digest owed"
        );
    }
}
