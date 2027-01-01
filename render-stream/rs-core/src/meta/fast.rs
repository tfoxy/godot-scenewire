//! A schema-directed fast path for transaction metas: it reads canonical JSON straight into
//! [`TxMeta`] by matching each key literally in its fixed order, with no intermediate document.
//!
//! It only ever accepts a meta that the general path (`Doc::parse` + `check_transaction` +
//! canonical form) accepts too, and then fills `TxMeta` identically: every key list, value rule and
//! ordering rule below is `check_transaction`'s, and anything it does not recognise (whitespace,
//! an escape, a number that is not a plain canonical integer, an unknown key or op, any value the
//! schema would refuse) makes it return `None`, and the caller runs the general path, which then
//! reports exactly what the TypeScript reports. Canonical form is implied: the literals have no
//! whitespace, integers are matched in their canonical spelling only, and strings may hold only
//! printable ASCII other than `"` and `\`, so the meta is also printable ASCII.

use super::*;

struct Cur<'a> {
    s: &'a [u8],
    p: usize,
}

type O<T> = Option<T>;

impl<'a> Cur<'a> {
    #[inline(always)]
    fn lit(&mut self, l: &[u8]) -> O<()> {
        let end = self.p + l.len();
        if end <= self.s.len() && &self.s[self.p..end] == l {
            self.p = end;
            Some(())
        } else {
            None
        }
    }
    #[inline(always)]
    fn peek(&self) -> u8 {
        self.s.get(self.p).copied().unwrap_or(0)
    }
    #[inline(always)]
    fn eat(&mut self, c: u8) -> bool {
        if self.peek() == c {
            self.p += 1;
            true
        } else {
            false
        }
    }
    #[inline(always)]
    fn null(&mut self) -> bool {
        if self.s[self.p..].starts_with(b"null") {
            self.p += 4;
            true
        } else {
            false
        }
    }
    /// A canonical integer (`0` or `-?[1-9][0-9]*`, at most 15 digits, never `-0`).
    #[inline(always)]
    fn int(&mut self) -> O<i64> {
        let s = self.s;
        let mut i = self.p;
        let neg = s.get(i) == Some(&b'-');
        if neg {
            i += 1;
        }
        let start = i;
        let first = *s.get(i)?;
        if !first.is_ascii_digit() {
            return None;
        }
        let mut v = (first - b'0') as i64;
        i += 1;
        if first == b'0' {
            if neg
                || s.get(i)
                    .is_some_and(|c| c.is_ascii_digit() || *c == b'.' || *c == b'e' || *c == b'E')
            {
                return None;
            }
        } else {
            while let Some(&c) = s.get(i) {
                if !c.is_ascii_digit() {
                    break;
                }
                v = v * 10 + (c - b'0') as i64;
                i += 1;
                if i - start > 16 {
                    return None;
                }
            }
            if matches!(s.get(i), Some(b'.' | b'e' | b'E')) {
                return None;
            }
            // W11c: 16 digits reach /11's 53-bit `content_version` digests (WB, "As built
            // (W11b)" 1). The general path reads a number as an f64, so only a value it holds
            // exactly (|v| <= 2^53) is read here; anything above is the general path's.
            if v > 1 << 53 {
                return None;
            }
        }
        self.p = i;
        Some(if neg { -v } else { v })
    }
    #[inline(always)]
    fn int_ge(&mut self, min: i64) -> O<i64> {
        self.int().filter(|&v| v >= min)
    }
    #[inline(always)]
    fn uint(&mut self) -> O<u64> {
        self.int_ge(0).map(|v| v as u64)
    }
    #[inline(always)]
    fn id(&mut self) -> O<Id> {
        self.int().and_then(|v| u32::try_from(v).ok())
    }
    #[inline(always)]
    fn id1(&mut self) -> O<Id> {
        self.id().filter(|&v| v >= 1)
    }
    #[inline(always)]
    fn opt_id1(&mut self) -> O<Option<Id>> {
        if self.null() {
            Some(None)
        } else {
            self.id1().map(Some)
        }
    }
    #[inline(always)]
    fn boolean(&mut self) -> O<bool> {
        if self.s[self.p..].starts_with(b"true") {
            self.p += 4;
            Some(true)
        } else if self.s[self.p..].starts_with(b"false") {
            self.p += 5;
            Some(false)
        } else {
            None
        }
    }
    /// A string of printable ASCII without `"` or `\` (anything else: the general path).
    #[inline(always)]
    fn str(&mut self) -> O<&'a [u8]> {
        if !self.eat(b'"') {
            return None;
        }
        let start = self.p;
        let s = self.s;
        let mut i = start;
        loop {
            let c = *s.get(i)?;
            if c == b'"' {
                break;
            }
            if c == b'\\' || !(0x20..=0x7e).contains(&c) {
                return None;
            }
            i += 1;
        }
        self.p = i + 1;
        Some(&s[start..i])
    }
    #[inline(always)]
    fn owned(&mut self) -> O<Box<str>> {
        // Printable ASCII is valid UTF-8.
        self.str()
            .and_then(|b| std::str::from_utf8(b).ok())
            .map(Box::from)
    }
    #[inline(always)]
    fn one_of(&mut self, options: &[&'static str]) -> O<&'static str> {
        let s = self.str()?;
        options.iter().copied().find(|o| o.as_bytes() == s)
    }
    fn enum_of<T: Copy>(&mut self, all: &[T], name: fn(T) -> &'static str) -> O<T> {
        let s = self.str()?;
        all.iter().copied().find(|&t| name(t).as_bytes() == s)
    }
    fn hash(&mut self) -> O<Hash> {
        let s = self.str()?;
        if s.len() != 64 {
            return None;
        }
        Hash::from_hex(std::str::from_utf8(s).ok()?)
    }
    /// `[` elements `]`, each read by `f`.
    #[inline(always)]
    fn list(&mut self, mut f: impl FnMut(&mut Self) -> O<()>) -> O<()> {
        if !self.eat(b'[') {
            return None;
        }
        if self.eat(b']') {
            return Some(());
        }
        loop {
            f(self)?;
            if self.eat(b',') {
                continue;
            }
            return self.eat(b']').then_some(());
        }
    }
}

fn filter(c: &mut Cur) -> O<Filter> {
    c.enum_of(Filter::ALL, Filter::as_str)
}
fn repeat(c: &mut Cur) -> O<Repeat> {
    c.enum_of(Repeat::ALL, Repeat::as_str)
}
fn origin(c: &mut Cur) -> O<Origin> {
    c.enum_of(Origin::ALL, Origin::as_str)
}

fn param(
    c: &mut Cur,
    params: &mut Vec<ParamMeta>,
    spare: &mut [Box<str>],
    start: usize,
) -> O<()> {
    c.lit(b"{\"name\":")?;
    // PH2: the previous transaction's name at this position, when it is the same (`name_spare`).
    let name = {
        let b = c.str()?;
        match spare.get_mut(params.len()) {
            Some(old) if old.as_bytes() == b => std::mem::take(old),
            // Printable ASCII (`str`'s rule) is valid UTF-8.
            _ => Box::from(std::str::from_utf8(b).ok()?),
        }
    };
    c.lit(b",\"type\":")?;
    let ty = c.enum_of(VariantType::ALL, VariantType::as_str)?;
    c.lit(b",\"n\":")?;
    let n = c.int_ge(1)?;
    c.lit(b",\"tex\":")?;
    let tex = c.opt_id1()?;
    if (ty == VariantType::Rid) != tex.is_some() {
        return None;
    }
    c.lit(b",\"f\":")?;
    let f = c.uint()?;
    c.lit(b"}")?;
    if params.len() > start
        && js_cmp(params.last().unwrap().name.as_bytes(), name.as_bytes()) != Ordering::Less
    {
        return None;
    }
    params.push(ParamMeta {
        name,
        ty,
        n: n as u64,
        tex,
        f,
    });
    Some(())
}

/// A `globals` element. What it refuses is the general path's `param-entry` or `meta-schema`.
fn global(c: &mut Cur, out: &mut Vec<ParamMeta>) -> O<()> {
    let start = out.len();
    param(c, out, &mut [], 0)?;
    let g = &out[start];
    use VariantType::*;
    let n = match g.ty {
        PackedFloat32Array => 4,
        Bool | Int | Float | Vector2 | Vector2i | Rect2 | Rect2i | Vector3 | Vector3i
        | Transform2d | Vector4 | Vector4i | Basis | Transform3d | Projection | Color | Rid
        | Nil => 1,
        _ => return None,
    };
    (g.n == n).then_some(())
}

fn command(c: &mut Cur, out: &mut Vec<CmdMeta>) -> O<()> {
    c.lit(b"{\"op\":")?;
    // PM1: `add_multimesh` is an op from /11 only (the general path's unknown op below).
    let op = Op::parse(c.str()?)?;
    let mut m = CmdMeta::new(op);
    match op {
        Op::Rect | Op::Line | Op::Circle => {
            c.lit(b",\"aa\":")?;
            m.b1 = c.boolean()?;
        }
        Op::TextureRect => {
            c.lit(b",\"tex\":")?;
            m.tex = c.opt_id1()?;
            c.lit(b",\"tile\":")?;
            m.b1 = c.boolean()?;
            c.lit(b",\"transpose\":")?;
            m.b2 = c.boolean()?;
        }
        Op::TextureRectRegion => {
            c.lit(b",\"tex\":")?;
            m.tex = c.opt_id1()?;
            c.lit(b",\"transpose\":")?;
            m.b1 = c.boolean()?;
            c.lit(b",\"clip_uv\":")?;
            m.b2 = c.boolean()?;
        }
        Op::Msdf => {
            c.lit(b",\"tex\":")?;
            m.tex = c.opt_id1()?;
            c.lit(b",\"outline\":")?;
            m.outline = c.int_ge(0)?;
        }
        Op::Polyline | Op::Multiline => {
            c.lit(b",\"aa\":")?;
            m.b1 = c.boolean()?;
            c.lit(b",\"n\":")?;
            m.n = c.uint()?;
            c.lit(b",\"colors\":")?;
            m.colors = c.uint()?;
        }
        Op::Primitive | Op::Polygon | Op::TriangleArray => {
            c.lit(b",\"tex\":")?;
            m.tex = c.opt_id1()?;
            c.lit(b",\"n\":")?;
            m.n = c.uint()?;
            c.lit(b",\"colors\":")?;
            m.colors = c.uint()?;
            c.lit(b",\"uvs\":")?;
            m.uvs = c.uint()?;
            if op == Op::TriangleArray {
                c.lit(b",\"indices\":")?;
                m.indices = c.uint()?;
                c.lit(b",\"count\":")?;
                m.count = c.int()?;
                c.lit(b",\"i\":")?;
                m.i = c.uint()?;
            }
        }
        Op::NinePatch => {
            c.lit(b",\"tex\":")?;
            m.tex = c.opt_id1()?;
            c.lit(b",\"x_axis\":")?;
            m.x_axis = c.enum_of(Axis::ALL, Axis::as_str)?;
            c.lit(b",\"y_axis\":")?;
            m.y_axis = c.enum_of(Axis::ALL, Axis::as_str)?;
            c.lit(b",\"draw_center\":")?;
            m.b1 = c.boolean()?;
        }
        Op::Mesh => {
            c.lit(b",\"mesh\":")?;
            m.mesh = c.id1()?;
            c.lit(b",\"tex\":")?;
            m.tex = c.opt_id1()?;
        }
        Op::SetTransform => {}
        Op::ClipIgnore => {
            c.lit(b",\"ignore\":")?;
            m.b1 = c.boolean()?;
            c.lit(b"}")?;
            out.push(m);
            return Some(());
        }
        Op::Multimesh => {
            c.lit(b",\"multimesh\":")?;
            m.mesh = c.id1()?;
            c.lit(b",\"tex\":")?;
            m.tex = c.opt_id1()?;
            c.lit(b"}")?;
            out.push(m);
            return Some(());
        }
        Op::Particles => {
            c.lit(b",\"particles\":")?;
            m.mesh = c.id1()?;
            c.lit(b",\"tex\":")?;
            m.tex = c.opt_id1()?;
            c.lit(b"}")?;
            out.push(m);
            return Some(());
        }
        Op::Unsupported => {
            c.lit(b",\"name\":")?;
            m.name = Some(c.owned()?);
            c.lit(b",\"reason\":")?;
            m.reason = c.enum_of(UnsupportedCmdReason::ALL, UnsupportedCmdReason::as_str)?;
            c.lit(b"}")?;
            out.push(m);
            return Some(());
        }
    }
    c.lit(b",\"f\":")?;
    m.f = c.uint()?;
    c.lit(b"}")?;
    out.push(m);
    Some(())
}

fn ids(c: &mut Cur, out: &mut Vec<Id>) -> O<Rng> {
    let start = out.len() as u32;
    c.list(|c| {
        out.push(c.id()?);
        Some(())
    })?;
    Some(Rng {
        start,
        end: out.len() as u32,
    })
}

fn ints(c: &mut Cur, out: &mut Vec<i64>) -> O<()> {
    out.clear();
    c.list(|c| {
        out.push(c.int()?);
        Some(())
    })
}

/// A `viewports` entry. Every value `check_viewport` would keep as `bad` is the general path's,
/// which reports it (`viewport-entry`).
fn viewport(c: &mut Cur) -> O<ViewportMeta> {
    c.lit(b"{\"id\":")?;
    let id = c.id1()?;
    c.lit(b",\"origin\":")?;
    let origin = match c.one_of(&["created", "adopted"])? {
        "adopted" => Origin::Adopted,
        _ => Origin::Created,
    };
    c.lit(b",\"parent\":")?;
    let parent = if c.null() { None } else { Some(c.id()?) };
    c.lit(b",\"active\":")?;
    let active = c.boolean()?;
    c.lit(b",\"active_seq\":")?;
    let active_seq = c.int_ge(0)?;
    c.lit(b",\"size\":[")?;
    let width = c.int_ge(0)?;
    c.lit(b",")?;
    let height = c.int_ge(0)?;
    c.lit(b"],\"transparent\":")?;
    let transparent = c.boolean()?;
    c.lit(b",\"update\":")?;
    let update = c.enum_of(ViewportUpdate::ALL, ViewportUpdate::as_str)?;
    c.lit(b",\"once_seq\":")?;
    let once_seq = c.int_ge(0)?;
    c.lit(b",\"clear\":")?;
    let clear = c.enum_of(ViewportClear::ALL, ViewportClear::as_str)?;
    c.lit(b",\"clear_seq\":")?;
    let clear_seq = c.int_ge(0)?;
    c.lit(b",\"disable_2d\":")?;
    let disable_2d = c.boolean()?;
    c.lit(b",\"renders_3d\":")?;
    let renders_3d = c.boolean()?;
    c.lit(b",\"hdr_2d\":")?;
    let hdr_2d = c.boolean()?;
    c.lit(b",\"msaa_2d\":")?;
    let msaa_2d = c.int_ge(0).filter(|&x| x <= 3)? as u8;
    c.lit(b",\"canvas_cull_mask\":")?;
    let canvas_cull_mask = u32::try_from(c.int()?).ok()?;
    c.lit(b",\"default_texture_filter\":")?;
    let default_texture_filter = filter(c).filter(|&x| x != Filter::Default)?;
    c.lit(b",\"default_texture_repeat\":")?;
    let default_texture_repeat = repeat(c).filter(|&x| x != Repeat::Default)?;
    c.lit(b",\"snap_2d\":[")?;
    let transforms = c.boolean()?;
    c.lit(b",")?;
    let vertices = c.boolean()?;
    c.lit(b"],\"canvases\":")?;
    let mut canvases = Vec::new();
    c.list(|c| {
        c.lit(b"[")?;
        let canvas = c.id()?;
        c.lit(b",")?;
        let layer = c.int()?;
        c.lit(b",")?;
        let sublayer = c.int()?;
        c.lit(b"]")?;
        canvases.push(ViewportCanvas {
            canvas,
            layer,
            sublayer,
        });
        Some(())
    })?;
    c.lit(b",\"f\":")?;
    let f = c.uint()?;
    c.lit(b"}")?;
    Some(ViewportMeta {
        id,
        origin,
        parent,
        active,
        active_seq,
        size: [width, height],
        transparent,
        update,
        once_seq,
        clear,
        clear_seq,
        disable_2d,
        renders_3d,
        hdr_2d,
        msaa_2d,
        canvas_cull_mask,
        default_texture_filter,
        default_texture_repeat,
        snap_2d: [transforms, vertices],
        canvases,
        f,
        bad: None,
    })
}

// A /24 entry, a `canvas2d` canvas texture's maps included, is the general parser's.
fn texture(c: &mut Cur) -> O<Texture> {
    c.lit(b"{\"id\":")?;
    let id = c.id1()?;
    c.lit(b",\"origin\":\"created\",\"kind\":")?;
    // `viewport` and `proxy` entries carry a kind key; the general path
    // reads them.
    let kind = c
        .enum_of(TextureKind::ALL, TextureKind::as_str)
        .filter(|k| !matches!(k, TextureKind::Viewport | TextureKind::Proxy))?;
    c.lit(b",\"status\":")?;
    let status = c.enum_of(EntryStatus::ALL, EntryStatus::as_str)?;
    c.lit(b",\"reason\":")?;
    let reason = if c.null() {
        None
    } else {
        Some(c.one_of(TEXTURE_REASONS)?)
    };
    c.lit(b",\"version\":")?;
    let version = c.int_ge(1)?;
    c.lit(b",\"hash\":")?;
    let hash = if c.null() { None } else { Some(c.hash()?) };
    c.lit(b",\"format\":")?;
    let format = if c.null() { None } else { Some(c.owned()?) };
    c.lit(b",\"width\":")?;
    let width = c.int_ge(0)?;
    c.lit(b",\"height\":")?;
    let height = c.int_ge(0)?;
    c.lit(b",\"mipmaps\":")?;
    let mipmaps = c.boolean()?;
    c.lit(b",\"payload_bytes\":")?;
    let payload_bytes = c.int_ge(0)?;
    c.lit(b",\"canvas\":")?;
    let canvas = if c.null() {
        None
    } else {
        c.lit(b"{\"diffuse\":")?;
        let diffuse = c.opt_id1()?;
        c.lit(b",\"filter\":")?;
        let filter = filter(c)?;
        c.lit(b",\"repeat\":")?;
        let repeat = repeat(c)?;
        c.lit(b"}")?;
        Some(CanvasTexture {
            diffuse,
            filter,
            repeat,
            maps: None,
        })
    };
    c.lit(b"}")?;
    Some(Texture {
        id,
        origin: Origin::Created,
        adopted_content: None,
        kind,
        status,
        reason,
        version,
        hash,
        format,
        source_format: None,
        width,
        height,
        mipmaps,
        payload_bytes,
        variants: Vec::new(),
        pending: Default::default(),
        size_override: None,
        viewport: None,
        target: None,
        canvas,
    })
}

/// W11c: from /8 a created mesh carries `"adopted_content":null` (an adopted one is the general
/// path's), and from /11 `"u8"` after `"f"` and a dynamic surface's null `"hash"`; the
/// `mesh-dynamic` rules over them are the validator's, as on the general path.
fn mesh(c: &mut Cur) -> O<MeshMeta> {
    c.lit(b"{\"id\":")?;
    let id = c.id1()?;
    c.lit(b",\"origin\":\"created\",\"adopted_content\":null,\"status\":")?;
    let status = c.enum_of(EntryStatus::ALL, EntryStatus::as_str)?;
    c.lit(b",\"reason\":")?;
    let reason = if c.null() {
        None
    } else {
        Some(c.one_of(MESH_REASONS)?)
    };
    c.lit(b",\"version\":")?;
    let version = c.int_ge(1)?;
    c.lit(b",\"f\":")?;
    let f = if c.null() { None } else { Some(c.uint()?) };
    let u8_offset = {
        c.lit(b",\"u8\":")?;
        if c.null() {
            None
        } else {
            Some(c.uint()?)
        }
    };
    c.lit(b",\"surfaces\":")?;
    let mut surfaces = Vec::new();
    c.list(|c| {
        c.lit(b"{\"hash\":")?;
        let hash = if c.null() { None } else { Some(c.hash()?) };
        c.lit(b",\"payload_bytes\":")?;
        let payload_bytes = c.int_ge(1)?;
        c.lit(b",\"primitive\":")?;
        let primitive = c.enum_of(Primitive::ALL, Primitive::as_str)?;
        c.lit(b",\"format\":")?;
        let format = c.int()?;
        c.lit(b",\"vertex_count\":")?;
        let vertex_count = c.int_ge(0)?;
        c.lit(b",\"index_count\":")?;
        let index_count = c.int_ge(0)?;
        c.lit(b"}")?;
        surfaces.push(MeshSurface {
            hash,
            body_sha256: None,
            payload_bytes,
            primitive,
            format,
            vertex_count,
            index_count,
        });
        Some(())
    })?;
    c.lit(b"}")?;
    Some(MeshMeta {
        id,
        origin: Origin::Created,
        adopted_content: None,
        status,
        reason,
        version,
        f,
        u8: u8_offset,
        surfaces,
    })
}

fn shader(c: &mut Cur) -> O<Shader> {
    c.lit(b"{\"id\":")?;
    let id = c.id1()?;
    c.lit(b",\"origin\":\"created\",\"status\":")?;
    let status = match c.one_of(&["ok", "unsupported"])? {
        "ok" => EntryStatus::Ok,
        _ => EntryStatus::Unsupported,
    };
    c.lit(b",\"reason\":")?;
    let reason = if c.null() {
        None
    } else {
        Some(c.one_of(SHADER_REASONS)?)
    };
    if (status == EntryStatus::Ok) != reason.is_none() {
        return None;
    }
    c.lit(b",\"version\":")?;
    let version = c.int_ge(1)?;
    c.lit(b",\"mode\":")?;
    let mode = if c.null() {
        None
    } else {
        Some(c.enum_of(ShaderMode::ALL, ShaderMode::as_str)?)
    };
    c.lit(b",\"source\":")?;
    let source = if c.null() {
        None
    } else {
        Some(c.enum_of(ShaderSource::ALL, ShaderSource::as_str)?)
    };
    if mode.is_none() != source.is_none() {
        return None;
    }
    c.lit(b",\"hash\":")?;
    let hash = if c.null() { None } else { Some(c.hash()?) };
    c.lit(b",\"payload_bytes\":")?;
    let payload_bytes = c.int_ge(0)?;
    c.lit(b",\"builtin\":")?;
    let builtin = if c.null() {
        None
    } else {
        c.lit(b"{\"kind\":\"canvas_item_material\",\"blend_mode\":")?;
        let blend_mode = c.enum_of(BlendMode::ALL, BlendMode::as_str)?;
        c.lit(b",\"light_mode\":")?;
        let light_mode = c.enum_of(LightMode::ALL, LightMode::as_str)?;
        c.lit(b",\"particles_animation\":")?;
        let particles_animation = c.boolean()?;
        c.lit(b"}")?;
        Some(Builtin {
            blend_mode,
            light_mode,
            particles_animation,
        })
    };
    c.lit(b",\"uses\":")?;
    let mut uses: Vec<ShaderUse> = Vec::new();
    c.list(|c| {
        uses.push(c.enum_of(ShaderUse::ALL, ShaderUse::as_str)?);
        Some(())
    })?;
    if uses.windows(2).any(|w| w[0].as_str() > w[1].as_str()) {
        return None;
    }
    c.lit(b",\"default_textures\":")?;
    let mut default_textures: Vec<DefaultTexture> = Vec::new();
    c.list(|c| {
        c.lit(b"{\"name\":")?;
        let name = c.owned()?;
        c.lit(b",\"index\":")?;
        let index = c.int_ge(0)?;
        c.lit(b",\"tex\":")?;
        let tex = c.id1()?;
        c.lit(b"}")?;
        if let Some(l) = default_textures.last() {
            let o = js_cmp(l.name.as_bytes(), name.as_bytes());
            if !(o == Ordering::Less || (o == Ordering::Equal && l.index < index)) {
                return None;
            }
        }
        default_textures.push(DefaultTexture { name, index, tex });
        Some(())
    })?;
    c.lit(b"}")?;
    Some(Shader {
        id,
        origin: Origin::Created,
        status,
        reason,
        version,
        mode,
        source,
        hash,
        payload_bytes,
        builtin,
        // /12's `particle_process_material` builtin is the general path's (the literal above).
        process: None,
        uses,
        default_textures,
    })
}

fn material(
    c: &mut Cur,
    params: &mut Vec<ParamMeta>,
    spare: &mut [Box<str>],
) -> O<MaterialMeta> {
    c.lit(b"{\"id\":")?;
    let id = c.id1()?;
    c.lit(b",\"origin\":\"created\",\"status\":")?;
    let status = match c.one_of(&["ok", "unsupported"])? {
        "ok" => EntryStatus::Ok,
        _ => EntryStatus::Unsupported,
    };
    c.lit(b",\"reason\":")?;
    let reason = if c.null() {
        None
    } else {
        Some(c.one_of(MATERIAL_REASONS)?)
    };
    if (status == EntryStatus::Ok) != reason.is_none() {
        return None;
    }
    c.lit(b",\"version\":")?;
    let version = c.int_ge(1)?;
    c.lit(b",\"shader\":")?;
    let shader = c.opt_id1()?;
    c.lit(b",\"params\":")?;
    let start = params.len();
    c.list(|c| param(c, params, spare, start))?;
    c.lit(b"}")?;
    Some(MaterialMeta {
        id,
        origin: Origin::Created,
        status,
        reason,
        version,
        shader,
        params: Rng {
            start: start as u32,
            end: params.len() as u32,
        },
    })
}

/// The fast path for a whole transaction meta: `Some(())` with `tx` filled exactly as
/// `check_transaction` fills it, or `None` (then `tx` is garbage and the caller runs the general
/// path, which clears it).
/// /11: one `multimeshes[]` entry (`check_multimesh`'s schema).
fn multimesh(c: &mut Cur) -> O<MultimeshMeta> {
    c.lit(b"{\"id\":")?;
    let id = c.id1()?;
    c.lit(b",\"origin\":")?;
    let origin = Origin::parse(c.one_of(MULTIMESH_ORIGINS)?)?;
    c.lit(b",\"status\":")?;
    let status = c.enum_of(EntryStatus::ALL, EntryStatus::as_str)?;
    c.lit(b",\"reason\":")?;
    let reason = if c.null() {
        None
    } else {
        Some(c.one_of(MULTIMESH_REASONS)?)
    };
    c.lit(b",\"version\":")?;
    let version = c.int_ge(1)?;
    c.lit(b",\"mesh\":")?;
    let mesh = c.opt_id1()?;
    c.lit(b",\"format\":")?;
    let format = c.enum_of(MultimeshFormat::ALL, MultimeshFormat::as_str)?;
    c.lit(b",\"colors\":")?;
    let colors = c.boolean()?;
    c.lit(b",\"custom\":")?;
    let custom = c.boolean()?;
    c.lit(b",\"instances\":")?;
    let instances = c.int_ge(0)?;
    c.lit(b",\"visible\":")?;
    let visible = c.int_ge(-1)?;
    c.lit(b",\"aabb_f\":")?;
    let aabb_f = if c.null() { None } else { Some(c.uint()?) };
    c.lit(b",\"buffer_f\":")?;
    let buffer_f = if c.null() { None } else { Some(c.uint()?) };
    c.lit(b"}")?;
    Some(MultimeshMeta {
        id,
        origin,
        status,
        reason,
        version,
        mesh,
        format,
        colors,
        custom,
        instances,
        visible,
        aabb_f,
        buffer_f,
    })
}

/// /12: one `particles[]` entry (`check_particles`' schema).
fn particles(c: &mut Cur) -> O<ParticlesMeta> {
    c.lit(b"{\"id\":")?;
    let id = c.id1()?;
    c.lit(b",\"origin\":\"created\",\"status\":")?;
    let status = c.enum_of(EntryStatus::ALL, EntryStatus::as_str)?;
    c.lit(b",\"reason\":")?;
    let reason = if c.null() {
        None
    } else {
        Some(c.one_of(PARTICLES_REASONS)?)
    };
    c.lit(b",\"version\":")?;
    let version = c.int_ge(1)?;
    c.lit(b",\"mode\":")?;
    let mode = c.enum_of(ParticlesMode::ALL, ParticlesMode::as_str)?;
    c.lit(b",\"emitting\":")?;
    let emitting = c.boolean()?;
    c.lit(b",\"amount\":")?;
    let amount = c.int_ge(0)?;
    c.lit(b",\"one_shot\":")?;
    let one_shot = c.boolean()?;
    c.lit(b",\"fixed_fps\":")?;
    let fixed_fps = c.int_ge(0)?;
    c.lit(b",\"interpolate\":")?;
    let interpolate = c.boolean()?;
    c.lit(b",\"fractional_delta\":")?;
    let fractional_delta = c.boolean()?;
    c.lit(b",\"local\":")?;
    let local = c.boolean()?;
    c.lit(b",\"draw_order\":")?;
    let draw_order = c.enum_of(ParticlesDrawOrder::ALL, ParticlesDrawOrder::as_str)?;
    c.lit(b",\"transform_align\":")?;
    let transform_align =
        c.enum_of(ParticlesTransformAlign::ALL, ParticlesTransformAlign::as_str)?;
    c.lit(b",\"trails\":")?;
    let trails = c.boolean()?;
    c.lit(b",\"trail_poses\":")?;
    let trail_poses = c.int_ge(0)?;
    c.lit(b",\"seed\":")?;
    let seed = u32::try_from(c.uint()?).ok()?;
    c.lit(b",\"restarts\":")?;
    let restarts = c.int_ge(0)?;
    c.lit(b",\"emits\":")?;
    let emits = c.int_ge(0)?;
    c.lit(b",\"process_requests\":")?;
    let process_requests = c.int_ge(0)?;
    c.lit(b",\"process_material\":")?;
    let process_material = c.opt_id1()?;
    c.lit(b",\"draw_passes\":")?;
    let mut draw_passes = Vec::new();
    c.list(|c| {
        draw_passes.push(c.opt_id1()?);
        Some(())
    })?;
    c.lit(b",\"subemitter\":")?;
    let subemitter = c.opt_id1()?;
    c.lit(b",\"f\":")?;
    let f = if c.null() { None } else { Some(c.uint()?) };
    c.lit(b"}")?;
    Some(ParticlesMeta {
        id,
        origin: Origin::Created,
        status,
        reason,
        version,
        mode,
        emitting,
        amount,
        one_shot,
        fixed_fps,
        interpolate,
        fractional_delta,
        local,
        draw_order,
        transform_align,
        trails,
        trail_poses,
        seed,
        restarts,
        emits,
        process_requests,
        process_material,
        draw_passes,
        subemitter,
        f,
    })
}

pub(super) fn transaction(meta: &[u8], tx: &mut TxMeta) -> O<()> {
    tx.clear();

    let c = &mut Cur { s: meta, p: 0 };
    c.lit(b"{\"type\":\"transaction\",\"seq\":")?;
    tx.seq = c.int_ge(1)?;
    c.lit(b",\"frame\":")?;
    tx.frame = c.int_ge(1)?;
    if c.s[c.p..].starts_with(b",\"t_us\":") {
        c.lit(b",\"t_us\":")?;
        tx.t_us = Some(c.int_ge(0)?.min(crate::tweens::MAX_INT + 1));
        if tx.t_us? > crate::tweens::MAX_INT {
            return None;
        }
    }
    c.lit(b",\"encoding\":")?;
    tx.encoding = Some(c.enum_of(Encoding::ALL, Encoding::as_str)?);
    c.lit(b",\"base_seq\":")?;
    tx.base_seq = if c.null() { None } else { Some(c.int_ge(1)?) };
    c.lit(b",\"status\":")?;
    tx.status = Some(c.enum_of(TxStatus::ALL, TxStatus::as_str)?);
    c.lit(b",\"failures\":")?;
    let failures = &mut tx.failures;
    c.list(|c| {
        c.lit(b"{\"reason\":")?;
        let reason = c.one_of(FAILURE_REASONS)?;
        c.lit(b",\"detail\":")?;
        let detail = c.owned()?;
        c.lit(b"}")?;
        failures.push(Failure { reason, detail });
        Some(())
    })?;
    c.lit(b",\"unsupported\":")?;
    // WB (/11): a patch's null `unsupported` ("as the base"); a full's is the general path's
    // `meta-schema`.
    let unsupported_null = c.null();
    if unsupported_null && tx.encoding != Some(Encoding::Patch) {
        return None;
    }
    tx.unsupported_null = unsupported_null;
    let unsupported = &mut tx.unsupported;
    if !unsupported_null {
        c.list(|c| {
            c.lit(b"{\"op\":")?;
            let op = c.owned()?;
            c.lit(b",\"item\":")?;
            let item = if c.null() { None } else { Some(c.int()?) };
            c.lit(b",\"reason\":")?;
            let allowed = if item.is_none() {
                SESSION_UNSUPPORTED_REASONS
            } else {
                ITEM_UNSUPPORTED_REASONS
            };
            let reason = c.one_of(allowed)?;
            c.lit(b"}")?;
            unsupported.push(UnsupportedMeta { op, item, reason });
            Some(())
        })?;
    }
    if c.lit(b",\"unknown_items\":{\"unknown_rids\":").is_some() {
        let unknown_rids = c.int_ge(0)?;
        c.lit(b",\"withheld_items\":")?;
        let withheld_items = c.int_ge(0)?;
        c.lit(b",\"withheld_commands\":")?;
        let withheld_commands = c.int_ge(0)?;
        c.lit(b",\"unknown_calls\":")?;
        let unknown_calls = c.int_ge(0)?;
        c.lit(b"}")?;
        tx.unknown_items = Some(UnknownItems {
            unknown_rids,
            withheld_items,
            withheld_commands,
            unknown_calls,
        });
    }
    c.lit(b",\"default_texture_filter\":")?;
    tx.default_texture_filter = Some(filter(c).filter(|&f| f != Filter::Default)?);
    c.lit(b",\"default_texture_repeat\":")?;
    tx.default_texture_repeat = Some(repeat(c).filter(|&r| r != Repeat::Default)?);
    c.lit(b",\"removed_canvases\":")?;
    ints(c, &mut tx.removed_canvases)?;
    c.lit(b",\"removed_items\":")?;
    ints(c, &mut tx.removed_items)?;
    c.lit(b",\"removed_textures\":")?;
    ints(c, &mut tx.removed_textures)?;
    c.lit(b",\"removed_meshes\":")?;
    ints(c, &mut tx.removed_meshes)?;
    c.lit(b",\"removed_shaders\":")?;
    ints(c, &mut tx.removed_shaders)?;
    c.lit(b",\"removed_materials\":")?;
    ints(c, &mut tx.removed_materials)?;

    c.lit(b",\"canvases\":")?;
    let (canvases, ids_buf) = (&mut tx.canvases, &mut tx.ids);
    c.list(|c| {
        c.lit(b"{\"id\":")?;
        let id = c.id()?;
        c.lit(b",\"origin\":")?;
        let origin = origin(c)?;
        c.lit(b",\"role\":")?;
        let root = if c.null() {
            false
        } else {
            c.lit(b"\"root\"")?;
            true
        };
        c.lit(b",\"attached\":")?;
        let attached = c.boolean()?;
        let layer = {
            c.lit(b",\"layer\":")?;
            let l = c.int()?;
            c.lit(b",\"sublayer\":")?;
            Some((l, c.int()?))
        };
        c.lit(b",\"items\":")?;
        let items = ids(c, ids_buf)?;
        c.lit(b"}")?;
        canvases.push(CanvasMeta {
            id,
            origin,
            root,
            attached,
            layer,
            items,
        });
        Some(())
    })?;

    c.lit(b",\"items\":")?;
    let (items, ids_buf, params, cmds) = (&mut tx.items, &mut tx.ids, &mut tx.params, &mut tx.cmds);
    let spare = &mut tx.name_spare[..];
    c.list(|c| {
        c.lit(b"{\"id\":")?;
        let id = c.id()?;
        c.lit(b",\"origin\":")?;
        let origin = origin(c)?;
        c.lit(b",\"parent\":")?;
        let parent = if c.null() {
            None
        } else {
            c.lit(b"{\"kind\":")?;
            let kind = c.enum_of(ParentKind::ALL, ParentKind::as_str)?;
            c.lit(b",\"id\":")?;
            let pid = c.id()?;
            c.lit(b"}")?;
            Some(Parent { kind, id: pid })
        };
        c.lit(b",\"children\":")?;
        let children = ids(c, ids_buf)?;
        c.lit(b",\"visible\":")?;
        let visible = c.boolean()?;
        c.lit(b",\"draw_index\":")?;
        let draw_index = c.int()?;
        c.lit(b",\"z_index\":")?;
        let z_index = c.int()?;
        c.lit(b",\"z_relative\":")?;
        let z_relative = c.boolean()?;
        c.lit(b",\"behind\":")?;
        let behind = c.boolean()?;
        c.lit(b",\"clip\":")?;
        let clip = c.boolean()?;
        c.lit(b",\"custom_rect\":")?;
        let custom_rect = c.boolean()?;
        c.lit(b",\"visibility_layer\":")?;
        let visibility_layer = u32::try_from(c.int()?).ok()?;
        c.lit(b",\"texture_filter\":")?;
        let texture_filter = filter(c)?;
        c.lit(b",\"texture_repeat\":")?;
        let texture_repeat = repeat(c)?;
        c.lit(b",\"material\":")?;
        let material = c.opt_id1()?;
        c.lit(b",\"use_parent_material\":")?;
        let use_parent_material = c.boolean()?;
        c.lit(b",\"instance_params\":")?;
        let start = params.len();
        c.list(|c| param(c, params, spare, start))?;
        let instance_params = Rng {
            start: start as u32,
            end: params.len() as u32,
        };
        let (mut canvas_group, mut copy_to_backbuffer) = (None, None);
        c.lit(b",\"canvas_group\":")?;
        if !c.null() {
            c.lit(b"{\"mode\":")?;
            let mode = c.enum_of(CanvasGroupMode::ALL, CanvasGroupMode::as_str)?;
            c.lit(b",\"fit_empty\":")?;
            let fit_empty = c.boolean()?;
            c.lit(b",\"blur_mipmaps\":")?;
            let blur_mipmaps = c.boolean()?;
            c.lit(b",\"f\":")?;
            let f = c.uint()?;
            c.lit(b"}")?;
            canvas_group = Some(CanvasGroupMeta {
                mode,
                fit_empty,
                blur_mipmaps,
                f,
            });
        }
        c.lit(b",\"copy_to_backbuffer\":")?;
        if !c.null() {
            c.lit(b"{\"f\":")?;
            copy_to_backbuffer = Some(c.uint()?);
            c.lit(b"}")?;
        }
        // UIT: /11's optional key, only ever `true` (any
        // other spelling falls back to the general path, which reports it).
        let use_identity_transform = c.lit(b",\"use_identity_transform\":true").is_some();
        let skeleton = if c.lit(b",\"skeleton\":").is_some() {
            Some(c.id1()?)
        } else {
            None
        };
        let light_mask = if c.lit(b",\"content_version\":").is_some() {
            1
        } else {
            c.lit(b",\"light_mask\":")?;
            let mask = c.id().filter(|&mask| mask != 1)?;
            c.lit(b",\"content_version\":")?;
            mask
        };
        let content_version = c.int()?;
        c.lit(b",\"commands\":")?;
        let commands = if c.null() {
            None
        } else {
            let start = cmds.len() as u32;
            c.list(|c| command(c, cmds))?;
            Some(Rng {
                start,
                end: cmds.len() as u32,
            })
        };
        c.lit(b"}")?;
        items.push(ItemMeta {
            id,
            origin,
            parent,
            children,
            visible,
            draw_index,
            z_index,
            z_relative,
            behind,
            clip,
            custom_rect,
            visibility_layer,
            texture_filter,
            texture_repeat,
            material,
            use_parent_material,
            instance_params,
            canvas_group,
            copy_to_backbuffer,
            use_identity_transform,
            skeleton,
            light_mask,
            content_version,
            commands,
        });
        Some(())
    })?;

    c.lit(b",\"textures\":")?;
    let textures = &mut tx.textures;
    c.list(|c| {
        textures.push(texture(c)?);
        Some(())
    })?;
    {
        c.lit(b",\"meshes\":")?;
        let meshes = &mut tx.meshes;
        c.list(|c| {
            meshes.push(mesh(c)?);
            Some(())
        })?;
    }
    {
        c.lit(b",\"shaders\":")?;
        let shaders = &mut tx.shaders;
        c.list(|c| {
            shaders.push(shader(c)?);
            Some(())
        })?;
        c.lit(b",\"materials\":")?;
        let (materials, params, spare) =
            (&mut tx.materials, &mut tx.params, &mut tx.name_spare[..]);
        c.list(|c| {
            materials.push(material(c, params, spare)?);
            Some(())
        })?;
    }
    // PM1: /11's optional `multimeshes` and
    // `removed_multimeshes`, each non-empty when present (an empty list is the general path's
    // `meta-schema`).
    if c.lit(b",\"multimeshes\":").is_some() {
        let mms = &mut tx.multimeshes;
        c.list(|c| {
            mms.push(multimesh(c)?);
            Some(())
        })?;
        if tx.multimeshes.is_empty() {
            return None;
        }
    }
    if c.lit(b",\"removed_multimeshes\":").is_some() {
        ints(c, &mut tx.removed_multimeshes)?;
        if tx.removed_multimeshes.is_empty() {
            return None;
        }
    }
    // /12: the optional `particles`,
    // `removed_particles` and `particle_emits`, each non-empty when present.
    if c.lit(b",\"particles\":").is_some() {
        let pts = &mut tx.particles;
        c.list(|c| {
            pts.push(particles(c)?);
            Some(())
        })?;
        if tx.particles.is_empty() {
            return None;
        }
    }
    if c.lit(b",\"removed_particles\":").is_some() {
        ints(c, &mut tx.removed_particles)?;
        if tx.removed_particles.is_empty() {
            return None;
        }
    }
    if c.lit(b",\"particle_emits\":").is_some() {
        let es = &mut tx.particle_emits;
        c.list(|c| {
            c.lit(b"{\"particles\":")?;
            let particles = c.id1()?;
            c.lit(b",\"restarts\":")?;
            let restarts = c.int_ge(0)?;
            c.lit(b",\"flags\":")?;
            let flags = c.int_ge(0).filter(|&x| x <= 31)? as u32;
            c.lit(b",\"f\":")?;
            let f = c.uint()?;
            c.lit(b"}")?;
            es.push(EmitMeta {
                particles,
                restarts,
                flags,
                f,
            });
            Some(())
        })?;
        if tx.particle_emits.is_empty() {
            return None;
        }
    }
    // `canvas2d` (render-stream.md "Canvas 2D"): optional `globals` and `removed_globals`, each
    // non-empty and sorted when present, then `root_view`.
    if c.lit(b",\"globals\":").is_some() {
        let globals = &mut tx.globals;
        c.list(|c| global(c, globals))?;
        if tx.globals.is_empty() {
            return None;
        }
    }
    if c.lit(b",\"removed_globals\":").is_some() {
        let names = &mut tx.removed_globals;
        c.list(|c| {
            let name = c.owned()?;
            if names
                .last()
                .is_some_and(|last| js_cmp(last.as_bytes(), name.as_bytes()) != Ordering::Less)
            {
                return None;
            }
            names.push(name);
            Some(())
        })?;
        if tx.removed_globals.is_empty() {
            return None;
        }
    }
    if c.lit(b",\"root_view\":{\"canvas_cull_mask\":").is_some() {
        let canvas_cull_mask = u32::try_from(c.int()?).ok()?;
        c.lit(b",\"snap_2d\":[")?;
        let transforms = c.boolean()?;
        c.lit(b",")?;
        let vertices = c.boolean()?;
        c.lit(b"],\"f\":")?;
        let f = c.uint()?;
        c.lit(b"}")?;
        tx.root_view = Some(RootViewMeta {
            canvas_cull_mask,
            snap_2d: [transforms, vertices],
            f,
            clear_color: [0.0; 4],
        });
    }
    if c.lit(b",\"skeletons\":").is_some() {
        c.list(|c| {
            c.lit(b"{\"id\":")?;
            let id = c.id1()?;
            c.lit(b",\"bones\":")?;
            let bones = c.uint()?;
            c.lit(b",\"f\":")?;
            let f = c.uint()?;
            c.lit(b"}")?;
            tx.skeletons.push(SkeletonMeta { id, bones, f });
            Some(())
        })?;
        if tx.skeletons.is_empty() {
            return None;
        }
    }
    if c.lit(b",\"removed_skeletons\":").is_some() {
        ints(c, &mut tx.removed_skeletons)?;
        if tx.removed_skeletons.is_empty() {
            return None;
        }
    }
    if c.lit(b",\"lights\":").is_some() {
        c.list(|c| {
            c.lit(b"{\"id\":")?;
            let id = c.id1()?;
            c.lit(b",\"canvas\":")?;
            let canvas = c.id1()?;
            c.lit(b",\"order\":")?;
            let order = c.uint()?;
            c.lit(b",\"blend\":")?;
            let blend = c.enum_of(LightBlend::ALL, LightBlend::as_str)?;
            c.lit(b",\"item_mask\":")?;
            let item_mask = c.id()?;
            let range = |c: &mut Cur| {
                c.lit(b"[")?;
                let min = i32::try_from(c.int()?).ok()?;
                c.lit(b",")?;
                let max = i32::try_from(c.int()?).ok()?;
                c.lit(b"]")?;
                Some([min, max])
            };
            c.lit(b",\"z\":")?;
            let z = range(c)?;
            c.lit(b",\"layers\":")?;
            let layers = range(c)?;
            c.lit(b",\"texture\":")?;
            let texture = c.id1()?;
            c.lit(b",\"f\":")?;
            let f = c.uint()?;
            c.lit(b"}")?;
            tx.lights.push(LightMeta {
                id,
                canvas,
                order,
                blend,
                item_mask,
                z,
                layers,
                texture,
                f,
            });
            Some(())
        })?;
        if tx.lights.is_empty() {
            return None;
        }
    }
    if c.lit(b",\"removed_lights\":").is_some() {
        ints(c, &mut tx.removed_lights)?;
        if tx.removed_lights.is_empty() {
            return None;
        }
    }
    // A /24 texture entry is the general parser's, and this stream's entries must be complete.
    let canvas2d =
        tx.root_view.is_some() || !tx.globals.is_empty() || !tx.removed_globals.is_empty();
    if canvas2d && !tx.textures.is_empty() {
        return None;
    }
    // `texture` and `shader` here are laxer than `check_texture` and `check_shader`. A message
    // that names a `viewport-*` reason gets the general path's checks of such entries.
    if (!tx.textures.is_empty()
        || tx.shaders.iter().any(|s| s.reason == Some("shader-adopt-include")))
        && tx.unsupported.iter().any(|u| VIEWPORT_SESSION_REASONS.contains(&u.reason))
    {
        return None;
    }
    // P3-TM: /10's optional `shader_time` (render-stream.md "Transaction record").
    if c.lit(b",\"shader_time\":{\"f\":").is_some() {
        tx.shader_time_f = Some(c.int_ge(0)? as u64);
        c.lit(b"}")?;
    }
    // /16 (render-stream.md "Non-root viewports"): optional `removed_viewports` and `viewports`,
    // each non-empty when present.
    if c.lit(b",\"removed_viewports\":").is_some() {
        ints(c, &mut tx.removed_viewports)?;
        if tx.removed_viewports.is_empty() {
            return None;
        }
    }
    if c.lit(b",\"viewports\":").is_some() {
        let viewports = &mut tx.viewports;
        c.list(|c| {
            viewports.push(viewport(c)?);
            Some(())
        })?;
        if tx.viewports.is_empty() {
            return None;
        }
    }
    // W13a: /13's `predict_check` (16 lowercase hex digits).
    {
        c.lit(b",\"predict_check\":\"")?;
        let end = c.p + 16;
        let hex = c.s.get(c.p..end)?;
        if !hex.iter().all(|h| matches!(h, b'0'..=b'9' | b'a'..=b'f')) {
            return None;
        }
        tx.predict_check = Some(u64::from_str_radix(std::str::from_utf8(hex).ok()?, 16).ok()?);
        c.p = end;
        c.lit(b"\"")?;
    }
    c.lit(b",\"blocks\":[")?;
    let n = PT_F32_BLOCK;
    for i in 0..n {
        if i > 0 {
            c.lit(b",")?;
        }
        c.lit(b"{\"name\":\"")?;
        c.lit(TRANSACTION_BLOCK_NAMES[i].as_bytes())?;
        c.lit(b"\",\"type\":\"")?;
        let ty = TRANSACTION_BLOCK_TYPES[i];
        c.lit(ty.as_str().as_bytes())?;
        c.lit(b"\",\"count\":")?;
        let count = c.uint()?;
        c.lit(b"}")?;
        tx.blocks.push(BlockDesc { ty, count });
    }
    // /12: the optional tenth block `pt_f32` (type f32).
    if c.lit(b",{\"name\":\"pt_f32\",\"type\":\"f32\",\"count\":")
        .is_some()
    {
        let count = c.uint()?;
        c.lit(b"}")?;
        tx.blocks.push(BlockDesc {
            ty: BlockType::F32,
            count,
        });
        tx.has_pt_f32 = true;
    }
    // /16: the optional `viewport_f32`, after `pt_f32` when present.
    if c.lit(b",{\"name\":\"viewport_f32\",\"type\":\"f32\",\"count\":")
        .is_some()
    {
        let count = c.uint()?;
        c.lit(b"}")?;
        tx.blocks.push(BlockDesc {
            ty: BlockType::F32,
            count,
        });
        tx.has_viewport_f32 = true;
    }
    if c.lit(b",{\"name\":\"skeleton_f32\",\"type\":\"f32\",\"count\":").is_some() {
        let count = c.uint()?;
        c.lit(b"}")?;
        tx.skeleton_f32 = Some(tx.blocks.len());
        tx.blocks.push(BlockDesc { ty: BlockType::F32, count });
    }
    if c.lit(b",{\"name\":\"light_f32\",\"type\":\"f32\",\"count\":").is_some() {
        let count = c.uint()?;
        c.lit(b"}")?;
        tx.light_f32 = Some(tx.blocks.len());
        tx.blocks.push(BlockDesc { ty: BlockType::F32, count });
    }
    // rigid3d is always last.
    if c.lit(b",{\"name\":\"rigid3d\",\"type\":\"u8\",\"count\":")
        .is_some()
    {
        let count = c.uint()?;
        if !tx.valid_rigid3d_count(count) {
            return None;
        }
        c.lit(b"}")?;
        tx.blocks.push(BlockDesc { ty: BlockType::U8, count });
        tx.has_rigid3d = true;
    }
    c.lit(b"]}")?;
    (c.p == meta.len()).then_some(())
}

#[cfg(test)]
mod tests {
    use super::super::{decode_record_with, DecodeBufs, Decoded, TxMeta};
    use crate::wire;
    use std::path::PathBuf;

    /// One record on both paths: the same transaction or the same code. True for a transaction
    /// that decodes.
    fn same(rec: &[u8], offset: usize, version: u8) -> bool {
        let (mut b1, mut b2) = (DecodeBufs::default(), DecodeBufs::default());
        let (mut t1, mut t2) = (TxMeta::default(), TxMeta::default());
        let fast = decode_record_with(rec, offset, version, &mut b1, &mut t1, true);
        let slow = decode_record_with(rec, offset, version, &mut b2, &mut t2, false);
        assert_eq!(fast.is_ok(), slow.is_ok());
        if let (Err(a), Err(b)) = (&fast, &slow) {
            assert_eq!(a.code, b.code);
        }
        let transaction = matches!((&fast, &slow), (Ok(Decoded::Transaction), Ok(_)));
        if transaction {
            // The fast parser reuses names from this scratch allocation.
            t1.name_spare.clear();
            t2.name_spare.clear();
            assert_eq!(format!("{t1:?}"), format!("{t2:?}"), "record at {offset}");
            assert_eq!(b1.blocks, b2.blocks);
            assert_eq!(b1.descs, b2.descs);
        }
        transaction
    }

    fn equivalent(data: &[u8], version: u8) -> usize {
        wire::split_records(data, version)
            .unwrap()
            .iter()
            .filter(|r| same(r.bytes(data), r.offset, version))
            .count()
    }

    #[test]
    fn integers_up_to_2_pow_53_match_the_general_path() {
        // W11c: /11's content_version digests have 16 digits; the general path reads an f64.
        for (text, want) in [
            ("123456789012345", Some(123456789012345i64)),
            ("1984125798402717", Some(1984125798402717)),
            ("9007199254740992", Some(9007199254740992)),
            ("9007199254740993", None),
            ("9999999999999999", None),
            ("10000000000000000", None),
        ] {
            let mut c = super::Cur {
                s: text.as_bytes(),
                p: 0,
            };
            assert_eq!(c.int(), want, "{text}");
        }
    }

    /// W11c: the equivalence on any recording, `W11C_REC=<file> W11C_VERSION=<v> cargo test
    /// --release fast_path_matches_on_a_recording -- --ignored --nocapture` (an STS2 /11 capture:
    /// every transaction takes the fast path).
    #[test]
    #[ignore]
    fn fast_path_matches_on_a_recording() {
        let data = std::fs::read(std::env::var("W11C_REC").unwrap()).unwrap();
        let v: u8 = std::env::var("W11C_VERSION").map_or(11, |v| v.parse().unwrap());
        let hits = equivalent(&data, v);
        eprintln!("fast-path hits: {hits}");
    }

    /// A `canvas2d` transaction is the fast path's: such a stream has `root_view` in every one.
    /// One with texture entries (the fulls here) is handed to the general path, as in any /24
    /// stream; the others are the patches that change the root view, shining and globals.
    #[test]
    fn canvas2d_transactions_take_the_fast_path() {
        let dir = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../protocol/golden-24/canvas2d");
        for (file, want) in [("canvas2d-input-echo.rs24", 3), ("canvas2d-small.rs24", 1)] {
            let data = std::fs::read(dir.join(file)).unwrap();
            let mut taken = 0;
            for r in &wire::split_records(&data, 24).unwrap()[1..] {
                let meta = wire::frame(r.bytes(&data), r.offset).unwrap().meta;
                let textures = meta.windows(13).any(|w| w == b"\"textures\":[{");
                if !meta.starts_with(b"{\"type\":\"transaction\",") || textures {
                    continue;
                }
                let mut tx = TxMeta::default();
                assert!(super::transaction(meta, &mut tx).is_some(), "{file} at {}", r.offset);
                assert!(tx.root_view.is_some());
                taken += 1;
            }
            assert_eq!(taken, want, "{file}");
        }
    }

    #[test]
    fn fast_path_matches_the_general_path() {
        let base = PathBuf::from(env!("CARGO_MANIFEST_DIR"));
        let mut hits = 0;
        let dir = base.join("../protocol/golden-24");
        let index: serde_json::Value =
            serde_json::from_slice(&std::fs::read(dir.join("index.json")).unwrap()).unwrap();
        for entry in index["valid"].as_array().unwrap() {
            let data = std::fs::read(dir.join(entry["file"].as_str().unwrap())).unwrap();
            hits += equivalent(&data, 24);
        }
        assert!(hits > 50, "{hits}");
        // The `canvas2d`, viewport and proxy invalid recordings too: the same transaction or the
        // same code.
        let (mut recordings, mut hits) = (0, 0);
        for entry in index["invalid"].as_array().unwrap() {
            let file = entry["file"].as_str().unwrap();
            if ["canvas2d/", "invalid/viewport-", "invalid/proxy-"]
                .iter()
                .any(|p| file.starts_with(p))
            {
                recordings += 1;
                hits += equivalent(&std::fs::read(dir.join(file)).unwrap(), 24);
            }
        }
        assert!(
            recordings >= 94 && hits > 100,
            "{recordings} recordings, {hits} hits"
        );
        let inputs = base.join("../../artifacts/render-stream/gate7/g7x/inputs");
        for p in [
            "pace/capture/recording-patch.rs2",
            "scene/capture/recording-patch.rs2",
            "hd/capture/recording-patch.rs2",
        ] {
            if let Ok(data) = std::fs::read(inputs.join(p)) {
                assert!(equivalent(&data, wire::version_of_magic(&data).unwrap()) > 100);
            }
        }
    }

    fn find(data: &[u8], what: &[u8]) -> Option<usize> {
        data.windows(what.len()).position(|w| w == what)
    }

    /// `data` with its one `from` at or after `at` replaced by `to`.
    fn replaced(data: &[u8], at: usize, from: &[u8], to: &[u8]) -> Vec<u8> {
        let i = at + find(&data[at..], from).expect("the text to replace");
        [&data[..i], to, &data[i + from.len()..]].concat()
    }

    /// The meta and body of each transaction of golden-24's `viewports.rs24` that has a
    /// `viewports` list and no texture entry, which would make it the general path's.
    fn viewport_messages() -> Vec<(Vec<u8>, Vec<u8>)> {
        let path =
            PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../protocol/golden-24/viewports.rs24");
        let data = std::fs::read(path).unwrap();
        wire::split_records(&data, 24).unwrap()[1..]
            .iter()
            .filter_map(|r| {
                let rec = r.bytes(&data);
                let meta = wire::frame(rec, r.offset).unwrap().meta;
                let taken = meta.starts_with(b"{\"type\":\"transaction\",")
                    && find(meta, b",\"viewports\":[").is_some()
                    && find(meta, b"\"textures\":[{").is_none();
                taken.then(|| (meta.to_vec(), rec[8 + meta.len()..].to_vec()))
            })
            .collect()
    }

    /// Whether the fast path read `meta`; either way both paths have the same result.
    fn taken(meta: &[u8], body: &[u8]) -> bool {
        let mut rec = Vec::new();
        crate::predict::make_record(&mut rec, &[meta], body);
        same(&rec, 0, 24);
        super::transaction(meta, &mut TxMeta::default()).is_some()
    }

    /// /16: a message with `viewports`, or with `removed_viewports`, is the fast path's.
    #[test]
    fn viewport_transactions_take_the_fast_path() {
        let messages = viewport_messages();
        assert_eq!(messages.len(), 4);
        // The last (seq 6) includes a session-level `viewport-3d` reason.
        for (meta, body) in &messages {
            assert!(taken(meta, body));
            let mut tx = TxMeta::default();
            super::transaction(meta, &mut tx).unwrap();
            assert!(!tx.viewports.is_empty() && tx.has_viewport_f32);
        }
        // With that reason, a texture entry without its `/24` keys and an adopted shader's reason
        // on a created one are refused.
        let (meta, body) = &messages[3];
        for (list, entry) in [
            ("textures", r#"{"id":10,"origin":"created","kind":"placeholder","status":"ok","reason":null,"version":1,"hash":null,"format":null,"width":0,"height":0,"mipmaps":false,"payload_bytes":0,"canvas":null}"#),
            ("shaders", r#"{"id":1,"origin":"created","status":"unsupported","reason":"shader-adopt-include","version":1,"mode":null,"source":null,"hash":null,"payload_bytes":0,"builtin":null,"uses":[],"default_textures":[]}"#),
        ] {
            let empty = format!(",\"{list}\":[]");
            let filled = format!(",\"{list}\":[{entry}]");
            assert!(!taken(&replaced(meta, 0, empty.as_bytes(), filled.as_bytes()), body), "{list}");
        }
        // No golden removes a viewport in a message without texture entries: make two, one that
        // also has entries and one that only removes.
        let (meta, body) = &messages[0];
        let list = b",\"removed_viewports\":[7,9],\"viewports\":[";
        let both = replaced(meta, 0, b",\"viewports\":[", list);
        let from = find(meta, b",\"viewports\":[").unwrap();
        let to = find(meta, b",\"predict_check\":").unwrap();
        let only = [&meta[..from], b",\"removed_viewports\":[7,9]", &meta[to..]].concat();
        for (meta, entries) in [(both, true), (only, false)] {
            assert!(taken(&meta, body));
            let mut tx = TxMeta::default();
            super::transaction(&meta, &mut tx).unwrap();
            assert_eq!(tx.removed_viewports, [7, 9]);
            assert_eq!(!tx.viewports.is_empty(), entries);
        }
    }

    /// Each value of a `viewports` entry made wrong in turn, the empty lists, and the
    /// `viewport_f32` descriptor: the fast path leaves them to the general path, which reports.
    #[test]
    fn wrong_viewport_values_are_the_general_paths() {
        let (meta, body) = viewport_messages().swap_remove(0);
        let entries = find(&meta, b",\"viewports\":[").unwrap();
        let wrong: &[(&str, &[&str])] = &[
            ("id", &["0", "-1", "\"1\"", "1.5"]),
            ("origin", &["\"made\"", "1"]),
            ("parent", &["-1", "\"0\"", "false"]),
            ("active", &["1", "null"]),
            ("active_seq", &["-1", "true"]),
            ("size", &["[1]", "[-1,1]", "[1,-1]", "[1,1,1]", "null"]),
            ("transparent", &["0"]),
            ("update", &["\"sometimes\"", "0"]),
            ("once_seq", &["-1"]),
            ("clear", &["\"sometimes\"", "0"]),
            ("clear_seq", &["-1"]),
            ("disable_2d", &["0"]),
            ("renders_3d", &["0"]),
            ("hdr_2d", &["0"]),
            ("msaa_2d", &["4", "-1"]),
            ("canvas_cull_mask", &["-1", "4294967296"]),
            ("default_texture_filter", &["\"default\"", "\"soft\""]),
            ("default_texture_repeat", &["\"default\"", "\"twice\""]),
            (
                "snap_2d",
                &["[true]", "[0,false]", "[false,0]", "[false,false,false]"],
            ),
            (
                "canvases",
                &[
                    "{}",
                    "[[2,0]]",
                    "[[-1,0,0]]",
                    "[[2,0,0,0]]",
                    "[[2,\"0\",0]]",
                    "[[2,0,null]]",
                ],
            ),
            ("f", &["-1", "1.5"]),
        ];
        let keys: Vec<&str> = wrong.iter().map(|w| w.0).collect();
        assert_eq!(keys, super::super::keys::VIEWPORT_ENTRY_KEYS);
        for &(key, values) in wrong {
            // The first entry's value: up to the next `,` or `}` outside any brackets.
            let name = format!("\"{key}\":");
            let from = entries + find(&meta[entries..], name.as_bytes()).unwrap() + name.len();
            let mut depth = 0;
            let len = meta[from..]
                .iter()
                .position(|&c| {
                    let end = depth == 0 && (c == b',' || c == b'}');
                    depth += i32::from(c == b'[') - i32::from(c == b']');
                    end
                })
                .unwrap();
            for value in values {
                let bad = [&meta[..from], value.as_bytes(), &meta[from + len..]].concat();
                assert!(!taken(&bad, &body), "{key} = {value}");
                let mut rec = Vec::new();
                crate::predict::make_record(&mut rec, &[&bad], &body);
                let (mut bufs, mut tx) = (DecodeBufs::default(), TxMeta::default());
                decode_record_with(&rec, 0, 24, &mut bufs, &mut tx, false).unwrap();
                assert!(tx.viewports[0].bad.is_some(), "{key} = {value}");
            }
        }
        let from = find(&meta, b",\"predict_check\":").unwrap();
        for lists in [
            &b",\"viewports\":[]"[..],
            b",\"removed_viewports\":[]",
            b",\"removed_viewports\":[\"7\"]",
        ] {
            let bad = [&meta[..entries], lists, &meta[from..]].concat();
            assert!(!taken(&bad, &body), "{}", String::from_utf8_lossy(lists));
        }
        let at = find(&meta, b"{\"name\":\"viewport_f32\"").unwrap();
        for (from, to) in [
            ("\"viewport_f32\"", "\"viewport_f64\""),
            ("\"type\":\"f32\"", "\"type\":\"u8\""),
            ("\"count\":", "\"count\":-"),
            ("\"count\":", "\"size\":"),
        ] {
            let bad = replaced(&meta, at, from.as_bytes(), to.as_bytes());
            assert!(!taken(&bad, &body), "{from} -> {to}");
            let mut rec = Vec::new();
            crate::predict::make_record(&mut rec, &[&bad], &body);
            let (mut bufs, mut tx) = (DecodeBufs::default(), TxMeta::default());
            assert!(
                decode_record_with(&rec, 0, 24, &mut bufs, &mut tx, false).is_err(),
                "{to}"
            );
        }
    }
}
