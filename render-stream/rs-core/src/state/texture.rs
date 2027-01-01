//! Resolved textures, canvas textures, and payload variants.

use super::{AdoptedContent, CanvasMaps, EntryStatus, Filter, Hash, Id, Origin, Repeat};

// render-stream.md "Textures and variants": the encoding of a texture variant, in wire (sorted) order.
wire_enum!(VariantEncoding { Block = "block", Uastc = "uastc", Etc1s = "etc1s", Astc = "astc", Astc4096 = "astc4096" });

/// The longest side of an `astc4096` body.
pub const ASTC_LIMIT: i64 = 4096;

/// The size of the `astc4096` body of a `w` x `h` entry (render-stream.md "Texture payload"), or
/// None when the entry fits the limit and may not have one.
pub fn astc4096_size(w: i64, h: i64) -> Option<(i64, i64)> {
    let longest = w.max(h);
    let side = |s: i64| ((2 * s * ASTC_LIMIT + longest) / (2 * longest)).max(1);
    (longest > ASTC_LIMIT).then(|| (side(w), side(h)))
}

impl VariantEncoding {
    /// The generated variants the host may still be preparing (`pending`).
    pub fn is_astc(self) -> bool {
        matches!(self, VariantEncoding::Astc | VariantEncoding::Astc4096)
    }

    /// The size of a body of this encoding for a `w` x `h` entry; None when the entry may not
    /// carry the encoding.
    pub fn body_size(self, w: i64, h: i64) -> Option<(i64, i64)> {
        match self {
            VariantEncoding::Astc4096 => astc4096_size(w, h),
            _ => Some((w, h)),
        }
    }
}

/// The variants a live host is still preparing for an entry's version (`pending`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PendingVariants {
    pub astc: bool,
    pub astc4096: bool,
}

impl PendingVariants {
    pub const NONE: PendingVariants = PendingVariants { astc: false, astc4096: false };
    pub const ASTC: PendingVariants = PendingVariants { astc: true, astc4096: false };
    pub const ASTC4096: PendingVariants = PendingVariants { astc: false, astc4096: true };
    pub const BOTH: PendingVariants = PendingVariants { astc: true, astc4096: true };

    /// From the wire value; None when it is not one of the three legal lists.
    pub fn parse(text: &[u8]) -> Option<PendingVariants> {
        match text {
            b"astc" => Some(Self::ASTC),
            b"astc4096" => Some(Self::ASTC4096),
            b"astc,astc4096" => Some(Self::BOTH),
            _ => None,
        }
    }

    /// The wire value; None when nothing is pending and the key is absent.
    pub fn text(self) -> Option<&'static str> {
        match (self.astc, self.astc4096) {
            (false, false) => None,
            (true, false) => Some("astc"),
            (false, true) => Some("astc4096"),
            (true, true) => Some("astc,astc4096"),
        }
    }

    pub fn any(self) -> bool {
        self.astc || self.astc4096
    }

    pub fn has(self, encoding: VariantEncoding) -> bool {
        match encoding {
            VariantEncoding::Astc => self.astc,
            VariantEncoding::Astc4096 => self.astc4096,
            _ => false,
        }
    }
}

// render-stream.md "Non-root viewports": /16 adds `viewport` and `proxy` (meta-schema below /16).
wire_enum!(TextureKind {
    Image = "image",
    Placeholder = "placeholder",
    Canvas = "canvas",
    Viewport = "viewport",
    Proxy = "proxy",
});

#[derive(Clone, PartialEq, Debug)]
pub struct CanvasTexture {
    pub diffuse: Option<Id>,
    pub filter: Filter,
    pub repeat: Repeat,
    /// `Some` exactly under the `canvas2d` grant.
    pub maps: Option<CanvasMaps>,
}

/// A texture-table entry, exactly as on the wire (render-stream.md "Textures and variants").
#[derive(Clone, PartialEq, Debug)]
pub struct Texture {
    pub id: Id,
    /// `created` below /8; `created` or `adopted` at /8.
    pub origin: Origin,
    /// /8 only: non-null exactly when `origin` is `adopted`.
    pub adopted_content: Option<AdoptedContent>,
    pub kind: TextureKind,
    pub status: EntryStatus,
    /// The wire's texture reason spelling (render-stream.md "Textures and variants").
    pub reason: Option<&'static str>,
    pub version: i64,
    pub hash: Option<Hash>,
    /// An `Image.Format` name (any string the wire carried).
    pub format: Option<Box<str>>,
    /// /8 only: the format a host decode started from; non-null exactly for a host decode.
    pub source_format: Option<Box<str>>,
    pub width: i64,
    pub height: i64,
    pub mipmaps: bool,
    pub payload_bytes: i64,
    /// /9 only (render-stream.md "Textures and variants"): the alternative payloads, sorted by
    /// encoding, at most one each; empty below /9.
    pub variants: Vec<TextureVariant>,
    /// Live ASTC preparations outstanding for this version.
    pub pending: PendingVariants,
    /// /15 only (render-stream.md "Textures and variants"): the logical `[width, height]` Godot draws an
    /// `ok` image at when it differs from the payload's `width`/`height`; `None` otherwise (and
    /// always below /15). Texel-size math (region UVs, nine-patch, `TEXTURE_PIXEL_SIZE`) uses it;
    /// the payload keeps `width`/`height`.
    pub size_override: Option<[u32; 2]>,
    /// /16 only (render-stream.md "Non-root viewports"): a `viewport` entry's viewport id; `Some`
    /// exactly on kind `viewport` (written exactly there).
    pub viewport: Option<Id>,
    /// /16 only: a `proxy` entry's `target` (null on an unsupported proxy); the key is written
    /// exactly on kind `proxy`, so `None` there is the wire's null.
    pub target: Option<Id>,
    pub canvas: Option<CanvasTexture>,
}

impl Texture {
    /// The size Godot draws this texture at: `size_override` when set, else `width`/`height`.
    pub fn logical_size(&self) -> [i64; 2] {
        match self.size_override {
            Some([w, h]) => [w as i64, h as i64],
            None => [self.width, self.height],
        }
    }

    pub fn shape(&self) -> ImageShape {
        ImageShape {
            logical: self.logical_size(),
            size: [self.width, self.height],
            mipmaps: self.mipmaps,
            format: self.format.clone(),
        }
    }
}

/// The size and format a texture entry declares. While the new content of an image is missing, a
/// receiver keeps drawing its old content only under an equal shape.
#[derive(Clone, PartialEq, Debug)]
pub struct ImageShape {
    logical: [i64; 2],
    size: [i64; 2],
    mipmaps: bool,
    format: Option<Box<str>>,
}

/// One alternative payload of an ok image texture (render-stream.md "Textures and variants").
#[derive(Clone, PartialEq, Debug)]
pub struct TextureVariant {
    pub encoding: VariantEncoding,
    /// /20 block variants only: a GOM1 body hash and its complete byte length.
    pub opacity: Option<(Hash, u64)>,
    pub hash: Hash,
    pub payload_bytes: i64,
    /// Block and ASTC variants carry their upload format.
    pub format: Option<Box<str>>,
    /// Generated encodings carry the encoder parameters.
    pub params: Option<Box<str>>,
}

impl TextureVariant {
    /// Whether an ASTC variant's params name its size: they end with `/max4096` on `astc4096` and
    /// on nothing else.
    pub fn astc_params_match(&self) -> bool {
        let limited = self.params.as_deref().is_some_and(|p| p.ends_with("/max4096"));
        limited == (self.encoding == VariantEncoding::Astc4096)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn astc4096_sizes_match_the_shared_table() {
        let table = include_str!("../../../protocol/golden-24/astc4096-sizes.txt");
        let mut rows = 0;
        for line in table.lines().filter(|l| !l.starts_with('#')) {
            let n: Vec<i64> = line.split(' ').map(|n| n.parse().unwrap()).collect();
            assert_eq!(astc4096_size(n[0], n[1]), Some((n[2], n[3])), "{line}");
            rows += 1;
        }
        assert!(rows > 20);
        assert_eq!(astc4096_size(4096, 4096), None);
        assert_eq!(astc4096_size(1, 1), None);
    }
}
