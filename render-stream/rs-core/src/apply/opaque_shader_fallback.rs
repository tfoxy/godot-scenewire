//! Opt-in opaque fallback for a shader on a standalone rectangular cover.
use super::*;
use crate::item_meta::ItemMetaTable;
use crate::state::Command;
use bindings::{sampler_binding_id, sampler_texture};

const GROUP: &str = "scenewire_opaque_shader_fallback";

impl Applier {
    /// Use the existing item metadata grant to opt an item into a solid white placeholder.
    /// Tag the item that owns the shader and draws one untextured rectangle. If its command
    /// is missing, use its local Control rectangle. Its shader's named samplers must all
    /// reference full images before the shader can replace the cover.
    pub fn update_opaque_shader_items(&mut self, meta: &ItemMetaTable) {
        let mask = meta
            .grant
            .as_ref()
            .and_then(|g| g.groups.iter().position(|name| name == GROUP))
            .map(|bit| 1 << bit);
        let ids = mask.map_or_else(IntegerIdSet::default, |mask| {
            meta.rows
                .keys()
                .copied()
                .filter(|id| meta.groups(*id).is_some_and(|groups| groups & mask != 0))
                .collect()
        });
        self.set_opaque_shader_items(ids);
    }

    /// Delta records only change the group membership of the rows they carry.
    pub fn update_opaque_shader_rows(&mut self, meta: &ItemMetaTable, ids: &[Id]) {
        let Some(bit) = meta
            .grant
            .as_ref()
            .and_then(|g| g.groups.iter().position(|name| name == GROUP))
        else {
            return;
        };
        for &id in ids {
            let changed = if meta
                .groups(id)
                .is_some_and(|groups| groups & (1 << bit) != 0)
            {
                self.opaque_shader_items.insert(id)
            } else {
                self.opaque_shader_items.remove(&id)
            };
            if changed {
                self.opaque_shader_items_changed = true;
                self.surfaces_rebuild = true;
            }
        }
    }

    pub(super) fn set_opaque_shader_items(&mut self, ids: IntegerIdSet) {
        if self.opaque_shader_items != ids {
            self.opaque_shader_items = ids;
            self.opaque_shader_items_changed = true;
            self.surfaces_rebuild = true;
        }
    }

    pub(super) fn refresh_opaque_shader_rects(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        residency_changed: bool,
        programs_changed: bool,
    ) {
        let tags_changed = std::mem::take(&mut self.opaque_shader_items_changed);
        if !tags_changed && self.opaque_shader_items.is_empty() {
            return;
        }
        let mut tags_removed = false;
        for id in &delta.items_removed {
            tags_removed |= self.opaque_shader_items.remove(id);
        }
        let items_changed = delta
            .items_upserted
            .iter()
            .any(|id| self.opaque_shader_items.contains(id));
        if !(tags_changed
            || tags_removed
            || self.first
            || delta.full
            || items_changed
            || residency_changed
            || programs_changed
            || !self.changed_globals.is_empty()
            || !delta.shaders_upserted.is_empty()
            || !delta.shaders_removed.is_empty()
            || !delta.materials_upserted.is_empty()
            || !delta.materials_removed.is_empty())
        {
            return;
        }
        let rects = self
            .opaque_shader_items
            .iter()
            .filter_map(|id| {
                let item = state.items.get(id)?;
                let rect = match item.commands.list.as_slice() {
                    [Command::Rect { .. }] if self.opaque_shader_ready(state, item) => return None,
                    [Command::Rect { rect, .. }] => *rect,
                    _ => item.custom_rect_rect,
                };
                (rect.iter().all(|v| v.is_finite()) && rect[2] > 0.0 && rect[3] > 0.0)
                    .then_some((*id, rect))
            })
            .collect();
        if self.opaque_shader_rects != rects {
            self.opaque_shader_rects = rects;
            self.force_walk = true;
            self.surfaces_rebuild = true;
        }
    }

    fn opaque_shader_ready(&self, state: &ResolvedState, item: &Item) -> bool {
        let Some(material) = item
            .material
            .and_then(|id| state.materials.get(&id))
            .filter(|material| material.status == EntryStatus::Ok && !item.use_parent_material)
        else {
            return false;
        };
        let Some(shader) = material
            .shader
            .and_then(|id| state.shaders.get(&id))
            .filter(|shader| shader.status == EntryStatus::Ok)
        else {
            return false;
        };
        let Some(ProgramEntry::Ready(info)) = shader.hash.and_then(|hash| self.programs.get(&hash))
        else {
            return false;
        };
        if info.light == LightMode::LightOnly {
            return false;
        }
        let params = ParamIndex::new(&material.params);
        info.samplers.iter().all(|sampler| {
            let Some(wire) = sampler_texture(&params, &self.globals, Some(shader), sampler) else {
                return false;
            };
            let Some(image) = loading_previews::image_id(state, wire) else {
                return false;
            };
            if self.loading_placeholder != LoadingPlaceholder::Preview
                && image != sampler_binding_id(state, wire)
            {
                return false;
            }
            // An older image at the same id and preview textures cannot stand in for a mask input.
            self.resident.get(&image).is_some_and(|resident| {
                resident.kind == TextureKind::Image
                    && resident.version == state.textures[&image].version
            })
        })
    }
}

#[cfg(test)]
mod tests {
    use super::super::tests::loading_placeholder_tests::{page_preview, pixels, sampler_scene, HASH};
    use super::super::tests::{full_delta, viewport};
    use super::*;
    use crate::item_meta::{ItemMetaCol, ItemMetaGrant, ItemMetaRow};
    use crate::state::{DefaultTexture, ParamValue, VariantType};

    const CODE: Hash = Hash([88; 32]);
    const GRAIN: Hash = Hash([89; 32]);
    const COVER: Id = 2;

    fn tag(a: &mut Applier, id: Id) {
        a.update_opaque_shader_items(&ItemMetaTable {
            grant: Some(ItemMetaGrant {
                fields: vec![],
                groups: vec!["other".into(), GROUP.into()],
                meta_keys: vec![],
            }),
            rows: [(
                id,
                ItemMetaRow::Node(vec![ItemMetaCol::Uint(2)].into_boxed_slice()),
            )]
            .into_iter()
            .collect(),
            ..ItemMetaTable::default()
        });
    }

    fn program() -> ProgramEntry {
        ProgramEntry::Ready(ProgramInfo::from_meta_json(
            1,
            &serde_json::json!({
                "blend": "mix", "lightMode": "normal", "time": true,
                "uniforms": [
                    {"name": "cells", "type": "vec3", "components": 3, "arrayLength": 121, "unset": vec![0; 363]},
                    {"name": "palette", "type": "vec3", "components": 3, "arrayLength": 8, "unset": vec![0; 24]},
                    {"name": "cutoff", "type": "float", "components": 1, "unset": [0.25]},
                ],
                "samplers": [{"name": "art"}, {"name": "grain"}],
            }).to_string(),
        ).unwrap())
    }

    fn scene() -> ResolvedState {
        let mut state = sampler_scene(Some(5), false);
        let mut grain = state.textures[&5].clone();
        grain.id = 7;
        grain.hash = Some(GRAIN);
        state.textures.insert(7, grain);
        state
            .shaders
            .get_mut(&41)
            .unwrap()
            .default_textures
            .push(DefaultTexture {
                name: "grain".into(),
                index: 0,
                tex: 7,
            });
        state.materials.get_mut(&40).unwrap().params.extend([
            Param {
                name: "cells".into(),
                ty: VariantType::PackedVector3Array,
                value: ParamValue::Nested {
                    components: 3,
                    values: vec![1.0; 363],
                },
            },
            Param {
                name: "palette".into(),
                ty: VariantType::PackedColorArray,
                value: ParamValue::Nested {
                    components: 4,
                    values: vec![
                        1.0, 0.0, 0.5, 0.125, 0.25, 0.75, 1.0, 0.25, 0.5, 0.0, 1.0, 0.5, 0.0, 0.25,
                        0.75, 1.0,
                    ],
                },
            },
            Param {
                name: "cutoff".into(),
                ty: VariantType::Float,
                value: ParamValue::Scalar(0.5),
            },
        ]);
        state
    }

    fn cover_draw(a: &Applier) -> &Draw {
        let draw = a.assembled_draws().last().unwrap();
        let first_vertex = a.list.indices[draw.first_index as usize] as usize;
        assert_eq!(a.list.vertices[first_vertex].item, a.items[&COVER].row);
        draw
    }

    fn assert_cover(a: &Applier, rect: Rect) {
        let draw = cover_draw(a);
        assert_eq!(
            (draw.program, draw.texture, draw.blend),
            (BUILTIN_PROGRAM, WHITE_TEXTURE, Blend::Disabled as u32)
        );
        assert_eq!(draw.index_count, 6);
        let base = a.group_quads[&COVER] as usize;
        assert_eq!(a.list.vertices[base].pos, [rect[0], rect[1]]);
        assert_eq!(
            a.list.vertices[base + 2].pos,
            [rect[0] + rect[2], rect[1] + rect[3]]
        );
        assert_eq!(a.list.items[a.items[&COVER].row as usize].modulate, WHITE);
    }

    #[test]
    fn stays_opaque_when_shader_finishes_before_or_after_full_images() {
        for loading in [
            LoadingPlaceholder::White,
            LoadingPlaceholder::None,
            LoadingPlaceholder::Preview,
        ] {
            for program_first in [false, true] {
                let mut a = Applier::new(viewport());
                a.set_deferred_cover(true);
                a.loading_placeholder = loading;
                tag(&mut a, COVER);
                let state = scene();
                let mut store = PayloadStore::default();
                a.defer(HASH);
                a.defer(GRAIN);
                a.mark_linking(CODE);
                let rect = [0.0, 0.0, 64.0, 32.0];
                a.apply(&state, &full_delta(&state), &store);
                assert_cover(&a, rect);
                a.list.consumed();
                if loading == LoadingPlaceholder::Preview {
                    page_preview(&mut a, 0);
                    assert!(a.revisit(&state, &store));
                    assert_cover(&a, rect);
                    a.list.consumed();
                }
                if program_first {
                    a.set_program(CODE, program());
                    assert!(a.revisit(&state, &store));
                    assert_cover(&a, rect);
                    a.list.consumed();
                }
                let transparent = vec![0; 1024];
                store.textures.insert(
                    GRAIN,
                    payloads::texture_rgba8("RGBA8", 16, 16, &transparent).unwrap(),
                );
                assert!(a.revisit(&state, &store));
                assert_cover(&a, rect);
                a.list.consumed();
                pixels(&mut store, 255);
                assert!(a.revisit(&state, &store));
                if !program_first {
                    assert_cover(&a, rect);
                    a.list.consumed();
                    a.set_program(CODE, program());
                    assert!(a.revisit(&state, &store));
                }
                let binding = &a.list.bindings[(cover_draw(&a).program - 1) as usize];
                assert_eq!(
                    binding
                        .samplers
                        .iter()
                        .map(|s| s.texture)
                        .collect::<Vec<_>>(),
                    [5, 7]
                );

                a.list.consumed();
                store.textures.remove(&HASH);
                assert_eq!(a.restore_unavailable(HASH), 1);
                assert!(a.revisit(&state, &store));
                assert_cover(&a, rect);
                a.list.consumed();
                pixels(&mut store, 255);
                assert!(a.revisit(&state, &store));
                assert_ne!(cover_draw(&a).program, BUILTIN_PROGRAM);
            }
        }
    }

    #[test]
    fn local_redraw_restores_the_cover_before_a_revisit() {
        for moved in [true, false] {
            let mut a = Applier::new(viewport());
            a.loading_placeholder = LoadingPlaceholder::None;
            a.set_program(CODE, program());
            tag(&mut a, COVER);
            let state = scene();
            let mut store = PayloadStore::default();
            store.textures.insert(
                GRAIN,
                payloads::texture_rgba8("RGBA8", 16, 16, &[255; 1024]).unwrap(),
            );
            pixels(&mut store, 255);
            a.apply(&state, &full_delta(&state), &store);
            assert_ne!(cover_draw(&a).program, BUILTIN_PROGRAM);
            a.list.consumed();
            store.textures.remove(&HASH);
            assert_eq!(a.restore_unavailable(HASH), 1);
            if moved {
                super::super::tests::loading_placeholder_tests::override_pose(&mut a, true, 1.);
                a.refresh_overrides(&state, &store);
            } else {
                a.refresh_tween_materials(&state, &store, &[40]);
            }
            assert_cover(&a, [0., 0., 64., 32.]);
        }
    }

    #[test]
    fn refused_shader_uses_the_control_rect_and_untagged_items_keep_their_policy() {
        let mut a = Applier::new(viewport());
        a.set_deferred_cover(true);
        let mut state = scene();
        let control = [2.0, 3.0, 17.0, 19.0];
        let cover = state.items.get_mut(&COVER).unwrap();
        cover.commands = Default::default();
        cover.custom_rect_rect = control;
        cover.self_modulate[3] = 0.5;
        a.set_program(
            CODE,
            ProgramEntry::Refused {
                reason: "test",
                detail: "test".into(),
            },
        );
        tag(&mut a, COVER);
        a.apply(&state, &full_delta(&state), &PayloadStore::default());
        assert_cover(&a, control);
        a.list.consumed();

        a.update_opaque_shader_items(&ItemMetaTable::default());
        a.apply(&state, &TxDelta::default(), &PayloadStore::default());
        assert_eq!(a.assembled_draws().len(), 1);
    }

    #[test]
    fn static_time_keeps_material_parameters_live_and_converts_rgba_entries_to_rgb() {
        let mut a = Applier::new(viewport());
        a.set_deferred_cover(true);
        tag(&mut a, COVER);
        a.policy.shader_time = ShaderTime::Pinned;
        a.set_program(CODE, program());
        let mut state = scene();
        state.shader_time = Some(1.0);
        let mut store = PayloadStore::default();
        pixels(&mut store, 255);
        let grain = store.textures[&HASH].clone();
        store.textures.insert(GRAIN, grain);
        a.apply(&state, &full_delta(&state), &store);
        let slot = (cover_draw(&a).program - 1) as usize;
        assert_eq!(
            a.list.bindings[slot].uniforms[0].value,
            UniformValue::Float(vec![1.0; 363])
        );
        let rgb = [
            1.0, 0.0, 0.5, 0.25, 0.75, 1.0, 0.5, 0.0, 1.0, 0.0, 0.25, 0.75,
        ];
        let mut palette = rgb.to_vec();
        palette.resize(24, 0.0);
        assert_eq!(
            a.list.bindings[slot].uniforms[1].value,
            UniformValue::Float(palette)
        );
        assert_eq!(
            a.list.bindings[slot].uniforms[2].value,
            UniformValue::Float(vec![0.5])
        );
        a.list.consumed();

        state.shader_time = Some(6.0);
        let material = state.materials.get_mut(&40).unwrap();
        let cells = ParamValue::Nested {
            components: 3,
            values: (0..363).map(|i| i as f64).collect(),
        };
        material.params[1].value = cells;
        a.apply(
            &state,
            &TxDelta {
                materials_upserted: vec![40],
                ..TxDelta::default()
            },
            &store,
        );
        assert_eq!(a.list.shader_time, 1.0);
        assert_eq!(cover_draw(&a).program, (slot + 1) as u32);
        let updated = (0..363).map(|i| i as f32).collect();
        assert_eq!(
            a.list.bindings[slot].uniforms[0].value,
            UniformValue::Float(updated)
        );
    }
}
