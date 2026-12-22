//! Resolved textures, canvas textures, and payload variants.

use super::{AdoptedContent, EntryStatus, Filter, Hash, Id, Origin, Repeat};

// render-stream.md "Textures and variants": the encoding of a texture variant, in wire (sorted) order.
wire_enum!(VariantEncoding { Block = "block", Uastc = "uastc", Etc1s = "etc1s", Astc = "astc" });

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
    /// A live ASTC preparation is outstanding for this version.
    pub pending_astc: bool,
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
