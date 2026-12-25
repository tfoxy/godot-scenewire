//! `world3d`, the WebGL2 half of the world pass: its meshes, textures, program and its own colour
//! and depth buffers, and the copy of that picture into the root target. The input, its checks and
//! its matrices are in `world3d.rs`.
//!
//! Every state the 2D executor caches is changed through its [`Cache`]. The pass also uses culling,
//! the front face and the depth range, which the executor never sets, and puts them back to GL's
//! defaults.

use super::{
    Cache, CanvasItemsExecutor, ContextState, ExecError, ExecStats, Gl, SurfacePass, UNIT_DRAW,
    bind_array_buffer, bind_draw_framebuffer, bind_draw_texture_with, bind_read, bind_vertex_array,
    compile, set_color_mask, set_depth_mask, set_depth_test, set_scissor_enabled,
};
use crate::canvas_items::world3d::{World, check_mesh, check_texture, clip_depth, clip_from_local};
use glow::HasContext;
use gsw_canvas_draw_list::{DrawList, Target};
use std::collections::HashMap;

/// Position and UV.
const VERTEX_BYTES: i32 = 5 * 4;
/// The window depth of the far plane. The test is `GREATER` against a clear depth of 0, so a
/// surface at `far` needs a depth above 0; this one is also far above what rounding can lose.
const FAR_DEPTH: f32 = 1.0 / 65_536.0;

const VERT: &str = r#"#version 300 es
layout(location = 0) in vec3 a_position;
layout(location = 1) in vec2 a_uv;
uniform mat4 u_clip;
uniform vec4 u_depth;
out vec2 v_uv;
void main() {
    v_uv = a_uv;
    gl_Position = u_clip * vec4(a_position, 1.0);
    float w = gl_Position.w;
    float z = u_depth.x - u_depth.y * w;
    gl_Position.z = w >= u_depth.z && w <= u_depth.w ? clamp(z, -w, w) : z;
}
"#;
/// One program for both materials: a flat object samples the white texel and drops nothing.
const FRAG: &str = r#"#version 300 es
precision highp float;
precision highp sampler2D;
uniform sampler2D u_texture;
uniform vec3 u_color;
uniform float u_cutoff;
in vec2 v_uv;
out vec4 color;
void main() {
    vec4 texel = texture(u_texture, v_uv);
    if (texel.a < u_cutoff) discard;
    color = vec4(texel.rgb * u_color, 1.0);
}
"#;

struct Mesh {
    vertex_array: glow::VertexArray,
    vertex_buffer: glow::Buffer,
    index_buffer: glow::Buffer,
    indices: i32,
}

struct Program {
    program: glow::Program,
    u_clip: Option<glow::UniformLocation>,
    u_depth: Option<glow::UniformLocation>,
    u_color: Option<glow::UniformLocation>,
    u_cutoff: Option<glow::UniformLocation>,
}

/// The world's own picture, at the root target's size.
struct WorldTarget {
    framebuffer: glow::Framebuffer,
    color: glow::Texture,
    depth: glow::Renderbuffer,
    width: u32,
    height: u32,
}

/// The executor's world state: handles stay unique for the executor's life.
#[derive(Default)]
pub(super) struct WorldState {
    meshes: HashMap<u32, Mesh>,
    textures: HashMap<u32, glow::Texture>,
    last_handle: u32,
    program: Option<Program>,
    target: Option<WorldTarget>,
    /// The world of the frame being executed.
    pending: Option<World>,
}

impl WorldState {
    /// Refuse the pending world, if any, before the frame changes anything.
    pub(super) fn check(&self) -> Result<(), ExecError> {
        let Some(world) = &self.pending else {
            return Ok(());
        };
        world
            .check(
                |mesh| self.meshes.contains_key(&mesh),
                |texture| self.textures.contains_key(&texture),
            )
            .map_err(|error| ExecError::Invalid(error.to_string()))
    }

    /// Make the program and the buffers the pending world draws with, so that a failure ends the
    /// frame before anything of it is shown.
    pub(super) fn prepare(
        &mut self,
        gl: &Gl,
        cache: &mut Cache,
        target: &Target,
    ) -> Result<(), ExecError> {
        if self.pending.is_none() {
            return Ok(());
        }
        if self.program.is_none() {
            let program = compile(gl.c(), VERT, FRAG).map_err(ExecError::Invalid)?;
            let at = |name| unsafe { gl.c().get_uniform_location(program, name) };
            self.program = Some(Program {
                program,
                u_clip: at("u_clip"),
                u_depth: at("u_depth"),
                u_color: at("u_color"),
                u_cutoff: at("u_cutoff"),
            });
        }
        let (width, height) = (target.width, target.height);
        if self
            .target
            .as_ref()
            .is_some_and(|t| (t.width, t.height) == (width, height))
        {
            return Ok(());
        }
        if let Some(old) = self.target.take() {
            discard_target(gl, cache, old);
        }
        let made = unsafe {
            let framebuffer = gl.c().create_framebuffer().map_err(|_| ExecError::Lost)?;
            let color = gl.c().create_texture().map_err(|_| ExecError::Lost)?;
            let depth = gl.c().create_renderbuffer().map_err(|_| ExecError::Lost)?;
            // On the draw unit: the present pass samples its own without binding it again.
            bind_draw_texture_with(gl, cache, color, &mut ExecStats::default());
            gl.c().tex_storage_2d(
                glow::TEXTURE_2D,
                1,
                glow::RGBA8,
                width as i32,
                height as i32,
            );
            gl.c()
                .bind_framebuffer(glow::FRAMEBUFFER, Some(framebuffer));
            gl.c().framebuffer_texture_2d(
                glow::FRAMEBUFFER,
                glow::COLOR_ATTACHMENT0,
                glow::TEXTURE_2D,
                Some(color),
                0,
            );
            gl.c().bind_renderbuffer(glow::RENDERBUFFER, Some(depth));
            gl.c().renderbuffer_storage(
                glow::RENDERBUFFER,
                glow::DEPTH_COMPONENT24,
                width as i32,
                height as i32,
            );
            gl.c().framebuffer_renderbuffer(
                glow::FRAMEBUFFER,
                glow::DEPTH_ATTACHMENT,
                glow::RENDERBUFFER,
                Some(depth),
            );
            gl.c().bind_renderbuffer(glow::RENDERBUFFER, None);
            WorldTarget {
                framebuffer,
                color,
                depth,
                width,
                height,
            }
        };
        cache.draw_framebuffer = Some(Some(made.framebuffer));
        cache.read_framebuffer = Some(Some(made.framebuffer));
        if unsafe { gl.c().check_framebuffer_status(glow::FRAMEBUFFER) }
            != glow::FRAMEBUFFER_COMPLETE
        {
            discard_target(gl, cache, made);
            return Err(ExecError::Invalid("the world target is incomplete".into()));
        }
        self.target = Some(made);
        Ok(())
    }

    /// Draw the pending world into its own buffers and copy it over `root`, whose viewport and
    /// size the pass shares and which stays the draw framebuffer. No world, no GL call.
    pub(super) fn draw(
        &self,
        gl: &Gl,
        cache: &mut Cache,
        white: glow::Texture,
        nearest_clamp: glow::Sampler,
        root: glow::Framebuffer,
        godot: bool,
        stats: &mut ExecStats,
    ) {
        let (Some(world), Some(program), Some(own)) = (&self.pending, &self.program, &self.target)
        else {
            return;
        };
        let (width, height) = (own.width as i32, own.height as i32);
        bind_draw_framebuffer(gl, cache, Some(own.framebuffer));
        set_scissor_enabled(gl, cache, false);
        if cache.blend_enabled != Some(false) {
            unsafe { gl.c().disable(glow::BLEND) };
            cache.blend_enabled = Some(false);
        }
        set_color_mask(gl, cache, true);
        set_depth_mask(gl, cache, true);
        let black = [0.0, 0.0, 0.0, 1.0_f32].map(f32::to_bits);
        if cache.clear_color != Some(black) {
            unsafe { gl.c().clear_color(0.0, 0.0, 0.0, 1.0) };
            cache.clear_color = Some(black);
        }
        if !cache.clear_depth {
            unsafe { gl.c().clear_depth_f32(0.0) };
            cache.clear_depth = true;
        }
        unsafe {
            gl.c()
                .clear(glow::COLOR_BUFFER_BIT | glow::DEPTH_BUFFER_BIT)
        };
        set_depth_test(gl, cache, true);
        unsafe {
            gl.c().enable(glow::CULL_FACE);
            gl.c().front_face(glow::CW);
            gl.c().depth_range_f32(FAR_DEPTH, 1.0);
        }
        if cache.program != Some(program.program) {
            gl.use_program(Some(program.program));
            cache.program = Some(program.program);
        }
        if cache.draw_sampler != Some(nearest_clamp) {
            unsafe { gl.c().bind_sampler(UNIT_DRAW, Some(nearest_clamp)) };
            cache.draw_sampler = Some(nearest_clamp);
        }
        let [a, b, near, far] = clip_depth(&world.camera);
        unsafe { gl.c().uniform_4_f32(program.u_depth.as_ref(), a, b, near, far) };
        let aspect = own.width as f32 / own.height as f32;
        for object in &world.objects {
            // `check` has seen every handle.
            let mesh = &self.meshes[&object.mesh];
            let texture = object.texture.map_or(white, |t| self.textures[&t]);
            bind_draw_texture_with(gl, cache, texture, stats);
            bind_vertex_array(gl, cache, mesh.vertex_array);
            let clip = clip_from_local(&world.camera, aspect, &object.pose);
            let [r, g, b] = object.color;
            unsafe {
                gl.c()
                    .uniform_matrix_4_f32_slice(program.u_clip.as_ref(), false, &clip);
                gl.c().uniform_3_f32(program.u_color.as_ref(), r, g, b);
                gl.c().uniform_1_f32(
                    program.u_cutoff.as_ref(),
                    if object.cutout { 0.5 } else { 0.0 },
                );
                gl.c()
                    .draw_elements(glow::TRIANGLES, mesh.indices, glow::UNSIGNED_INT, 0);
            }
        }
        set_depth_test(gl, cache, false);
        unsafe {
            gl.c().disable(glow::CULL_FACE);
            gl.c().front_face(glow::CCW);
            gl.c().depth_range_f32(0.0, 1.0);
            gl.c()
                .invalidate_framebuffer(glow::DRAW_FRAMEBUFFER, &[glow::DEPTH_ATTACHMENT]);
        }
        bind_read(gl, cache, Some(own.framebuffer));
        bind_draw_framebuffer(gl, cache, Some(root));
        // The world's top is its last row; in Godot's orientation the root's top is row 0.
        let (y0, y1) = if godot { (height, 0) } else { (0, height) };
        unsafe {
            gl.c().blit_framebuffer(
                0,
                0,
                width,
                height,
                0,
                y0,
                width,
                y1,
                glow::COLOR_BUFFER_BIT,
                glow::NEAREST,
            )
        };
    }

    /// Forget every object of a lost context without a GL call. Handles go on from the last one,
    /// and a pending world stays, so that its check refuses the old handles it names.
    pub(super) fn forget(&mut self) {
        self.meshes.clear();
        self.textures.clear();
        self.program = None;
        self.target = None;
    }

    /// Delete every object; only on a live context.
    pub(super) fn delete(&mut self, gl: &glow::Context) {
        for (_, mesh) in self.meshes.drain() {
            delete_mesh(gl, mesh);
        }
        for (_, texture) in self.textures.drain() {
            unsafe { gl.delete_texture(texture) };
        }
        if let Some(program) = self.program.take() {
            unsafe { gl.delete_program(program.program) };
        }
        if let Some(target) = self.target.take() {
            delete_target(gl, target);
        }
    }
}

fn delete_mesh(gl: &glow::Context, mesh: Mesh) {
    unsafe {
        gl.delete_vertex_array(mesh.vertex_array);
        gl.delete_buffer(mesh.vertex_buffer);
        gl.delete_buffer(mesh.index_buffer);
    }
}

/// Delete a target while the executor goes on: GL unbinds what is deleted.
fn discard_target(gl: &Gl, cache: &mut Cache, target: WorldTarget) {
    if cache.draw_texture == Some(target.color) {
        cache.draw_texture = None;
    }
    cache.draw_framebuffer = None;
    cache.read_framebuffer = None;
    delete_target(gl.c(), target);
}

fn delete_target(gl: &glow::Context, target: WorldTarget) {
    unsafe {
        gl.delete_framebuffer(target.framebuffer);
        gl.delete_texture(target.color);
        gl.delete_renderbuffer(target.depth);
    }
}

impl CanvasItemsExecutor {
    /// Upload a world mesh and return its handle: `positions` as XYZ triples, `uvs` one pair per
    /// vertex, `indices` a triangle list, clockwise from the front. The bytes are not kept here.
    pub fn create_world_mesh(
        &mut self,
        positions: &[f32],
        uvs: &[f32],
        indices: &[u32],
    ) -> Result<u32, ExecError> {
        check_mesh(positions, uvs, indices)
            .map_err(|error| ExecError::Invalid(error.to_string()))?;
        self.world_ready()?;
        let vertices: Vec<f32> = positions
            .chunks_exact(3)
            .zip(uvs.chunks_exact(2))
            .flat_map(|(p, uv)| [p[0], p[1], p[2], uv[0], uv[1]])
            .collect();
        let gl = &self.gl;
        let cache = &mut self.cache;
        let mesh = unsafe {
            let vertex_array = gl.c().create_vertex_array().map_err(|_| ExecError::Lost)?;
            let vertex_buffer = gl.c().create_buffer().map_err(|_| ExecError::Lost)?;
            let index_buffer = gl.c().create_buffer().map_err(|_| ExecError::Lost)?;
            bind_vertex_array(gl, cache, vertex_array);
            bind_array_buffer(gl, cache, vertex_buffer);
            gl.c().buffer_data_u8_slice(
                glow::ARRAY_BUFFER,
                bytemuck::cast_slice(&vertices),
                glow::STATIC_DRAW,
            );
            for (location, size, offset) in [(0, 3, 0), (1, 2, 12)] {
                gl.c().enable_vertex_attrib_array(location);
                gl.c().vertex_attrib_pointer_f32(
                    location,
                    size,
                    glow::FLOAT,
                    false,
                    VERTEX_BYTES,
                    offset,
                );
            }
            // The element binding belongs to the vertex array bound above.
            gl.c()
                .bind_buffer(glow::ELEMENT_ARRAY_BUFFER, Some(index_buffer));
            gl.c().buffer_data_u8_slice(
                glow::ELEMENT_ARRAY_BUFFER,
                bytemuck::cast_slice(indices),
                glow::STATIC_DRAW,
            );
            Mesh {
                vertex_array,
                vertex_buffer,
                index_buffer,
                indices: indices.len() as i32,
            }
        };
        self.world.last_handle += 1;
        self.world.meshes.insert(self.world.last_handle, mesh);
        Ok(self.world.last_handle)
    }

    /// Upload a world texture (straight RGBA8, rows from the top) and return its handle. The
    /// bytes are not kept here.
    pub fn create_world_texture(
        &mut self,
        width: u32,
        height: u32,
        rgba: &[u8],
    ) -> Result<u32, ExecError> {
        self.world_ready()?;
        check_texture(width, height, rgba, self.max_side)
            .map_err(|error| ExecError::Invalid(error.to_string()))?;
        let gl = &self.gl;
        let texture = unsafe { gl.c().create_texture().map_err(|_| ExecError::Lost)? };
        // The executor's unit 0, through its cache.
        bind_draw_texture_with(gl, &mut self.cache, texture, &mut ExecStats::default());
        unsafe {
            gl.c().tex_storage_2d(
                glow::TEXTURE_2D,
                1,
                glow::RGBA8,
                width as i32,
                height as i32,
            );
            gl.c().tex_sub_image_2d(
                glow::TEXTURE_2D,
                0,
                0,
                0,
                width as i32,
                height as i32,
                glow::RGBA,
                glow::UNSIGNED_BYTE,
                glow::PixelUnpackData::Slice(Some(rgba)),
            );
        }
        self.world.last_handle += 1;
        self.world.textures.insert(self.world.last_handle, texture);
        Ok(self.world.last_handle)
    }

    /// Free a world mesh. An unknown handle, such as one from before a lost context, is ignored.
    /// A handle is never given out again, so to replace a mesh, free it and create the new one.
    pub fn free_world_mesh(&mut self, handle: u32) {
        let Some(mesh) = self.world.meshes.remove(&handle) else {
            return;
        };
        // GL unbinds a deleted object, and a new one can get its name.
        if self.cache.vertex_array == Some(mesh.vertex_array) {
            self.cache.vertex_array = None;
        }
        if self.cache.array_buffer == Some(mesh.vertex_buffer) {
            self.cache.array_buffer = None;
        }
        if self.world_live() {
            delete_mesh(&self.gl.raw, mesh);
        }
    }

    /// Free a world texture, as [`free_world_mesh`](Self::free_world_mesh) does a mesh.
    pub fn free_world_texture(&mut self, handle: u32) {
        let Some(texture) = self.world.textures.remove(&handle) else {
            return;
        };
        if self.cache.draw_texture == Some(texture) {
            self.cache.draw_texture = None;
        }
        if self.world_live() {
            unsafe { self.gl.raw.delete_texture(texture) };
        }
    }

    /// [`execute_frame`](Self::execute_frame) with a world behind the root's 2D: `world` is drawn
    /// into its own buffers and copied over the root target after its clear and before its first
    /// 2D draw. A world that fails [`World::check`], or comes while damage redraw is on, is
    /// refused before the frame changes anything.
    pub fn execute_frame_world(
        &mut self,
        root: &DrawList,
        surfaces: &[SurfacePass<'_>],
        freed: &[u32],
        world: &World,
    ) -> Result<ExecStats, ExecError> {
        // A partial or skipped redraw would not show the world. Turning damage on again redraws
        // the whole target ([`set_options`](Self::set_options)).
        if self.options.damage {
            let refusal = "world: damage redraw must be off";
            return Err(ExecError::Invalid(refusal.into()));
        }
        self.world.pending = Some(world.clone());
        let mut result = self.execute_frame_inner::<false>(root, surfaces, freed);
        self.world.pending = None;
        // A context lost before its event ignores every call without an error. This only narrows
        // the gap: a loss right after this check is still not seen before its event.
        if self.context.is_context_lost() {
            result = Err(ExecError::Lost);
        }
        self.finish_frame(result)
    }

    /// Whether the context that holds the world's objects still takes GL calls.
    fn world_live(&self) -> bool {
        !self.loss.lost() && !self.context.is_context_lost()
    }

    /// A live, prepared context to create world objects on.
    fn world_ready(&mut self) -> Result<(), ExecError> {
        if self.context_state() == ContextState::Lost {
            return Err(ExecError::Lost);
        }
        self.finish_prepare().map_err(ExecError::Invalid)
    }
}
