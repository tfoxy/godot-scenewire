//! Static GPU playback uses the renderer's own preprocess pass. Keep all comparisons
//! against the wire entry, including the settings replaced while the emitter is held.

use super::*;

fn static_warm_seconds(one_shot: bool, f: &ParticleFloats) -> f32 {
    if f.pre_process_time > 0.0 {
        f.pre_process_time.min(2.0 * f.lifetime)
    } else if one_shot {
        0.4 * f.lifetime
    } else {
        f.lifetime
    }
}

fn one_shot_burst_seconds(f: &ParticleFloats) -> f64 {
    f64::from(f.lifetime) * (2.0 - f64::from(f.explosiveness))
}

fn static_one_shot_expired(e: &Particles, f: &ParticleFloats, elapsed: f64) -> bool {
    e.one_shot && e.emitting && elapsed >= one_shot_burst_seconds(f)
}

pub(super) struct Timing {
    pub preprocess: f32,
    pub speed: f32,
    pub fixed_fps: i64,
}

pub(super) fn timing(e: &Particles, f: &ParticleFloats, frozen: bool) -> Timing {
    if !frozen {
        return Timing {
            preprocess: f.pre_process_time,
            speed: f.speed_scale,
            fixed_fps: e.fixed_fps,
        };
    }
    // Variable-rate shaders still run at zero delta. Use Godot's preprocess step,
    // including RD's trail history rate, to suppress those passes on both renderers.
    let fixed_fps = match e.fixed_fps {
        0 if e.trails && f.trail_poses.len() > 1 => 60,
        0 => 30,
        rate => rate,
    };
    Timing {
        // GLES3 skips even the clear pass when the remaining time is <= 1e-5.
        preprocess: static_warm_seconds(e.one_shot, f).max(2e-5),
        speed: 0.0,
        fixed_fps,
    }
}

// Match the simulation inputs in the web receiver's sameStaticShape. Motion affects
// future spawns only. Version bumps, emits and process requests are not settings.
fn same_static_shape(a: &Particles, b: &Particles) -> bool {
    let (Some(x), Some(y)) = (&a.floats, &b.floats) else {
        return false;
    };
    a.emitting == b.emitting
        && a.amount == b.amount
        && a.one_shot == b.one_shot
        && a.fixed_fps == b.fixed_fps
        && a.interpolate == b.interpolate
        && a.fractional_delta == b.fractional_delta
        && a.local == b.local
        && a.draw_order == b.draw_order
        && a.trails == b.trails
        && a.seed == b.seed
        && a.restarts == b.restarts
        && a.process_material == b.process_material
        && x.amount_ratio == y.amount_ratio
        && x.lifetime == y.lifetime
        && x.pre_process_time == y.pre_process_time
        && x.explosiveness == y.explosiveness
        && x.randomness == y.randomness
        && x.speed_scale == y.speed_scale
        && x.interp_to_end == y.interp_to_end
}

// As in the web material description, a late shader or curve can change the
// simulation even when both the emitter and the material keep their version.
#[derive(Debug, PartialEq)]
pub(super) struct MaterialKey {
    version: i64,
    shader_version: Option<i64>,
    shader_ready: bool,
    curves: usize,
}

impl Planner {
    pub(super) fn particle_material_key(
        &self,
        st: &ResolvedState,
        e: &Particles,
    ) -> Option<MaterialKey> {
        if !self.static_particles {
            return None;
        }
        let id = e.process_material?;
        let mat = st.materials.get(&id)?;
        let native = self.materials.get(&id)?;
        Some(MaterialKey {
            version: mat.version,
            shader_version: mat
                .shader
                .and_then(|s| st.shaders.get(&s))
                .map(|s| s.version),
            shader_ready: native.shader.is_some(),
            curves: mat
                .params
                .iter()
                .filter(|param| match param.value {
                    ParamValue::Tex(t) => self
                        .textures
                        .get(&t)
                        .is_some_and(|tex| tex.height <= 4 && tex.hash.is_some()),
                    _ => false,
                })
                .count(),
        })
    }
}

/// The burst window belongs to the wire emitter, even while it has no drawable shader.
#[derive(Debug, Default)]
pub(super) struct BurstClock {
    first_emitting: Option<f64>,
    restarts: i64,
}

impl BurstClock {
    pub(super) fn observe(&mut self, e: &Particles, now: f64) {
        if !e.emitting {
            self.first_emitting = None;
        } else if self.first_emitting.is_none() || self.restarts != e.restarts {
            self.first_emitting = Some(now);
        }
        self.restarts = e.restarts;
    }

    pub(super) fn elapsed(&self, now: f64) -> Option<f64> {
        self.first_emitting.map(|start| now - start)
    }
}

#[derive(Debug, Default)]
pub(super) struct Playback {
    pub frozen: bool,
    pub expired: bool,
    material: Option<MaterialKey>,
}

impl Playback {
    /// Return whether the mode or configuration calls for a fresh simulation.
    pub(super) fn update(
        &mut self,
        last: Option<&Particles>,
        e: &Particles,
        f: &ParticleFloats,
        material: Option<MaterialKey>,
        frozen: bool,
        elapsed: Option<f64>,
    ) -> bool {
        self.expired = frozen && elapsed.is_some_and(|age| static_one_shot_expired(e, f, age));
        let restart = self.frozen != frozen
            || (frozen
                && (self.material != material || last.is_none_or(|l| !same_static_shape(l, e))));
        self.frozen = frozen;
        self.material = material;
        restart
    }
}

#[test]
fn static_particles_warm_times() {
    let mut f = super::tests::emitter().floats.unwrap();
    f.lifetime = 10.0;
    for (one_shot, preprocess, expected) in [
        (false, 0.0, 10.0),
        (true, 0.0, 4.0),
        (true, -1.0, 4.0),
        (false, 3.0, 3.0),
        (true, 100.0, 20.0),
        (false, 100.0, 20.0),
    ] {
        f.pre_process_time = preprocess;
        assert_eq!(static_warm_seconds(one_shot, &f), expected);
    }
}
