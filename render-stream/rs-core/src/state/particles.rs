//! Resolved particle emitters, emissions, and process material settings.

use super::{EntryStatus, Id, Origin};

// render-stream.md "Particles": an emitter's mode, draw order and transform alignment.
wire_enum!(ParticlesMode { D2 = "2d", D3 = "3d" });
wire_enum!(ParticlesDrawOrder {
    Index = "index",
    Lifetime = "lifetime",
    ReverseLifetime = "reverse_lifetime",
    ViewDepth = "view_depth",
});
wire_enum!(ParticlesTransformAlign {
    Disabled = "disabled",
    ZBillboard = "z_billboard",
    YToVelocity = "y_to_velocity",
    ZBillboardYToVelocity = "z_billboard_y_to_velocity",
});
// render-stream.md "Particles": `ParticleProcessMaterial`'s
// enums, in enum order (scene/resources/particle_process_material.h).
wire_enum!(EmissionShape {
    Point = "point",
    Sphere = "sphere",
    SphereSurface = "sphere_surface",
    Box = "box",
    Points = "points",
    DirectedPoints = "directed_points",
    Ring = "ring",
});
wire_enum!(ParticleFlag {
    AlignYToVelocity = "align_y_to_velocity",
    RotateY = "rotate_y",
    DisableZ = "disable_z",
    DampingAsFriction = "damping_as_friction",
});
wire_enum!(ProcessParam {
    InitialLinearVelocity = "initial_linear_velocity",
    AngularVelocity = "angular_velocity",
    OrbitVelocity = "orbit_velocity",
    LinearAccel = "linear_accel",
    RadialAccel = "radial_accel",
    TangentialAccel = "tangential_accel",
    Damping = "damping",
    Angle = "angle",
    Scale = "scale",
    HueVariation = "hue_variation",
    AnimSpeed = "anim_speed",
    AnimOffset = "anim_offset",
    TurbInfluenceOverLife = "turb_influence_over_life",
    TurbVelInfluence = "turb_vel_influence",
    TurbInitDisplacement = "turb_init_displacement",
    RadialVelocity = "radial_velocity",
    DirectionalVelocity = "directional_velocity",
    ScaleOverVelocity = "scale_over_velocity",
});
wire_enum!(SubEmitterMode {
    Disabled = "disabled",
    Constant = "constant",
    AtEnd = "at_end",
    AtCollision = "at_collision",
    AtStart = "at_start",
});
wire_enum!(CollisionMode { Disabled = "disabled", Rigid = "rigid", HideOnContact = "hide_on_contact" });

/// /12 (render-stream.md "Particles"): one resolved emitter. The JSON fields are the
/// host's last accepted `particles_*` values; `floats` is `None` exactly on `freed`.
#[derive(Clone, PartialEq, Debug)]
pub struct Particles {
    pub id: Id,
    /// `Created`, or `Adopted` for an emitter that existed before arm (PM7).
    pub origin: Origin,
    pub status: EntryStatus,
    /// The wire's particles reason spelling (`None` exactly when not `unsupported`).
    pub reason: Option<&'static str>,
    pub version: i64,
    pub mode: ParticlesMode,
    pub emitting: bool,
    pub amount: i64,
    pub one_shot: bool,
    pub fixed_fps: i64,
    pub interpolate: bool,
    pub fractional_delta: bool,
    pub local: bool,
    pub draw_order: ParticlesDrawOrder,
    pub transform_align: ParticlesTransformAlign,
    pub trails: bool,
    /// The length of the last `particles_set_trail_bind_poses` array.
    pub trail_poses: i64,
    pub seed: u32,
    /// Accepted `particles_restart` / `particles_emit` / `particles_request_process_time` calls
    /// since `particles_create`.
    pub restarts: i64,
    pub emits: i64,
    pub process_requests: i64,
    /// A material id, or none.
    pub process_material: Option<Id>,
    /// One slot per draw pass: the mesh id set for that pass, or none.
    pub draw_passes: Vec<Option<Id>>,
    pub subemitter: Option<Id>,
    pub floats: Option<ParticleFloats>,
}

/// /12: an emitter's floats (render-stream.md "Particles", offsets 0 to 31 + 12 x
/// `trail_poses`), in the resolved form's names. Transforms are `Transform3D` in memory order
/// (`basis.rows[0..2]`, then `origin`).
#[derive(Clone, PartialEq, Debug)]
pub struct ParticleFloats {
    pub amount_ratio: f32,
    pub lifetime: f32,
    pub pre_process_time: f32,
    pub explosiveness: f32,
    pub randomness: f32,
    pub speed_scale: f32,
    pub collision_base_size: f32,
    pub trail_length: f32,
    pub interp_to_end: f32,
    pub request_process_time: f32,
    pub custom_aabb: [f32; 6],
    pub emission_transform: [f32; 12],
    pub emitter_velocity: [f32; 3],
    pub trail_poses: Vec<[f32; 12]>,
}

/// an entry's float count, 31 + 12 x `trail_poses`.
pub fn particles_float_count(trail_poses: i64) -> u64 {
    31u64.saturating_add((trail_poses.max(0) as u64).saturating_mul(12))
}

/// the floats of one `particle_emits` element.
pub const PARTICLE_EMIT_FLOATS: u64 = 23;

impl ParticleFloats {
    /// From the entry's floats in wire order (`f` is at least `particles_float_count` long).
    pub fn from_wire(f: &[f32]) -> ParticleFloats {
        let arr = |at: usize| -> [f32; 12] {
            let mut a = [0f32; 12];
            a.copy_from_slice(&f[at..at + 12]);
            a
        };
        let mut aabb = [0f32; 6];
        aabb.copy_from_slice(&f[10..16]);
        let poses = (f.len().saturating_sub(31)) / 12;
        ParticleFloats {
            amount_ratio: f[0],
            lifetime: f[1],
            pre_process_time: f[2],
            explosiveness: f[3],
            randomness: f[4],
            speed_scale: f[5],
            collision_base_size: f[6],
            trail_length: f[7],
            interp_to_end: f[8],
            request_process_time: f[9],
            custom_aabb: aabb,
            emission_transform: arr(16),
            emitter_velocity: [f[28], f[29], f[30]],
            trail_poses: (0..poses).map(|k| arr(31 + 12 * k)).collect(),
        }
    }
    /// Bitwise equality (`particles-version`'s float half: "a float by bit pattern").
    pub fn bits_eq(&self, o: &ParticleFloats) -> bool {
        let b = |x: &[f32], y: &[f32]| {
            x.len() == y.len() && x.iter().zip(y).all(|(a, b)| a.to_bits() == b.to_bits())
        };
        let s = [
            self.amount_ratio,
            self.lifetime,
            self.pre_process_time,
            self.explosiveness,
            self.randomness,
            self.speed_scale,
            self.collision_base_size,
            self.trail_length,
            self.interp_to_end,
            self.request_process_time,
        ];
        let t = [
            o.amount_ratio,
            o.lifetime,
            o.pre_process_time,
            o.explosiveness,
            o.randomness,
            o.speed_scale,
            o.collision_base_size,
            o.trail_length,
            o.interp_to_end,
            o.request_process_time,
        ];
        b(&s, &t)
            && b(&self.custom_aabb, &o.custom_aabb)
            && b(&self.emission_transform, &o.emission_transform)
            && b(&self.emitter_velocity, &o.emitter_velocity)
            && self.trail_poses.len() == o.trail_poses.len()
            && self.trail_poses.iter().zip(&o.trail_poses).all(|(x, y)| b(x, y))
    }
}

/// /12 (render-stream.md "Particles"): one accepted `particles_emit` call of the
/// transaction just accepted ([`crate::validate::Validator::particle_emits`]).
#[derive(Clone, PartialEq, Debug)]
pub struct ParticleEmit {
    pub particles: Id,
    /// The emitter's `restarts` counter at the call.
    pub restarts: i64,
    /// `p_emit_flags` (`RS::ParticlesEmitFlags`, 0..31).
    pub flags: u32,
    /// `Transform3D` in memory order.
    pub transform: [f32; 12],
    pub velocity: [f32; 3],
    pub color: [f32; 4],
    pub custom: [f32; 4],
}

impl ParticleEmit {
    /// From the element's 23 floats in wire order.
    pub fn from_wire(particles: Id, restarts: i64, flags: u32, f: &[f32]) -> ParticleEmit {
        let mut transform = [0f32; 12];
        transform.copy_from_slice(&f[0..12]);
        ParticleEmit {
            particles,
            restarts,
            flags,
            transform,
            velocity: [f[12], f[13], f[14]],
            color: [f[15], f[16], f[17], f[18]],
            custom: [f[19], f[20], f[21], f[22]],
        }
    }
}

/// /12 (render-stream.md "Particles"):
/// `ParticleProcessMaterial::MaterialKey` spelled out. Lists hold the set bits in enum order.
#[derive(Clone, PartialEq, Debug)]
pub struct ProcessBuiltin {
    pub emission_shape: EmissionShape,
    pub particle_flags: Vec<ParticleFlag>,
    pub textures: Vec<ProcessParam>,
    pub color_ramp: bool,
    pub color_initial_ramp: bool,
    pub alpha_curve: bool,
    pub emission_curve: bool,
    pub velocity_limit_curve: bool,
    pub orbit_velocity_curve_xyz: bool,
    pub emission_color_texture: bool,
    pub sub_emitter: SubEmitterMode,
    pub attractor: bool,
    pub collision: CollisionMode,
    pub collision_scale: bool,
    pub turbulence: bool,
}
