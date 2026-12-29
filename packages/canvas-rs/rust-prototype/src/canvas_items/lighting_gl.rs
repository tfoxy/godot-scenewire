//! Atlas copies use the already-resident level zero, including compressed sources. One
//! transparent texel on every side matches the cleared border of the RD decal atlas.
use super::lighting::{AtlasPlan, LightLayout};
use super::*;
use std::collections::BTreeMap;

const COPY_LIGHT: &str = r#"#version 300 es
precision highp float;
precision highp int;
precision highp sampler2D;
uniform sampler2D u_source;
uniform ivec2 u_origin;
out vec4 fragColor;
void main() {
  ivec2 size = textureSize(u_source, 0);
  ivec2 p = ivec2(gl_FragCoord.xy) - u_origin;
  fragColor = any(lessThan(p, ivec2(0))) || any(greaterThanEqual(p, size))
    ? vec4(0.0) : texelFetch(u_source, p, 0);
}"#;

#[derive(Default)]
pub(super) struct LightingObjects {
    pub layout: LightLayout,
    pub atlas: AtlasPlan,
    pub omitted: Vec<(u32, u32)>,
    gpu: Option<AtlasGpu>,
}

struct AtlasGpu {
    texture: glow::Texture,
    framebuffer: glow::Framebuffer,
    program: glow::Program,
    origin: Option<glow::UniformLocation>,
    side: u32,
}

impl AtlasGpu {
    fn create(gl: &glow::Context) -> Result<Self, String> {
        let program = compile(gl, PRESENT_VERT, COPY_LIGHT)?;
        unsafe {
            let texture = match gl.create_texture() {
                Ok(texture) => texture,
                Err(e) => {
                    gl.delete_program(program);
                    return Err(e);
                }
            };
            let framebuffer = match gl.create_framebuffer() {
                Ok(framebuffer) => framebuffer,
                Err(e) => {
                    gl.delete_texture(texture);
                    gl.delete_program(program);
                    return Err(e);
                }
            };
            gl.use_program(Some(program));
            gl.uniform_1_i32(
                gl.get_uniform_location(program, "u_source").as_ref(),
                UNIT_DRAW as i32,
            );
            let origin = gl.get_uniform_location(program, "u_origin");
            Ok(Self {
                texture,
                framebuffer,
                program,
                origin,
                side: 0,
            })
        }
    }
    fn delete(self, gl: &glow::Context) {
        unsafe {
            gl.delete_texture(self.texture);
            gl.delete_framebuffer(self.framebuffer);
            gl.delete_program(self.program);
        }
    }
}

/// Resolve resident images and viewport aliases in the pass's current target space. Missing
/// and self-sampled surface targets use the same transparent texel as ordinary draw textures.
pub(super) fn atlas_sources(
    list: &DrawList,
    sources: &IdMap<LightSource>,
    textures: &HashMap<u32, glow::Texture>,
    aliases: &IdMap<u32>,
    objects: &Objects,
) -> BTreeMap<u32, Option<(LightSource, glow::Texture)>> {
    list.lights
        .iter()
        .map(|light| {
            let id = light.texture;
            let source = if id == WHITE_TEXTURE {
                Some((
                    LightSource {
                        size: [1, 1],
                        revision: LightRevision::Default,
                    },
                    objects.white,
                ))
            } else {
                lookup_texture(textures, aliases, objects, id).and_then(|texture| {
                    let source = if let Some(source) = sources.get(&id) {
                        *source
                    } else if let Some(&surface) = aliases.get(&id) {
                        let target = (surface != objects.active)
                            .then(|| objects.parked.get(&surface))
                            .flatten()
                            .and_then(|list| list.target.as_ref());
                        match target {
                            Some(target) => LightSource {
                                size: [target.width, target.height],
                                revision: LightRevision::Surface {
                                    id: surface,
                                    revision: target.render_revision,
                                },
                            },
                            None => LightSource {
                                size: [1, 1],
                                revision: LightRevision::Default,
                            },
                        }
                    } else {
                        return None;
                    };
                    Some((source, texture))
                })
            };
            (id, source)
        })
        .collect()
}

impl LightingObjects {
    pub fn texture(&self, white: glow::Texture) -> glow::Texture {
        self.gpu.as_ref().map_or(white, |gpu| gpu.texture)
    }
    pub fn delete(self, gl: &glow::Context) {
        if let Some(gpu) = self.gpu {
            gpu.delete(gl);
        }
    }
    /// Returns whether atlas coordinates changed, requiring a light record rewrite.
    pub fn update_atlas(
        &mut self,
        gl: &Gl,
        cache: &mut Cache,
        list: &DrawList,
        sources: BTreeMap<u32, Option<(LightSource, glow::Texture)>>,
        sampler: glow::Sampler,
        vertex_array: glow::VertexArray,
        max_side: u32,
    ) -> Result<bool, String> {
        let requested = sources
            .iter()
            .map(|(&id, source)| (id, source.map(|(description, _)| description)))
            .collect();
        let (repacked, copies) = self.atlas.update(requested, max_side);
        self.omitted.clear();
        self.omitted
            .extend(list.lights.iter().enumerate().filter_map(|(index, light)| {
                (!self.atlas.regions.contains_key(&light.texture))
                    .then_some((index as u32, light.texture))
            }));
        if copies.is_empty() {
            return Ok(repacked);
        }
        // All state below is owned by this copy. The draw cache is invalidated before returning.
        let raw = gl.c();
        let result = (|| {
            if self.gpu.is_none() {
                self.gpu = Some(AtlasGpu::create(raw)?);
            }
            let gpu = self.gpu.as_mut().unwrap();
            unsafe {
                raw.active_texture(glow::TEXTURE0 + UNIT_DRAW);
                if gpu.side != self.atlas.side {
                    raw.bind_texture(glow::TEXTURE_2D, Some(gpu.texture));
                    raw.tex_image_2d(
                        glow::TEXTURE_2D,
                        0,
                        glow::RGBA8 as i32,
                        self.atlas.side as i32,
                        self.atlas.side as i32,
                        0,
                        glow::RGBA,
                        glow::UNSIGNED_BYTE,
                        glow::PixelUnpackData::Slice(None),
                    );
                    gpu.side = self.atlas.side;
                }
                raw.bind_framebuffer(glow::FRAMEBUFFER, Some(gpu.framebuffer));
                raw.framebuffer_texture_2d(
                    glow::FRAMEBUFFER,
                    glow::COLOR_ATTACHMENT0,
                    glow::TEXTURE_2D,
                    Some(gpu.texture),
                    0,
                );
                if raw.check_framebuffer_status(glow::FRAMEBUFFER) != glow::FRAMEBUFFER_COMPLETE {
                    return Err("light texture atlas framebuffer is incomplete".into());
                }
                raw.disable(glow::BLEND);
                raw.disable(glow::SCISSOR_TEST);
                raw.disable(glow::DEPTH_TEST);
                raw.color_mask(true, true, true, true);
                raw.use_program(Some(gpu.program));
                raw.bind_vertex_array(Some(vertex_array));
                raw.bind_sampler(UNIT_DRAW, Some(sampler));
                for id in copies {
                    let (_, source) = sources[&id].expect("atlas copy has a resident source");
                    let region = self.atlas.regions[&id];
                    raw.bind_texture(glow::TEXTURE_2D, Some(source));
                    raw.viewport(
                        region.x as i32 - 1,
                        region.y as i32 - 1,
                        region.width as i32 + 2,
                        region.height as i32 + 2,
                    );
                    raw.uniform_2_i32(gpu.origin.as_ref(), region.x as i32, region.y as i32);
                    raw.draw_arrays(glow::TRIANGLES, 0, 3);
                }
            }
            Ok(())
        })();
        *cache = Cache::default();
        if result.is_err() {
            // Retry all regions next time; do not present a partially copied atlas.
            self.atlas = AtlasPlan::default();
        }
        result.map(|()| repacked)
    }
}
