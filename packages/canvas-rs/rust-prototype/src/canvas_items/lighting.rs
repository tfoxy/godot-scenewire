//! Point-light data layout and the RD canvas light pass. Only lit programs read these rows.
use gsw_canvas_draw_list::{ItemLighting, PointLight};

use super::{ITEM_TEXELS, ITEMS_PER_ROW, MSDF_COVERAGE};

pub(super) const ROW_WIDTH: u32 = ITEMS_PER_ROW * ITEM_TEXELS;
pub(super) const LIT_ITEM_TEXELS: u32 = 7;
pub(super) const LIGHT_TEXELS: u32 = 5;
pub(super) const LIT_ITEMS_PER_ROW: u32 = ROW_WIDTH / LIT_ITEM_TEXELS;
pub(super) const LIGHTS_PER_ROW: u32 = ROW_WIDTH / LIGHT_TEXELS;

/// A module for the caller to register as its builtin lit program, with its own program id.
pub const BUILTIN_LIT_MODULE: &str = r#"#define GSW_LIT
void godot_item_fragment(inout vec4 COLOR, in vec2 UV, inout vec3 NORMAL, inout vec3 NORMAL_MAP, inout float NORMAL_MAP_DEPTH, inout vec3 LIGHT_VERTEX, inout vec2 SHADOW_VERTEX, in vec4 SPECULAR_SHININESS) {}
"#;

pub(super) fn is_lit(module: &str) -> bool {
    module.lines().any(|line| line.trim() == "#define GSW_LIT")
}

/// The two independently normalized transforms with the canvas applied second. Multiplication
/// is constant over an item; the final normal is normalized in the fragment stage.
fn normal_matrix(item: &ItemLighting) -> [f32; 4] {
    fn columns([x, y, z, w]: [f32; 4]) -> [f32; 4] {
        let norm = |a: f32, b: f32| {
            let len = a.hypot(b);
            if len > 0.0 {
                [a / len, b / len]
            } else {
                [0.0, 0.0]
            }
        };
        let [x, y] = norm(x, y);
        let [z, w] = norm(z, w);
        [x, y, z, w]
    }
    let [a, b, c, d] = columns(item.item_transform);
    let [x, y, z, w] = columns(item.canvas_transform);
    [x * a + z * b, y * a + w * b, x * c + z * d, y * c + w * d]
}

pub(super) fn item_texels(item: &ItemLighting) -> [[f32; 4]; LIT_ITEM_TEXELS as usize] {
    let mut out = [[0.0; 4]; LIT_ITEM_TEXELS as usize];
    out[0] = item.modulate;
    out[1] = item.canvas_tint;
    out[2] = normal_matrix(item);
    out[3][0] = item.lights.len() as f32;
    for (i, &light) in item.lights.iter().enumerate() {
        out[3 + (i + 1) / 4][(i + 1) % 4] = light as f32;
    }
    out
}

pub(super) fn light_texels(
    light: &PointLight,
    atlas: [f32; 4],
) -> [[f32; 4]; LIGHT_TEXELS as usize] {
    let [a, b, c, d, x, y] = light.texture_matrix;
    let [r, g, b_color, alpha] = light.color;
    [
        [a, c, x, light.blend as u32 as f32],
        [b, d, y, 0.0],
        [light.position[0], light.position[1], light.position[2], 0.0],
        [r, g, b_color, alpha * light.energy],
        atlas,
    ]
}

/// Lit variants of the existing vertex stages use the same positions, and interpolate the
/// target position directly. The unlit source is returned untouched by its normal caller.
pub(super) fn vertex(source: &str, custom: bool) -> String {
    let declarations = format!(
        r#"uniform ivec2 gsw_light_layout;
flat out int v_lighting_item;
out vec2 v_light_position;
flat out vec4 v_canvas_tint;
flat out vec4 v_normal_transform;
ivec2 gsw_item_lighting_at(int item) {{
  return ivec2((item % {LIT_ITEMS_PER_ROW}) * {LIT_ITEM_TEXELS}, gsw_light_layout.x + item / {LIT_ITEMS_PER_ROW});
}}
"#
    );
    let source = source.replace("void main() {", &format!("{declarations}void main() {{"));
    if custom {
        source
            .replace(
                "flat out vec4 v_tint;",
                "flat out vec4 v_tint;\nflat out uint v_untextured;",
            )
            .replace(
                "vec4 gsw_color = a_color * vec4(gsw_t1.zw, gsw_t2.xy) * a_inst_color;",
                r#"v_lighting_item = gsw_item;
  ivec2 gsw_lit_at = gsw_item_lighting_at(gsw_item);
  vec4 gsw_color = a_color * texelFetch(u_items, gsw_lit_at, 0) * a_inst_color;
  v_canvas_tint = texelFetch(u_items, gsw_lit_at + ivec2(1, 0), 0);
  v_normal_transform = texelFetch(u_items, gsw_lit_at + ivec2(2, 0), 0);
  v_untextured = 0u;"#,
            )
            .replace(
                "v_uv = gsw_uv;",
                "v_light_position = gsw_vertex;\n  v_uv = gsw_uv;",
            )
    } else {
        source.replace(
            "vec4 modulate = vec4(t1.zw, t2.xy);",
            r#"v_lighting_item = item;
  v_light_position = design;
  ivec2 gsw_lit_at = gsw_item_lighting_at(item);
  vec4 modulate = texelFetch(u_items, gsw_lit_at, 0);
  v_canvas_tint = texelFetch(u_items, gsw_lit_at + ivec2(1, 0), 0);
  v_normal_transform = texelFetch(u_items, gsw_lit_at + ivec2(2, 0), 0);"#,
        )
    }
}

pub(super) fn fragment(module: &str) -> String {
    format!(
        r#"#version 300 es
precision highp float;
precision highp int;
precision highp sampler2D;
uniform sampler2D TEXTURE;
uniform sampler2D u_items;
uniform sampler2D GSW_LIGHT_ATLAS;
uniform sampler2D GSW_NORMAL_MAP_TEXTURE;
uniform sampler2D GSW_SPECULAR_MAP;
uniform ivec2 gsw_light_layout;
uniform bool gsw_has_normal;
uniform vec2 gsw_normal_sign;
uniform bool gsw_normal_transpose;
uniform vec4 gsw_specular_shininess;
uniform bool gsw_use_specular;
uniform bool gsw_premultiply_out;
uniform bool gsw_msdf_on;
uniform vec2 gsw_msdf;
uniform bool gsw_msdf_no_median;
in vec2 v_uv;
in vec4 v_color;
flat in vec4 v_tint;
flat in uint v_untextured;
flat in int v_lighting_item;
in vec2 v_light_position;
flat in vec4 v_canvas_tint;
flat in vec4 v_normal_transform;
out vec4 gsw_frag_color;
{MSDF_COVERAGE}
{module}
vec3 gsw_light_normal(vec3 direction, vec3 normal, vec3 base, vec3 light, vec4 specular, bool specular_used) {{
  float ndotl = max(0.0, dot(normal, direction));
  vec3 diffuse = light * base * ndotl;
  if (!specular_used) return diffuse;
  vec3 half_vec = normalize(vec3(0.0, 0.0, 1.0) + direction);
  float ndotv = max(normal.z, 0.0);
  float ndoth = max(dot(normal, half_vec), 0.0);
  float shininess = exp2(15.0 * specular.a + 1.0) * 0.25;
  float blinn = pow(ndoth, shininess) * (shininess + 8.0) * (1.0 / (8.0 * 3.141592653589793));
  float s = blinn / max(4.0 * ndotv * ndotl, 0.75);
  return specular.rgb * light * s + diffuse;
}}
void main() {{
  vec4 color = v_color * v_tint;
  if (gsw_msdf_on) {{
    color.a *= gsw_msdf_coverage(TEXTURE, v_uv, gsw_msdf, gsw_msdf_no_median);
  }} else {{
    vec4 sampled = texture(TEXTURE, v_uv);
    color *= v_untextured != 0u ? vec4(1.0) : sampled;
  }}
  ivec2 item_at = ivec2((v_lighting_item % {LIT_ITEMS_PER_ROW}) * {LIT_ITEM_TEXELS}, gsw_light_layout.x + v_lighting_item / {LIT_ITEMS_PER_ROW});
  vec4 light_list = texelFetch(u_items, item_at + ivec2(3, 0), 0);
  int light_count = int(light_list.x);
  bool normal_used = gsw_has_normal && light_count > 0;
#ifdef GSW_NORMAL_USED
  normal_used = true;
#endif
  vec3 normal = vec3(0.0, 0.0, 1.0);
  if (normal_used && gsw_has_normal) {{
    vec2 n = texture(GSW_NORMAL_MAP_TEXTURE, v_uv).xy * vec2(2.0, -2.0) - vec2(1.0, -1.0);
    if (gsw_normal_transpose) n = n.yx;
    n *= gsw_normal_sign;
    normal = vec3(n, sqrt(max(0.0, 1.0 - dot(n, n))));
  }}
  bool specular_used = light_count > 0 && normal_used && gsw_use_specular;
#ifdef GSW_SPECULAR_SHININESS_USED
  specular_used = true;
#endif
  vec4 specular = vec4(1.0);
  if (specular_used) specular = texture(GSW_SPECULAR_MAP, v_uv) * gsw_specular_shininess;
  vec3 normal_map = vec3(0.0, 0.0, 1.0);
  float normal_depth = 1.0;
  vec3 light_vertex = vec3(v_light_position, 0.0);
  vec2 shadow_vertex = v_light_position;
  godot_item_fragment(color, v_uv, normal, normal_map, normal_depth, light_vertex, shadow_vertex, specular);
#ifdef GSW_NORMAL_MAP_USED
  normal = mix(vec3(0.0, 0.0, 1.0), normal_map * vec3(2.0, -2.0, 1.0) - vec3(1.0, -1.0, 0.0), normal_depth);
  normal_used = true;
#endif
  if (normal_used) normal = normalize(vec3(mat2(v_normal_transform.xy, v_normal_transform.zw) * normal.xy, normal.z));
  vec4 base = color;
#ifdef GSW_LIGHT_ONLY
  float light_alpha = 0.0;
#elif !defined(GSW_UNSHADED)
  color *= v_canvas_tint;
#endif
#ifndef GSW_UNSHADED
  for (int i = 0; i < 15; ++i) {{
    if (i >= light_count) break;
    int slot = i + 1;
    if (slot % 4 == 0) light_list = texelFetch(u_items, item_at + ivec2(3 + slot / 4, 0), 0);
    int light_index = int(light_list[slot % 4]);
    ivec2 at = ivec2((light_index % {LIGHTS_PER_ROW}) * {LIGHT_TEXELS}, gsw_light_layout.y + light_index / {LIGHTS_PER_ROW});
    vec4 mx = texelFetch(u_items, at, 0);
    vec4 my = texelFetch(u_items, at + ivec2(1, 0), 0);
    vec3 p = vec3(v_light_position, 1.0);
    vec2 uv = vec2(dot(mx.xyz, p), dot(my.xyz, p));
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0)))) continue;
    vec4 atlas = texelFetch(u_items, at + ivec2(4, 0), 0);
    if (atlas.z <= 0.0) continue;
    vec4 light = textureLod(GSW_LIGHT_ATLAS, atlas.xy + uv * atlas.zw, 0.0);
    vec4 light_base = texelFetch(u_items, at + ivec2(3, 0), 0);
    light.rgb *= light_base.rgb;
#ifdef GSW_LIGHT_CODE
    vec3 light_position = texelFetch(u_items, at + ivec2(2, 0), 0).xyz;
    vec3 light_direction = normalize(light_position - light_vertex);
    vec4 light_result = vec4(0.0);
    vec4 shadow_modulate = vec4(1.0);
    godot_item_light(light_result, normal, light_vertex, light_position, light_direction, light, light_base.a, false, base, v_uv, specular, shadow_modulate);
    light = light_result;
#else
    light.rgb *= light_base.a;
    if (normal_used) {{
      vec3 light_position = texelFetch(u_items, at + ivec2(2, 0), 0).xyz;
      light.rgb = gsw_light_normal(normalize(light_position - light_vertex), normal, base.rgb, light.rgb, specular, specular_used);
    }} else {{
      light.rgb *= base.rgb;
    }}
#endif
    if (mx.w == 0.0) color.rgb += light.rgb * light.a;
    else if (mx.w == 1.0) color.rgb -= light.rgb * light.a;
    else color.rgb = mix(color.rgb, light.rgb, light.a);
#ifdef GSW_LIGHT_ONLY
    light_alpha += light.a;
#endif
  }}
#endif
#ifdef GSW_LIGHT_ONLY
  color.a *= light_alpha;
#endif
  // The normalized target clamps straight RGBA before blending. Do the same
  // before producing premultiplied output for our blend factors.
  color = clamp(color, 0.0, 1.0);
  gsw_frag_color = gsw_premultiply_out ? vec4(color.rgb * color.a, color.a) : color;
}}
"#
    )
}

use std::collections::BTreeMap;

/// The sampled rectangle excludes its one-texel transparent border.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) struct AtlasRegion {
    pub x: u32,
    pub y: u32,
    pub width: u32,
    pub height: u32,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) struct LightSource {
    pub size: [u32; 2],
    pub revision: LightRevision,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum LightRevision {
    Image(u32),
    Surface { id: u32, revision: u64 },
    Default,
}

#[derive(Default)]
pub(super) struct AtlasPlan {
    sources: BTreeMap<u32, Option<LightSource>>,
    pub side: u32,
    pub regions: BTreeMap<u32, AtlasRegion>,
}

impl AtlasPlan {
    /// Return the regions that need copying. Moving a light changes no texture source.
    /// Pixel replacement with unchanged dimensions copies only that region.
    pub fn update(
        &mut self,
        sources: BTreeMap<u32, Option<LightSource>>,
        max_side: u32,
    ) -> (bool, Vec<u32>) {
        let same_set = sources.len() == self.sources.len()
            && sources.iter().all(|(id, source)| {
                self.sources
                    .get(id)
                    .is_some_and(|previous| previous.map(|s| s.size) == source.map(|s| s.size))
            });
        if same_set {
            let changed = sources
                .iter()
                .filter_map(|(id, source)| {
                    (self.regions.contains_key(id) && self.sources.get(id) != Some(source))
                        .then_some(*id)
                })
                .collect();
            self.sources = sources;
            return (false, changed);
        }
        let mut sizes: Vec<_> = sources
            .iter()
            .filter_map(|(&id, source)| {
                let [w, h] = (*source)?.size;
                (w > 0
                    && h > 0
                    && w <= max_side.saturating_sub(2)
                    && h <= max_side.saturating_sub(2))
                .then_some((id, w, h))
            })
            .collect();
        // Tallest shelves first, with texture id as a stable tiebreaker.
        sizes.sort_by_key(|&(id, w, h)| (std::cmp::Reverse(h), std::cmp::Reverse(w), id));
        let minimum = sizes
            .iter()
            .map(|&(_, w, h)| w.max(h) + 2)
            .max()
            .unwrap_or(1);
        self.side = self.side.max(minimum.next_power_of_two().min(max_side));
        loop {
            self.regions.clear();
            let (mut x, mut y, mut shelf) = (0, 0, 0);
            for &(id, width, height) in &sizes {
                if x + width + 2 > self.side {
                    x = 0;
                    y += shelf;
                    shelf = 0;
                }
                if y + height + 2 > self.side {
                    continue;
                }
                self.regions.insert(
                    id,
                    AtlasRegion {
                        x: x + 1,
                        y: y + 1,
                        width,
                        height,
                    },
                );
                x += width + 2;
                shelf = shelf.max(height + 2);
            }
            if self.regions.len() == sizes.len() || self.side == max_side {
                break;
            }
            self.side = self.side.saturating_mul(2).min(max_side);
        }
        self.sources = sources;
        (true, self.regions.keys().copied().collect())
    }

    pub fn rect(&self, texture: u32) -> [f32; 4] {
        self.regions.get(&texture).map_or([0.0; 4], |r| {
            let side = self.side as f32;
            [
                r.x as f32 / side,
                r.y as f32 / side,
                r.width as f32 / side,
                r.height as f32 / side,
            ]
        })
    }
}

/// Rows are appended after the ordinary item rows. Each record lies wholly within one row,
/// so dirty updates can use a packed slice of records without touching its neighbours.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(super) struct LightLayout {
    pub item_rows: u32,
    pub light_rows: u32,
}
impl LightLayout {
    pub fn for_list(items: usize, lights: usize) -> Self {
        if items == 0 {
            return Self::default();
        }
        Self {
            item_rows: (items as u32).div_ceil(LIT_ITEMS_PER_ROW),
            light_rows: (lights as u32).div_ceil(LIGHTS_PER_ROW),
        }
    }
    pub fn total(self) -> u32 {
        self.item_rows + self.light_rows
    }
}

/// Patches tightly packed records inside their rows. Never updates a record outside the
/// producer's dirty ranges, except on allocation or atlas repacking.
pub(super) fn upload_records<const N: usize>(
    count: usize,
    ranges: &gsw_canvas_draw_list::Ranges,
    full: bool,
    row: u32,
    mut record: impl FnMut(usize) -> [[f32; 4]; N],
    mut issue: impl FnMut(u32, u32, u32, &[u8]),
) {
    let per_row = ROW_WIDTH / N as u32;
    let full_range = [(0, count as u32)];
    let ranges = if full {
        &full_range[..]
    } else {
        ranges.as_slice()
    };
    let mut scratch = Vec::new();
    for &(mut start, end) in ranges {
        let end = end.min(count as u32);
        while start < end {
            let stop = end.min((start / per_row + 1) * per_row);
            scratch.clear();
            for i in start..stop {
                scratch.extend_from_slice(&record(i as usize));
            }
            issue(
                (start % per_row) * N as u32,
                row + start / per_row,
                (stop - start) * N as u32,
                bytemuck::cast_slice(&scratch),
            );
            start = stop;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn atlas_reuses_regions_on_pixel_change_and_omits_oversized_sources() {
        let source = |w, h, revision| {
            Some(LightSource {
                size: [w, h],
                revision: LightRevision::Image(revision),
            })
        };
        let mut atlas = AtlasPlan::default();
        let mut sources = BTreeMap::from([
            (1, source(3, 2, 1)),
            (2, source(3, 2, 1)),
            (3, source(16, 1, 1)),
        ]);
        assert_eq!(atlas.update(sources.clone(), 16), (true, vec![1, 2]));
        let regions = atlas.regions.clone();
        assert_eq!(atlas.rect(3), [0.0; 4]);
        assert_eq!(atlas.update(sources.clone(), 16), (false, vec![]));
        sources.insert(2, source(3, 2, 2));
        assert_eq!(atlas.update(sources.clone(), 16), (false, vec![2]));
        assert_eq!(atlas.regions, regions);
        let mut restored = AtlasPlan::default();
        assert_eq!(restored.update(sources, 16), (true, vec![1, 2]));
        assert_eq!(restored.regions, regions);
    }

    #[test]
    fn atlas_grows_and_reports_textures_that_do_not_fit() {
        let mut atlas = AtlasPlan::default();
        let source = Some(LightSource {
            size: [6, 6],
            revision: LightRevision::Image(1),
        });
        assert_eq!(
            atlas.update(BTreeMap::from([(1, source)]), 16),
            (true, vec![1])
        );
        assert_eq!(atlas.side, 8);
        let sources = (1..=5).map(|id| (id, source)).collect();
        assert_eq!(atlas.update(sources, 16), (true, vec![1, 2, 3, 4]));
        assert_eq!(atlas.side, 16);
        assert_eq!(atlas.rect(5), [0.0; 4]);
        let remaining = (2..=5).map(|id| (id, source)).collect();
        assert_eq!(atlas.update(remaining, 16), (true, vec![2, 3, 4, 5]));
        assert_ne!(atlas.rect(5), [0.0; 4]);
        for a in atlas.regions.values() {
            for b in atlas.regions.values().filter(|b| *b != a) {
                // Outer rectangles, including both transparent borders, never overlap.
                assert!(
                    a.x + a.width + 2 <= b.x
                        || b.x + b.width + 2 <= a.x
                        || a.y + a.height + 2 <= b.y
                        || b.y + b.height + 2 <= a.y
                );
            }
        }
    }

    #[test]
    fn list_rows_pack_all_fifteen_indices_and_only_dirty_record_is_uploaded() {
        let mut item = ItemLighting::default();
        item.lights = (20..35).collect();
        let texels = item_texels(&item);
        assert_eq!(texels[3], [15.0, 20.0, 21.0, 22.0]);
        assert_eq!(texels[6], [31.0, 32.0, 33.0, 34.0]);
        let mut ranges = gsw_canvas_draw_list::Ranges::default();
        ranges.add(LIT_ITEMS_PER_ROW, LIT_ITEMS_PER_ROW + 1);
        let mut calls = 0;
        upload_records(
            (LIT_ITEMS_PER_ROW + 2) as usize,
            &ranges,
            false,
            3,
            |_| texels,
            |x, y, width, bytes| {
                calls += 1;
                assert_eq!((x, y, width), (0, 4, LIT_ITEM_TEXELS));
                assert_eq!(bytes, bytemuck::cast_slice::<_, u8>(&texels));
            },
        );
        assert_eq!(calls, 1);
    }

    #[test]
    fn fake_texture_light_updates_leave_other_rows_intact_and_restore() {
        use gsw_canvas_draw_list::{LightBlend, Ranges};
        let mut records = vec![
            PointLight {
                texture: 1,
                texture_matrix: [0.25, 0.0, 0.0, 0.25, 0.5, 0.5],
                position: [8.0, 12.0, 3.0],
                color: [0.25, 0.5, 0.75, 1.0],
                energy: 1.0,
                blend: LightBlend::Mix,
            };
            LIGHTS_PER_ROW as usize + 1
        ];
        let mut texture = vec![[0.0; 4]; 4 * ROW_WIDTH as usize];
        let mut dirty = Ranges::default();
        let upload = |records: &[PointLight], dirty: &Ranges, full, tex: &mut [[f32; 4]]| {
            let mut patches = Vec::new();
            upload_records(
                records.len(),
                dirty,
                full,
                2,
                |i| light_texels(&records[i], [0.125, 0.125, 0.5, 0.5]),
                |x, y, width, bytes| {
                    patches.push((x, y, width));
                    let start = (y * ROW_WIDTH + x) as usize;
                    tex[start..start + width as usize].copy_from_slice(bytemuck::cast_slice(bytes));
                },
            );
            patches
        };
        upload(&records, &dirty, true, &mut texture);
        let original = texture.clone();
        assert!(upload(&records, &dirty, false, &mut texture).is_empty());
        records[LIGHTS_PER_ROW as usize].energy = 0.25;
        dirty.add(LIGHTS_PER_ROW, LIGHTS_PER_ROW + 1);
        assert_eq!(
            upload(&records, &dirty, false, &mut texture),
            vec![(0, 3, LIGHT_TEXELS)]
        );
        assert_eq!(
            &texture[..3 * ROW_WIDTH as usize],
            &original[..3 * ROW_WIDTH as usize]
        );
        assert_eq!(texture[3 * ROW_WIDTH as usize + 3][3], 0.25);
        let mut restored = vec![[0.0; 4]; texture.len()];
        upload(&records, &Ranges::default(), true, &mut restored);
        assert_eq!(restored, texture);
    }

    #[test]
    fn sampler_limit_reserves_three_units_for_lighting() {
        use super::super::program_sampler_unit;
        let names: Vec<_> = (0..10)
            .map(|i| format!("user_{i}"))
            .chain(
                [
                    "GSW_LIGHT_ATLAS",
                    "GSW_NORMAL_MAP_TEXTURE",
                    "GSW_SPECULAR_MAP",
                ]
                .map(str::to_owned),
            )
            .collect();
        for (i, name) in names.iter().enumerate() {
            assert_eq!(program_sampler_unit(name, 1, i), Ok(3 + i as u32));
        }
        assert!(
            program_sampler_unit("user_10", 1, names.len())
                .unwrap_err()
                .contains("user_10")
        );
        assert_eq!(program_sampler_unit("user_10", 1, 10), Ok(13));
    }

    #[test]
    fn interpolated_target_position_matches_fragment_affine_transform() {
        let vertices = [[6.0, 9.0], [30.0, 11.0], [12.0, 35.0]];
        let weights = [0.25, 0.125, 0.625];
        let texture_row = [0.125, -0.0625, 0.5];
        let at = |p: [f32; 2]| p[0] * texture_row[0] + p[1] * texture_row[1] + texture_row[2];
        let mut interpolated_position = [0.0, 0.0];
        let mut interpolated_uv = 0.0;
        for (p, weight) in vertices.into_iter().zip(weights) {
            interpolated_position[0] += p[0] * weight;
            interpolated_position[1] += p[1] * weight;
            interpolated_uv += at(p) * weight;
        }
        assert_eq!(at(interpolated_position), interpolated_uv);
    }

    #[test]
    fn normal_columns_are_normalized_before_composition() {
        let item = ItemLighting {
            item_transform: [0.0, 3.0, -2.0, 0.0],
            canvas_transform: [2.0, 0.0, 0.0, -4.0],
            ..Default::default()
        };
        assert_eq!(normal_matrix(&item), [0.0, -1.0, -1.0, 0.0]);
    }
}
