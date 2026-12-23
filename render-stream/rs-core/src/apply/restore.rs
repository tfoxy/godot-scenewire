//! Rebuild a picture on a smaller context without borrowing geometry from a later transaction.
use super::{geom, Applier, DrawList, PayloadStore, Viewport};
use gsw_canvas_draw_list::{UniformValue, DRAW_SCISSOR};

impl Viewport {
    /// Fit the requested backing directly from presentation coordinates. Reusing a previously
    /// rounded raster here can lose another pixel each time the limit changes.
    pub fn limited_backing(self, scale: f64, limit: u32) -> Self {
        let side = self.width.max(self.height);
        if limit != 0 && side > limit {
            self.backing(scale.min(f64::from(limit) / f64::from(side)))
        } else {
            self.backing(scale)
        }
    }

    /// Scale the root raster and its canvas transform, preserving presentation coordinates.
    pub fn backing(self, scale: f64) -> Self {
        let mut viewport = self;
        // Keep the default viewport bit for bit, including signed zeroes in its transform.
        if scale == 1.0 {
            return viewport;
        }
        let scale = scale as f32;
        let width = ((viewport.width as f32 * scale).floor() as u32).max(1);
        let height = ((viewport.height as f32 * scale).floor() as u32).max(1);
        let xf = [
            width as f32 / viewport.width as f32,
            0.0,
            0.0,
            height as f32 / viewport.height as f32,
            0.0,
            0.0,
        ];
        viewport.global_xform = geom::mul(&xf, &viewport.global_xform);
        viewport.width = width;
        viewport.height = height;
        viewport
    }
}

pub(super) fn smaller(limit: u32, previous: u32) -> bool {
    limit != 0 && (previous == 0 || limit < previous)
}

impl Applier {
    /// Restore only the applied picture. A resized root needs its presentation overrides
    /// rescaled by the caller before the guarded reapply. A prepared transaction keeps
    /// ownership of its provisions and merged delta until the normal apply.
    pub fn restore_for_executor(
        &mut self,
        payloads: &PayloadStore,
        limit: u32,
        backing: Option<(Viewport, f64)>,
    ) -> bool {
        if smaller(limit, self.max_texture_side) {
            self.max_texture_side = limit;
        }
        let limit = self.max_texture_side;
        let side = self.viewport.width.max(self.viewport.height);
        let resize = limit != 0 && side > limit;
        if resize {
            let (presentation, scale) = backing.unwrap_or((self.viewport, 1.0));
            let next = presentation.limited_backing(scale, limit);
            self.cover_unswap();
            if self.prepared {
                let scale = resize_picture(&mut self.list, [next.width, next.height]);
                // Picking still visits the applied records until the prepared frame can draw.
                for record in self.items.values_mut() {
                    scale_xy(&mut record.draw_xform, scale);
                    scale_xy(&mut record.final_xform, scale);
                    if let Some(rect) = &mut record.scissor {
                        scale_xy(rect, scale);
                    }
                }
                for attach in &mut self.attach {
                    if let Some(rect) = &mut attach.scissor {
                        resize_rect(rect, scale);
                    }
                }
            }
            self.set_viewport(next);
        }
        if smaller(limit, self.cover.texture_limit) {
            self.opacity_changed();
        }
        self.context_restored(payloads);
        resize
    }
}

fn scale_xy(values: &mut [f32], scale: [f32; 2]) {
    for (i, value) in values.iter_mut().enumerate() {
        *value *= scale[i % 2];
    }
}

fn resize_rect(rect: &mut [i32; 4], scale: [f32; 2]) {
    for i in 0..2 {
        let start = (rect[i] as f32 * scale[i]).floor() as i32;
        if rect[i + 2] > 0 {
            let end = ((rect[i] + rect[i + 2]) as f32 * scale[i]).ceil() as i32;
            rect[i + 2] = end - start;
        }
        rect[i] = start;
    }
}

/// The vertices and instance transforms are local. Only the final rows, canvas matrices
/// and pixel-space clip/copy rectangles depend on the backing size.
pub(super) fn resize_picture(list: &mut DrawList, [w, h]: [u32; 2]) -> [f32; 2] {
    let target = &mut list.target;
    if [target.width, target.height] == [w, h] {
        return [1.; 2];
    }
    let scale = [
        w as f32 / target.width as f32,
        h as f32 / target.height as f32,
    ];
    target.width = w;
    target.height = h;
    for row in &mut list.items {
        scale_xy(&mut row.xform, scale);
    }
    for binding in &mut list.bindings {
        for u in &mut binding.uniforms {
            let UniformValue::Float(m) = &mut u.value else {
                continue;
            };
            match &*u.name {
                "gsw_canvas_matrix" => {
                    for column in m.chunks_exact_mut(4) {
                        column[0] *= scale[0];
                        column[1] *= scale[1];
                    }
                }
                "gsw_canvas_inverse" => {
                    for (column, s) in m.chunks_exact_mut(4).zip(scale) {
                        for v in column {
                            *v /= s;
                        }
                    }
                }
                _ => {}
            }
        }
    }
    for draw in &mut list.draws {
        if draw.flags & DRAW_SCISSOR != 0 {
            resize_rect(&mut draw.scissor, scale);
        }
    }
    for op in &mut list.screen_ops {
        resize_rect(&mut op.region, scale);
    }
    scale
}
