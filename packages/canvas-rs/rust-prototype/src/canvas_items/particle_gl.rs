//! Process and copy passes share the canvas context. Leave no indexed feedback
//! binding behind, even between two steps on the same pair of buffers.
use super::*;
use gsw_canvas_draw_list::ParticleRange;
use serde::Deserialize;
use std::collections::BTreeMap;

const EMPTY: &str = "#version 300 es\nvoid main() {}";
const COPY: u32 = 0;
// Canvas uses 0..16. WebGL2 guarantees at least 32 combined units.
const FIRST_UNIT: u32 = 16;

struct Link {
    program: glow::Program,
    shaders: [glow::Shader; 2],
    fence: Option<glow::Fence>,
    epoch: u64,
}
struct Program {
    handle: glow::Program,
    uniforms: HashMap<String, (glow::UniformLocation, u32, i32)>,
    stride: i32,
}
enum Status {
    Pending(Link),
    Ready(Program),
    Failed(String),
}
#[derive(Default)]
pub(super) struct Particles {
    programs: BTreeMap<u32, (usize, Status)>,
    states: HashMap<u32, State>,
    precise: HashMap<String, glow::Texture>,
    // (emitter, material binding, texture ID). Until an image is detached its
    // handle belongs to the ordinary canvas texture table.
    pins: HashMap<(u32, u32, u32), Pin>,
    queue: Vec<Batch>,
}

struct Pin {
    uploads: usize,
    detached: Option<glow::Texture>,
}

#[derive(Deserialize)]
struct Definition {
    glsl: String,
    outputs: Vec<String>,
    copy: String,
    copy_outputs: Vec<String>,
}

#[derive(Deserialize)]
struct Sample {
    id: u32,
    bits: u32,
    hash: Option<String>,
}
type Values = HashMap<String, Vec<f64>>;
#[derive(Deserialize, Default)]
struct CopyParams {
    inverse: [f32; 16],
    remainder: f32,
    split: u32,
    align: u32,
}
#[derive(Deserialize)]
struct Batch {
    id: u32,
    #[serde(default)]
    binding: u32,
    program: u32,
    amount: u32,
    steps: Vec<Values>,
    uniforms: Values,
    samplers: HashMap<String, Sample>,
    copy: CopyParams,
}
struct State {
    buffers: [glow::Buffer; 2],
    arrays: [glow::VertexArray; 2],
    amount: u32,
    program: u32,
    copy: CopyParams,
}

impl CanvasItemsExecutor {
    pub fn particle_links_pending(&self) -> bool {
        self.particles.pending()
    }

    /// Program ids are local to the particle client. Zero is the shared copy pass.
    pub fn begin_particle_program(&mut self, id: u32, json: &str) -> Result<(), String> {
        if self.context_state() == ContextState::Lost {
            return Err("context lost".into());
        }
        self.finish_prepare()?;
        let def: Definition = serde_json::from_str(json).map_err(|e| e.to_string())?;
        if id == COPY
            || self.particles.programs.contains_key(&id)
            || !(5..=11).contains(&def.outputs.len())
            || def.copy_outputs.len() != 4
        {
            return Err("invalid particle program".into());
        }
        let gl = &self.gl.raw;
        for (key, src, outputs) in [
            (COPY, def.copy, def.copy_outputs),
            (id, def.glsl, def.outputs),
        ] {
            if self.particles.programs.contains_key(&key) {
                continue;
            }
            let names: Vec<_> = outputs.iter().map(String::as_str).collect();
            let (program, shaders) = start_link_with_feedback(gl, &src, EMPTY, &names)?;
            let fence = unsafe { gl.fence_sync(glow::SYNC_GPU_COMMANDS_COMPLETE, 0).ok() };
            self.particles.programs.insert(
                key,
                (
                    names.len(),
                    Status::Pending(Link {
                        program,
                        shaders,
                        fence,
                        epoch: self.poll_epoch,
                    }),
                ),
            );
        }
        unsafe { gl.flush() };
        Ok(())
    }

    /// Empty until both passes link, "ready" on success, otherwise the driver log.
    pub fn particle_status(&self, id: u32) -> String {
        for key in [COPY, id] {
            match self.particles.programs.get(&key) {
                Some((_, Status::Failed(log))) => return log.clone(),
                Some((_, Status::Ready(_))) => (),
                _ => return String::new(),
            }
        }
        "ready".into()
    }

    pub fn free_particle_program(&mut self, id: u32) {
        if self.context_state() == ContextState::Lost {
            return;
        }
        self.particles.remove(&self.gl.raw, id);
        if self.particles.programs.len() == 1 {
            self.particles.remove(&self.gl.raw, COPY);
        }
        self.cache.program = None;
    }

    pub fn free_particle_state(&mut self, id: u32) {
        self.particles.queue.retain(|q| q.id != id);
        self.release_particle_pins(id, None);
        if let Some(state) = self.particles.states.remove(&id) {
            if !self.loss.lost() {
                state.delete(&self.gl.raw);
            }
            self.cache.vertex_array = None;
            self.cache.array_buffer = None;
        }
    }

    pub fn particle_queue_pending(&self) -> bool {
        !self.particles.queue.is_empty()
    }

    /// A setter is received before this transaction appends its uploads. The old
    /// material needs the last image from the preceding applies, including any
    /// that have not drawn yet.
    pub fn retain_particle_texture(
        &mut self,
        emitter: u32,
        binding: u32,
        id: u32,
        list: &DrawList,
    ) {
        let uploads = list
            .texture_ops
            .iter()
            .filter(|op| {
                op.id() == id
                    && matches!(
                        op,
                        TextureOp::Upload { .. }
                            | TextureOp::UploadHalf { .. }
                            | TextureOp::UploadCompressed { .. }
                    )
            })
            .count();
        self.particles
            .pins
            .entry((emitter, binding, id))
            .or_insert(Pin {
                uploads,
                detached: None,
            });
    }

    pub fn release_particle_texture(&mut self, emitter: u32, binding: u32) {
        self.release_particle_pins(emitter, Some(binding));
    }

    fn release_particle_pins(&mut self, emitter: u32, binding: Option<u32>) {
        let pins = &mut self.particles.pins;
        let mut removed = std::collections::HashSet::new();
        pins.retain(|&(owner, key, _), pin| {
            if owner != emitter || binding.is_some_and(|b| b != key) {
                return true;
            }
            removed.extend(pin.detached);
            false
        });
        if removed.is_empty() || self.loss.lost() {
            return;
        }
        for tex in removed {
            if !pins.values().any(|pin| pin.detached == Some(tex)) {
                unsafe {
                    self.gl.c().delete_texture(tex);
                }
            }
        }
    }

    #[cfg(feature = "canvas-items-test")]
    pub fn particle_pins(&self) -> usize {
        self.particles.pins.len()
    }

    pub fn particle_float_linear(&self) -> bool {
        self.gl.raw.supported_extensions().contains("OES_texture_float_linear")
    }

    /// Pixels have already been expanded from their source channel count, without
    /// passing through the canvas's normalized eight-bit conversion.
    pub fn particle_texture(
        &mut self,
        hash: &str,
        w: u32,
        h: u32,
        pixels: &[f32],
        linear: bool,
    ) -> Result<(), String> {
        if self.context_state() == ContextState::Lost
            || w == 0
            || h == 0
            || w > self.max_side
            || h > self.max_side
            || pixels.len() != w as usize * h as usize * 4
        {
            return Err("invalid particle texture".into());
        }
        let gl = &self.gl;
        let half = linear && !self.particle_float_linear();
        unsafe {
            let tex = gl.c().create_texture()?;
            set_active_unit(gl, &mut self.cache, FIRST_UNIT);
            gl.c().bind_texture(glow::TEXTURE_2D, Some(tex));
            gl.c().tex_image_2d(
                glow::TEXTURE_2D,
                0,
                if half { glow::RGBA16F } else { glow::RGBA32F } as i32,
                w as i32,
                h as i32,
                0,
                glow::RGBA,
                glow::FLOAT,
                glow::PixelUnpackData::Slice(Some(bytemuck::cast_slice(pixels))),
            );
            // Canvas uploads may hit the cached texture and skip selecting unit zero.
            set_active_unit(gl, &mut self.cache, UNIT_DRAW);
            if let Some(old) = self.particles.precise.insert(hash.to_owned(), tex) {
                gl.c().delete_texture(old);
            }
        }
        Ok(())
    }
    pub fn free_particle_texture(&mut self, hash: &str) {
        if let Some(tex) = self.particles.precise.remove(hash)
            && !self.loss.lost()
        {
            unsafe { self.gl.c().delete_texture(tex) }
        }
    }

    /// Enqueue after clock advancement. Texture and instance uploads precede execution.
    pub fn queue_particles(&mut self, json: &str) -> Result<(), String> {
        let batch: Batch = serde_json::from_str(json).map_err(|e| e.to_string())?;
        let Some((_, Status::Ready(p))) = self.particles.programs.get(&batch.program) else {
            return Err("particle program unavailable".into());
        };
        if batch.amount == 0
            || batch.amount > i32::MAX as u32 / p.stride as u32
            || batch.copy.split >= batch.amount
        {
            return Err("invalid particle count".into());
        }
        if !self.particles.states.contains_key(&batch.id) {
            let state = State::new(&self.gl, &mut self.cache, &batch, p.stride)?;
            self.particles.states.insert(batch.id, state);
        }
        let s = &self.particles.states[&batch.id];
        if s.amount != batch.amount || s.program != batch.program {
            return Err("particle state changed without reset".into());
        }
        self.particles.queue.push(batch);
        Ok(())
    }
}

impl Particles {
    /// Detach on replacement only. All samplers of a revision share its handle.
    pub(super) fn detach(&mut self, id: u32, texture: Option<glow::Texture>, upload: bool) -> bool {
        let mut detach = false;
        for (&(_, _, tex), pin) in &mut self.pins {
            if tex != id || pin.detached.is_some() {
                continue;
            }
            if pin.uploads != 0 {
                if upload {
                    pin.uploads -= 1;
                }
            } else if let Some(texture) = texture {
                pin.detached = Some(texture);
                detach = true;
            }
        }
        detach
    }

    pub(super) fn has_pins(&self) -> bool {
        !self.pins.is_empty()
    }

    pub(super) fn pending(&self) -> bool {
        self.programs
            .values()
            .any(|(_, s)| matches!(s, Status::Pending(_)))
    }
    pub(super) fn active(&self) -> bool {
        !self.states.is_empty()
    }
    pub(super) fn poll(
        &mut self,
        gl: &glow::Context,
        parallel: bool,
        epoch: u64,
        started: f64,
        mut settled: bool,
        context: &web_sys::WebGl2RenderingContext,
    ) {
        for (n, s) in self.programs.values_mut() {
            let Status::Pending(l) = s else { continue };
            if settled
                && performance_now() - started >= super::super::program_poll::SETTLE_BUDGET_MS
            {
                break;
            }
            if !link_ready(
                parallel.then(|| unsafe { gl.get_program_completion_status(l.program) }),
                || {
                    l.fence
                        .map(|f| unsafe { gl.get_sync_status(f) == glow::SIGNALED })
                },
                l.epoch < epoch && !settled,
            ) {
                continue;
            }
            let result = finish_link(gl, l.program, l.shaders);
            if context.is_context_lost() {
                break;
            }
            if let Some(f) = l.fence {
                unsafe { gl.delete_sync(f) }
            }
            *s = match result {
                Ok(handle) => Status::Ready(Program::new(gl, handle, *n as i32 * 16)),
                Err(log) => Status::Failed(log),
            };
            settled = true;
        }
    }
    fn remove(&mut self, gl: &glow::Context, id: u32) {
        unsafe {
            match self.programs.remove(&id) {
                Some((_, Status::Pending(l))) => {
                    if let Some(f) = l.fence {
                        gl.delete_sync(f);
                    }
                    for shader in l.shaders {
                        gl.delete_shader(shader);
                    }
                    gl.delete_program(l.program);
                }
                Some((_, Status::Ready(p))) => gl.delete_program(p.handle),
                _ => (),
            }
        }
    }
    pub(super) fn delete(&mut self, gl: &glow::Context) {
        let detached: std::collections::HashSet<_> =
            self.pins.drain().filter_map(|(_, p)| p.detached).collect();
        for texture in detached {
            unsafe {
                gl.delete_texture(texture);
            }
        }
        while let Some(&key) = self.programs.keys().next() {
            self.remove(gl, key);
        }
        for (_, s) in self.states.drain() {
            s.delete(gl);
        }
        for (_, t) in self.precise.drain() {
            unsafe {
                gl.delete_texture(t);
            }
        }
    }

    pub(super) fn run(
        &mut self,
        gl: &Gl,
        cache: &mut Cache,
        o: &mut Objects,
        textures: &HashMap<u32, glow::Texture>,
        list: &DrawList,
        all: bool,
    ) {
        let copies = &mut o.list.particle_copies;
        if all {
            copies.clear();
        }
        copies.retain(|first, range| list.particle_ranges.get(first) == Some(range));
        if self.queue.is_empty() && copies.len() == list.particle_ranges.len() {
            return;
        }
        let Some((_, Status::Ready(copy))) = self.programs.get(&COPY) else {
            return;
        };
        unsafe {
            // A previous draw or upload can leave the destination bound.
            gl.c().bind_buffer(glow::ARRAY_BUFFER, None);
            cache.array_buffer = None;
            gl.c().enable(glow::RASTERIZER_DISCARD);
        }
        for batch in self.queue.drain(..) {
            let Some((_, Status::Ready(p))) = self.programs.get(&batch.program) else {
                continue;
            };
            let s = self.states.get_mut(&batch.id).unwrap();
            s.copy = batch.copy;
            if batch.steps.is_empty() {
                continue;
            }
            gl.use_program(Some(p.handle));
            cache.program = Some(p.handle);
            p.values(gl, &batch.uniforms);
            for (i, (name, sample)) in batch.samplers.iter().enumerate() {
                let Some((loc, _, _)) = p.uniforms.get(name) else {
                    continue;
                };
                let unit = FIRST_UNIT + i as u32;
                let tex = sample
                    .hash
                    .as_ref()
                    .and_then(|h| self.precise.get(h))
                    .or_else(|| {
                        self.pins
                            .get(&(batch.id, batch.binding, sample.id))?
                            .detached
                            .as_ref()
                    })
                    .or_else(|| textures.get(&sample.id))
                    .copied()
                    .or_else(|| {
                        DEFAULT_TEXTURE_IDS
                            .iter()
                            .position(|&id| id == sample.id)
                            .map(|i| o.defaults[i])
                    })
                    .unwrap_or(o.white);
                set_active_unit(gl, cache, unit);
                unsafe {
                    gl.c().bind_texture(glow::TEXTURE_2D, Some(tex));
                    gl.c()
                        .bind_sampler(unit, Some(o.samplers[plain_index(sample.bits)]));
                    gl.c().uniform_1_i32(Some(loc), unit as i32);
                }
            }
            if !batch.samplers.is_empty() {
                set_active_unit(gl, cache, UNIT_DRAW);
            }
            for step in batch.steps {
                p.values(gl, &step);
                bind_vertex_array(gl, cache, s.arrays[0]);
                feedback(gl, s.buffers[1], 0, s.amount as i32 * p.stride, 0, s.amount);
                s.buffers.swap(0, 1);
                s.arrays.swap(0, 1);
            }
        }
        if copies.len() != list.particle_ranges.len() {
            gl.use_program(Some(copy.handle));
            cache.program = Some(copy.handle);
            for (&first, r) in &list.particle_ranges {
                if copies.contains_key(&first) {
                    continue;
                }
                let Some(s) = self.states.get(&r.emitter) else {
                    continue;
                };
                if s.amount != r.count || first as usize + r.count as usize > list.instances.len() {
                    continue;
                }
                copy.copy(gl, &s.copy, r);
                bind_vertex_array(gl, cache, s.arrays[0]);
                let split = s.copy.split;
                let tail = s.amount - split;
                for (src, dst, count) in [(split, first, tail), (0, first + tail, split)] {
                    if count != 0 {
                        feedback(
                            gl,
                            o.list.instance_buffer,
                            (dst as usize * INSTANCE_BYTES) as i32,
                            (count as usize * INSTANCE_BYTES) as i32,
                            src,
                            count,
                        );
                    }
                }
                copies.insert(first, *r);
            }
        }
        unsafe {
            gl.c().disable(glow::RASTERIZER_DISCARD);
        }
    }
}

fn feedback(gl: &Gl, buffer: glow::Buffer, offset: i32, size: i32, first: u32, count: u32) {
    unsafe {
        gl.c().bind_buffer_range(
            glow::TRANSFORM_FEEDBACK_BUFFER,
            0,
            Some(buffer),
            offset,
            size,
        );
        gl.c().begin_transform_feedback(glow::POINTS);
        gl.c().draw_arrays(glow::POINTS, first as i32, count as i32);
        gl.c().end_transform_feedback();
        gl.c()
            .bind_buffer_base(glow::TRANSFORM_FEEDBACK_BUFFER, 0, None);
    }
}
impl State {
    fn new(gl: &Gl, cache: &mut Cache, b: &Batch, stride: i32) -> Result<Self, String> {
        unsafe {
            let buffers = [gl.c().create_buffer()?, gl.c().create_buffer()?];
            let arrays = [gl.c().create_vertex_array()?, gl.c().create_vertex_array()?];
            for i in 0..2 {
                bind_vertex_array(gl, cache, arrays[i]);
                bind_array_buffer(gl, cache, buffers[i]);
                gl.c().buffer_data_size(
                    glow::ARRAY_BUFFER,
                    b.amount as i32 * stride,
                    glow::DYNAMIC_COPY,
                );
                for k in 0..stride / 16 {
                    gl.c().enable_vertex_attrib_array(k as u32);
                    gl.c().vertex_attrib_pointer_f32(
                        k as u32,
                        4,
                        glow::FLOAT,
                        false,
                        stride,
                        k * 16,
                    );
                }
            }
            gl.c().bind_buffer(glow::ARRAY_BUFFER, None);
            cache.array_buffer = None;
            Ok(Self {
                buffers,
                arrays,
                amount: b.amount,
                program: b.program,
                copy: Default::default(),
            })
        }
    }
    fn delete(self, gl: &glow::Context) {
        unsafe {
            for a in self.arrays {
                gl.delete_vertex_array(a);
            }
            for b in self.buffers {
                gl.delete_buffer(b);
            }
        }
    }
}

impl Program {
    fn new(gl: &glow::Context, handle: glow::Program, stride: i32) -> Self {
        let mut uniforms = HashMap::new();
        unsafe {
            for i in 0..gl.get_active_uniforms(handle) {
                let Some(a) = gl.get_active_uniform(handle, i) else {
                    continue;
                };
                let name = a.name.trim_end_matches("[0]");
                if let Some(loc) = gl.get_uniform_location(handle, name) {
                    uniforms.insert(name.to_owned(), (loc, a.utype, a.size));
                }
            }
        }
        Self {
            handle,
            uniforms,
            stride,
        }
    }
    fn values(&self, gl: &Gl, values: &Values) {
        for (name, v) in values {
            let Some((loc, ty, size)) = self.uniforms.get(name) else {
                continue;
            };
            let value = match *ty {
                glow::FLOAT
                | glow::FLOAT_VEC2
                | glow::FLOAT_VEC3
                | glow::FLOAT_VEC4
                | glow::FLOAT_MAT2
                | glow::FLOAT_MAT3
                | glow::FLOAT_MAT4 => UniformValue::Float(v.iter().map(|&x| x as f32).collect()),
                _ => UniformValue::Int(v.iter().map(|&x| x as i64 as i32).collect()),
            };
            set_uniform(gl, loc, *ty, *size, &value);
        }
    }
    fn copy(&self, gl: &Gl, c: &CopyParams, r: &ParticleRange) {
        let loc = |name: &str| self.uniforms.get(name).map(|v| &v.0);
        unsafe {
            gl.c()
                .uniform_matrix_4_f32_slice(loc("inv_emission_transform"), false, &c.inverse);
            gl.c().uniform_1_f32(loc("frame_remainder"), c.remainder);
            gl.c().uniform_1_u32(loc("align_mode"), c.align);
            gl.c().uniform_1_i32(loc("round_to_half"), r.half as i32);
            gl.c()
                .uniform_1_i32(loc("use_draw_transform"), r.transform.is_some() as i32);
            if let Some([a, b, c, d, x, y]) = r.transform {
                gl.c().uniform_matrix_4_f32_slice(
                    loc("draw_transform"),
                    false,
                    &[a, b, 0., 0., c, d, 0., 0., 0., 0., 1., 0., x, y, 0., 1.],
                );
            }
        }
    }
}

/// Dirty ranges may coalesce across a GPU-written slot, including full uploads.
pub(super) fn cpu_ranges(list: &DrawList, ranges: Vec<(u32, u32)>) -> Vec<(u32, u32)> {
    if list.particle_ranges.is_empty() {
        return ranges;
    }
    let mut out = Vec::new();
    for (mut start, end) in ranges {
        for (&first, r) in list.particle_ranges.range(..end) {
            if first > start {
                out.push((start, first));
            }
            start = start.max(first + r.count);
        }
        if start < end {
            out.push((start, end));
        }
    }
    out
}

#[cfg(feature = "canvas-items-test")]
impl CanvasItemsExecutor {
    pub(crate) fn read_particle_instances(&mut self, first: u32, count: u32) -> Vec<f32> {
        let mut data = vec![0.; count as usize * 16];
        let buffer = self.objects.as_ref().unwrap().list.instance_buffer;
        bind_array_buffer(&self.gl, &mut self.cache, buffer);
        unsafe {
            self.gl.c().get_buffer_sub_data(
                glow::ARRAY_BUFFER,
                (first as usize * INSTANCE_BYTES) as i32,
                bytemuck::cast_slice_mut(&mut data),
            );
        }
        data
    }
}
