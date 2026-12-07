//! Texture delivery, receiver side: which payload of an
//! `ok` image texture a receiver fetches and uploads.
//!
//! **D3's fixed rule.** The receiver's own hello lists `texture_encodings` (its preference, from
//! `block`, `uastc`, `etc1s`, `decoded`) and `gpu_formats` (Godot's feature names it can upload:
//! `s3tc`, `bptc`, `rgtc`, `etc2`, `astc`, or `none`). The chosen payload is the first encoding of
//! `texture_encodings` that the entry lists, where `block` counts only if the variant's format
//! family is in `gpu_formats`, and `decoded` (the base entry, always present, D5) comes last
//! whatever the list says. A receiver with no transcoder never lists `uastc`/`etc1s`; one that
//! does gets no Basis choice here until G8ku, so the rule falls through to `decoded`.
//!
//! **WebGL's alignment rule (G8kwh).** WebGL refuses a BC (S3TC, BPTC, RGTC) level 0 whose width
//! or height is not a multiple of 4; desktop GL takes it. A WebGL receiver sets
//! [`DeliveryPrefs::bc_aligned_only`], and D3 then skips a BC `block` variant of such a texture,
//! and, unless the receiver's own transcoder applies the rule ([`DeliveryPrefs::transcoder_aligns`],
//! GSW), its `uastc` variant whenever `gpu_formats` states a BC family (Godot's KTX2 loader, D14,
//! would pick that family for it). The entry falls through to its next preference, `decoded` at
//! last.
//!
//! [`DeliveryPrefs::default`] is `decoded` alone: every receiver that is not configured, and every
//! stream below /9 (whose entries carry no variants), picks exactly the hash it always did.

use crate::state::{EntryStatus, Hash, Texture, TextureKind, VariantEncoding};

/// Godot's feature name for a block format (`RenderingServer.has_os_feature`):
/// the family a `block` variant needs in `gpu_formats`. None for every format
/// render-stream-9.md never offers as a variant.
pub fn block_family(format: &str) -> Option<&'static str> {
    Some(match format {
        "DXT1" | "DXT3" | "DXT5" => "s3tc",
        "BPTC_RGBA" => "bptc",
        "RGTC_R" | "RGTC_RG" => "rgtc",
        "ETC" | "ETC2_R11" | "ETC2_R11S" | "ETC2_RG11" | "ETC2_RG11S" | "ETC2_RGB8"
        | "ETC2_RGBA8" | "ETC2_RGB8A1" => "etc2",
        "ASTC_4x4" | "ASTC_8x8" => "astc",
        _ => return None,
    })
}

/// G8kwh: the block-compressed families WebGL uploads only at 4-aligned level-0 sizes.
pub fn is_bc_family(family: &str) -> bool {
    matches!(family, "s3tc" | "bptc" | "rgtc")
}

/// The families [`block_family`] knows, in the order hellos list them.
pub const FAMILIES: [&str; 5] = ["s3tc", "bptc", "rgtc", "etc2", "astc"];
/// The encodings a hello may list (render-stream-9.md "Live transport").
pub const ENCODINGS: [&str; 4] = ["block", "uastc", "etc1s", "decoded"];

/// `^[a-z0-9]+(,[a-z0-9]+)*$`, at most 96 characters (render-stream-9.md "Live transport").
pub fn valid_list(text: &str) -> bool {
    !text.is_empty()
        && text.len() <= 96
        && text.split(',').all(|part| {
            !part.is_empty()
                && part
                    .bytes()
                    .all(|b| b.is_ascii_lowercase() || b.is_ascii_digit())
        })
}

/// A receiver's delivery preferences, as its hello states them.
#[derive(Clone, Debug, PartialEq)]
pub struct DeliveryPrefs {
    /// `texture_encodings`, in order (`decoded` is implied last when absent).
    pub encodings: Vec<Box<str>>,
    /// `gpu_formats` (empty for `none`).
    pub gpu_formats: Vec<Box<str>>,
    /// D6 (G8ku): what a receiver holding a variant of the current `version` does when a variant
    /// it prefers appears at that same version. False is `keep` (the desktop default: no refetch);
    /// true is `upgrade` (refetch and re-upload). Not part of the hello.
    pub upgrade: bool,
    /// variant hashes this
    /// receiver could not transcode or upload (`delivery-transcode-failed`). D3 skips them, so the
    /// entry falls through to its next choice, at worst `decoded` (always servable). Not part of
    /// the hello; never cleared within a session (the same bytes fail the same way).
    pub refused: Vec<Hash>,
    /// G8kwh: WebGL's rule, a BC level 0 uploads only when its width and height are multiples of
    /// 4. D3 skips a BC `block` variant of a texture that is not, and (see `transcoder_aligns`)
    /// its `uastc` variant. Not part of the hello; false on a desktop GL receiver.
    pub bc_aligned_only: bool,
    /// G8kwh: the receiver's uastc transcoder applies WebGL's rule itself and picks a non-BC
    /// target for a texture that is not 4-aligned (GSW's `webglFamilies`, G8kb). False for
    /// Godot's KTX2 loader (the web export): with `bc_aligned_only`, D3 then skips such a
    /// texture's `uastc` variant whenever `gpu_formats` states a BC family.
    pub transcoder_aligns: bool,
    /// Maximum uploadable side for compressed variants. Decoded textures can be resized.
    pub max_texture_side: Option<i64>,
}

impl Default for DeliveryPrefs {
    fn default() -> Self {
        DeliveryPrefs {
            encodings: vec!["decoded".into()],
            gpu_formats: Vec::new(),
            upgrade: false,
            refused: Vec::new(),
            bc_aligned_only: false,
            transcoder_aligns: false,
            max_texture_side: None,
        }
    }
}

/// What D3 chose for one entry.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Selected<'a> {
    pub hash: Hash,
    /// `"decoded"`, `"block"` or (G8ku) `"uastc"`.
    pub encoding: &'static str,
    /// The block variant's format (None for `decoded`: the payload names its own).
    pub format: Option<&'a str>,
}

impl DeliveryPrefs {
    /// From the two hello strings. Each must be a valid list of known names (`gpu_formats` may be
    /// `none`); a name this build does not know is an error, so a typo never silently means
    /// `decoded`.
    pub fn parse(encodings: &str, gpu_formats: &str) -> Result<DeliveryPrefs, String> {
        if !valid_list(encodings) {
            return Err(format!(
                "texture_encodings {encodings:?} is not a comma-separated list of [a-z0-9]+ (<= 96 chars)"
            ));
        }
        if !valid_list(gpu_formats) {
            return Err(format!(
                "gpu_formats {gpu_formats:?} is not a comma-separated list of [a-z0-9]+ (<= 96 chars)"
            ));
        }
        let mut enc: Vec<Box<str>> = Vec::new();
        for e in encodings.split(',') {
            if !ENCODINGS.contains(&e) {
                return Err(format!(
                    "texture_encodings names {e:?} (expected block, uastc, etc1s, decoded)"
                ));
            }
            if enc.iter().any(|x| &**x == e) {
                return Err(format!("texture_encodings names {e:?} twice"));
            }
            enc.push(e.into());
        }
        let mut gpu: Vec<Box<str>> = Vec::new();
        if gpu_formats != "none" {
            for f in gpu_formats.split(',') {
                if !FAMILIES.contains(&f) {
                    return Err(format!(
                        "gpu_formats names {f:?} (expected s3tc, bptc, rgtc, etc2, astc or none)"
                    ));
                }
                if gpu.iter().any(|x| &**x == f) {
                    return Err(format!("gpu_formats names {f:?} twice"));
                }
                gpu.push(f.into());
            }
        }
        Ok(DeliveryPrefs {
            encodings: enc,
            gpu_formats: gpu,
            upgrade: false,
            refused: Vec::new(),
            bc_aligned_only: false,
            transcoder_aligns: false,
            max_texture_side: None,
        })
    }

    /// `gpu_formats` as the hello spells it (`none` when empty).
    pub fn gpu_formats_text(&self) -> String {
        if self.gpu_formats.is_empty() {
            "none".to_string()
        } else {
            self.gpu_formats.join(",")
        }
    }

    pub fn encodings_text(&self) -> String {
        self.encodings.join(",")
    }

    /// G8kb: never choose variant `hash` again (its transcode or upload failed).
    pub fn refuse(&mut self, hash: Hash) {
        if !self.refused.contains(&hash) {
            self.refused.push(hash);
        }
    }

    /// Whether the receiver can upload `family` (a [`block_family`] name).
    pub fn has_family(&self, family: &str) -> bool {
        self.gpu_formats.iter().any(|f| &**f == family)
    }

    /// G8kwh: whether WebGL's alignment rule keeps BC payloads of `t` off this receiver.
    fn bc_refused(&self, t: &Texture) -> bool {
        self.bc_aligned_only && (t.width % 4 != 0 || t.height % 4 != 0)
    }

    /// D6 (G8ku): whether a texture resident as `resident` (a hash uploaded at `resident_version`)
    /// stays as it is for entry `t` although D3 now chooses another payload: under `keep`, any
    /// payload of the entry's current version (its base hash or one of its variants) stays.
    pub fn keeps(&self, t: &Texture, resident: Hash, resident_version: i64) -> bool {
        !self.upgrade
            && t.version == resident_version
            && (t.hash == Some(resident) || t.variants.iter().any(|v| v.hash == resident))
    }

    /// Select a hinted texture with the same preferences and refusal rules as demand.
    /// The returned byte count belongs to the selected payload, not always the decoded base.
    pub fn select_hint(&self, h: &crate::meta::ResourceHint) -> Option<(Hash, &'static str, i64)> {
        let t = Texture {
            id: 0,
            origin: crate::state::Origin::Created,
            adopted_content: None,
            kind: TextureKind::Image,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            hash: Some(h.hash),
            format: Some(h.format.clone()),
            source_format: h.source_format.clone(),
            width: h.width,
            height: h.height,
            mipmaps: h.mipmaps,
            payload_bytes: h.payload_bytes,
            variants: h.variants.clone(),
            size_override: None,
            viewport: None,
            target: None,
            canvas: None,
        };
        let s = self.select(&t)?;
        let bytes = if s.hash == h.hash {
            h.payload_bytes
        } else {
            h.variants.iter().find(|v| v.hash == s.hash)?.payload_bytes
        };
        Some((s.hash, s.encoding, bytes))
    }

    /// D3 for one texture entry: None unless it is an `ok` image with a hash.
    pub fn select<'a>(&self, t: &'a Texture) -> Option<Selected<'a>> {
        if t.kind != TextureKind::Image || t.status != EntryStatus::Ok {
            return None;
        }
        let base = t.hash?;
        let decoded = Selected {
            hash: base,
            encoding: "decoded",
            format: None,
        };
        if self
            .max_texture_side
            .is_some_and(|max| t.width > max || t.height > max)
        {
            return Some(decoded);
        }
        for e in &self.encodings {
            match &**e {
                "decoded" => return Some(decoded),
                "block" => {
                    let hit = t.variants.iter().find(|v| {
                        v.encoding == VariantEncoding::Block
                            && !self.refused.contains(&v.hash)
                            && v.format
                                .as_deref()
                                .and_then(block_family)
                                .is_some_and(|fam| {
                                    self.has_family(fam)
                                        && !(is_bc_family(fam) && self.bc_refused(t))
                                })
                    });
                    if let Some(v) = hit {
                        return Some(Selected {
                            hash: v.hash,
                            encoding: "block",
                            format: v.format.as_deref(),
                        });
                    }
                }
                // G8ku: a receiver lists `uastc` only when it can transcode (the native receiver
                // and the web export: Godot's KTX2 loader, D14; G8kb: GSW's transcoder worker), so
                // a listed uastc variant wins unless its transcode already failed here (G8kb).
                // G8kwh: unless the transcoder aligns, a texture WebGL's rule refuses as BC skips its
                // uastc variant while a BC family is stated (the loader's target, D14).
                "uastc" => {
                    if !self.transcoder_aligns
                        && self.bc_refused(t)
                        && self.gpu_formats.iter().any(|f| is_bc_family(f))
                    {
                        continue;
                    }
                    if let Some(v) = t.variants.iter().find(|v| {
                        v.encoding == VariantEncoding::Uastc && !self.refused.contains(&v.hash)
                    }) {
                        return Some(Selected {
                            hash: v.hash,
                            encoding: "uastc",
                            format: None,
                        });
                    }
                }
                // etc1s: no transcoder path yet (G8ke).
                _ => {}
            }
        }
        Some(decoded)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::state::TextureVariant;

    fn tex(variants: Vec<TextureVariant>) -> Texture {
        Texture {
            id: 1,
            origin: crate::state::Origin::Created,
            adopted_content: None,
            kind: TextureKind::Image,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            hash: Some(Hash([1; 32])),
            format: Some("RGBA8".into()),
            source_format: None,
            width: 4,
            height: 4,
            mipmaps: false,
            payload_bytes: 10,
            variants,
            size_override: None,
            viewport: None,
            target: None,
            canvas: None,
        }
    }

    fn block(format: &str, b: u8) -> TextureVariant {
        TextureVariant {
            encoding: VariantEncoding::Block,
            opacity: None,
            hash: Hash([b; 32]),
            payload_bytes: 10,
            format: Some(format.into()),
            params: None,
        }
    }

    fn uastc(b: u8) -> TextureVariant {
        TextureVariant {
            encoding: VariantEncoding::Uastc,
            opacity: None,
            hash: Hash([b; 32]),
            payload_bytes: 10,
            format: None,
            params: Some("basisu-1.60/uastc-l1/zstd6/linear".into()),
        }
    }

    #[test]
    fn hint_select_reuses_demand_preferences() {
        let h = crate::meta::ResourceHint {
            hash: Hash([1; 32]),
            format: "RGBA8".into(),
            source_format: None,
            width: 4,
            height: 4,
            mipmaps: false,
            payload_bytes: 64,
            variants: vec![block("DXT1", 2)],
            path: None,
            cause: crate::meta::HintCause::Create,
            priority: 0,
        };
        let decoded = DeliveryPrefs::parse("decoded", "s3tc").unwrap();
        assert_eq!(decoded.select_hint(&h), Some((h.hash, "decoded", 64)));
        let mut block = DeliveryPrefs::parse("block,decoded", "s3tc").unwrap();
        block.bc_aligned_only = true;
        assert_eq!(block.select_hint(&h), Some((Hash([2; 32]), "block", 10)));
        let mut odd = h.clone();
        odd.width = 3;
        assert_eq!(block.select_hint(&odd), Some((h.hash, "decoded", 64)));
        block.refuse(Hash([2; 32]));
        assert_eq!(block.select_hint(&h), Some((h.hash, "decoded", 64)));
    }

    #[test]
    fn compressed_variants_and_hints_respect_max_texture_side() {
        for (encoding, variant) in [("uastc", uastc(3)), ("block", block("ASTC_4x4", 2))] {
            let mut prefs = DeliveryPrefs::parse("block,uastc,decoded", "astc").unwrap();
            for (width, height, limit, expected) in [
                (5380, 1320, None, encoding),
                (5380, 1320, Some(4096), "decoded"),
                (1320, 5380, Some(4096), "decoded"),
                (4096, 4096, Some(4096), encoding),
            ] {
                prefs.max_texture_side = limit;
                let mut t = tex(vec![variant.clone()]);
                t.width = width;
                t.height = height;
                let h = crate::meta::ResourceHint {
                    hash: t.hash.unwrap(),
                    format: "RGBA8".into(),
                    source_format: None,
                    width,
                    height,
                    mipmaps: false,
                    payload_bytes: 64,
                    variants: t.variants.clone(),
                    path: None,
                    cause: crate::meta::HintCause::Create,
                    priority: 0,
                };
                assert_eq!(
                    prefs.select(&t).unwrap().encoding,
                    expected,
                    "{width}x{height}"
                );
                let hint = if expected == "decoded" {
                    (h.hash, "decoded", 64)
                } else {
                    (variant.hash, encoding, variant.payload_bytes)
                };
                assert_eq!(prefs.select_hint(&h), Some(hint), "{width}x{height}");
            }
        }
    }

    #[test]
    fn uastc_follows_the_preference_order() {
        // G8ku: block first when its family is there, else uastc, else decoded.
        let p = DeliveryPrefs::parse("block,uastc,decoded", "s3tc").unwrap();
        let both = tex(vec![block("DXT1", 2), uastc(3)]);
        assert_eq!(p.select(&both).unwrap().encoding, "block");
        let masked = DeliveryPrefs::parse("block,uastc,decoded", "none").unwrap();
        let s = masked.select(&both).unwrap();
        assert_eq!((s.encoding, s.hash, s.format), ("uastc", Hash([3; 32]), None));
        assert_eq!(masked.select(&tex(vec![])).unwrap().encoding, "decoded");
        let no_uastc = DeliveryPrefs::parse("block,decoded", "none").unwrap();
        assert_eq!(no_uastc.select(&tex(vec![uastc(3)])).unwrap().encoding, "decoded");
    }

    #[test]
    fn keep_holds_any_payload_of_the_current_version() {
        // D6: a resident decoded copy at the entry's version stays under keep, not under upgrade.
        let mut p = DeliveryPrefs::parse("uastc,decoded", "none").unwrap();
        let t = tex(vec![uastc(3)]);
        assert!(p.keeps(&t, Hash([1; 32]), 1));
        assert!(p.keeps(&t, Hash([3; 32]), 1));
        assert!(!p.keeps(&t, Hash([1; 32]), 0), "a content change is never kept");
        assert!(!p.keeps(&t, Hash([9; 32]), 1), "a hash the entry does not list is never kept");
        p.upgrade = true;
        assert!(!p.keeps(&t, Hash([1; 32]), 1));
    }

    #[test]
    fn a_refused_variant_falls_through_to_decoded() {
        // G8kb (Q3): a variant whose transcode failed is never chosen again.
        let mut p = DeliveryPrefs::parse("uastc,decoded", "none").unwrap();
        let t = tex(vec![uastc(3)]);
        assert_eq!(p.select(&t).unwrap().encoding, "uastc");
        p.refuse(Hash([3; 32]));
        p.refuse(Hash([3; 32]));
        assert_eq!(p.refused.len(), 1);
        let s = p.select(&t).unwrap();
        assert_eq!((s.encoding, s.hash), ("decoded", Hash([1; 32])));
        let mut b = DeliveryPrefs::parse("block,uastc,decoded", "s3tc").unwrap();
        b.refuse(Hash([2; 32]));
        assert_eq!(b.select(&tex(vec![block("DXT1", 2), uastc(3)])).unwrap().encoding, "uastc");
    }

    #[test]
    fn default_is_decoded() {
        let t = tex(vec![block("DXT1", 2)]);
        let s = DeliveryPrefs::default().select(&t).unwrap();
        assert_eq!((s.encoding, s.hash), ("decoded", Hash([1; 32])));
    }

    #[test]
    fn block_needs_its_family() {
        let p = DeliveryPrefs::parse("block,decoded", "s3tc,rgtc").unwrap();
        assert_eq!(p.select(&tex(vec![block("DXT5", 2)])).unwrap().encoding, "block");
        assert_eq!(p.select(&tex(vec![block("BPTC_RGBA", 2)])).unwrap().encoding, "decoded");
        assert_eq!(p.select(&tex(vec![block("ETC2_RGB8", 2)])).unwrap().encoding, "decoded");
        assert_eq!(p.select(&tex(vec![])).unwrap().encoding, "decoded");
        let masked = DeliveryPrefs::parse("block,decoded", "none").unwrap();
        assert_eq!(masked.select(&tex(vec![block("DXT5", 2)])).unwrap().encoding, "decoded");
    }

    #[test]
    fn webgl_alignment_rule() {
        // G8kwh: a 150x110 texture on a WebGL receiver never takes BC.
        let sized = |w: i64, h: i64, v: Vec<TextureVariant>| {
            let mut t = tex(v);
            t.width = w;
            t.height = h;
            t
        };
        let mut p = DeliveryPrefs::parse("block,uastc,decoded", "s3tc,bptc,rgtc,astc").unwrap();
        let npot = sized(150, 110, vec![block("DXT5", 2), uastc(3)]);
        let aligned = sized(152, 112, vec![block("DXT5", 2), uastc(3)]);
        assert_eq!(p.select(&npot).unwrap().encoding, "block", "desktop GL: no rule");
        p.bc_aligned_only = true;
        assert_eq!(p.select(&aligned).unwrap().encoding, "block");
        let s = p.select(&npot).unwrap();
        // Conservative: the loader picks ASTC first for four components, BC for three.
        assert_eq!((s.encoding, s.hash), ("decoded", Hash([1; 32])), "the loader may pick BC");
        // A non-BC block variant of the same texture is still taken.
        assert_eq!(p.select(&sized(150, 110, vec![block("ASTC_4x4", 4)])).unwrap().encoding, "block");
        // GSW's transcoder picks a non-BC target itself: uastc stays.
        p.transcoder_aligns = true;
        assert_eq!(p.select(&npot).unwrap().encoding, "uastc");
        // No BC family stated: the loader cannot pick BC, so uastc stays.
        let mut q = DeliveryPrefs::parse("block,uastc,decoded", "astc").unwrap();
        q.bc_aligned_only = true;
        assert_eq!(q.select(&npot).unwrap().encoding, "uastc");
    }

    #[test]
    fn decoded_first_wins() {
        let p = DeliveryPrefs::parse("decoded,block", "s3tc").unwrap();
        assert_eq!(p.select(&tex(vec![block("DXT1", 2)])).unwrap().encoding, "decoded");
    }

    #[test]
    fn parse_refuses_unknown_names() {
        assert!(DeliveryPrefs::parse("block,png", "s3tc").is_err());
        assert!(DeliveryPrefs::parse("block", "s3tc,pvrtc").is_err());
        assert!(DeliveryPrefs::parse("", "none").is_err());
        assert!(DeliveryPrefs::parse("Block", "none").is_err());
        assert_eq!(
            DeliveryPrefs::parse("block,decoded", "none").unwrap().gpu_formats_text(),
            "none"
        );
    }
}
