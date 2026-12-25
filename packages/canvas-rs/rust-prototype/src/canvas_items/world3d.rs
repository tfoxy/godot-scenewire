//! `world3d`: the input of the executor's world pass, its checks and its matrix arithmetic. This
//! half builds on the host too, so it is tested there; the WebGL2 half is `world3d_gl.rs`.
//!
//! A world is unlit triangle meshes seen by one centred perspective camera that looks down its
//! local -Z with +Y up. Depth is opaque, a front face is clockwise seen from the front and back
//! faces are culled, texture V runs down from the top row, sampling is nearest and clamped, and
//! colours and texels are encoded sRGB values, multiplied and written as they are. The pass clears
//! its own picture to opaque black, so that picture replaces the root's 2D clear.

/// How far a camera basis may be from orthonormal with determinant +1.
const RIGID_TOLERANCE: f64 = 1e-4;

/// A point `p` of the posed thing is at `basis * p + origin` (`basis` as rows).
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Pose {
    pub basis: [[f32; 3]; 3],
    pub origin: [f32; 3],
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Camera {
    /// Rigid: the view is its transpose.
    pub pose: Pose,
    /// Vertical; the horizontal one follows the target's aspect.
    pub fov_degrees: f32,
    pub near: f32,
    pub far: f32,
}

/// One object as the caller wants it shown. To leave an object out, do not list it; to show it in
/// its plain colour, give no texture and no cutout.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Object {
    pub pose: Pose,
    /// A handle from `create_world_mesh`.
    pub mesh: u32,
    /// In `[0, 1]`; multiplies the texel.
    pub color: [f32; 3],
    /// A handle from `create_world_texture`.
    pub texture: Option<u32>,
    /// Drop texels whose alpha is below 0.5; needs a texture.
    pub cutout: bool,
}

#[derive(Clone, Debug, PartialEq)]
pub struct World {
    pub camera: Camera,
    pub objects: Vec<Object>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum WorldError {
    Camera(&'static str),
    Object(usize, &'static str),
    UnknownMesh(u32),
    UnknownTexture(u32),
    Mesh(&'static str),
    Texture(&'static str),
}

impl std::fmt::Display for WorldError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Self::Camera(what) => write!(f, "world camera: {what}"),
            Self::Object(index, what) => write!(f, "world object {index}: {what}"),
            Self::UnknownMesh(handle) => write!(f, "world: unknown mesh {handle}"),
            Self::UnknownTexture(handle) => write!(f, "world: unknown texture {handle}"),
            Self::Mesh(what) => write!(f, "world mesh: {what}"),
            Self::Texture(what) => write!(f, "world texture: {what}"),
        }
    }
}

fn finite(pose: &Pose) -> bool {
    let mut values = pose.basis.iter().flatten().chain(&pose.origin);
    values.all(|v| v.is_finite())
}

fn rigid(pose: &Pose) -> bool {
    let [x, y, z] = pose.basis.map(|row| row.map(f64::from));
    let dot = |a: [f64; 3], b: [f64; 3]| a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    let orthonormal = [x, y, z].iter().enumerate().all(|(i, a)| {
        [x, y, z]
            .iter()
            .enumerate()
            .all(|(j, b)| (dot(*a, *b) - f64::from(u8::from(i == j))).abs() <= RIGID_TOLERANCE)
    });
    let determinant = dot(
        x,
        [
            y[1] * z[2] - y[2] * z[1],
            y[2] * z[0] - y[0] * z[2],
            y[0] * z[1] - y[1] * z[0],
        ],
    );
    orthonormal && (determinant - 1.0).abs() <= RIGID_TOLERANCE
}

impl World {
    /// Everything that can be refused before a graphics call. `has_mesh` and `has_texture` say
    /// which handles are live.
    pub fn check(
        &self,
        has_mesh: impl Fn(u32) -> bool,
        has_texture: impl Fn(u32) -> bool,
    ) -> Result<(), WorldError> {
        let Camera {
            pose,
            fov_degrees,
            near,
            far,
        } = self.camera;
        if !finite(&pose) || !rigid(&pose) {
            return Err(WorldError::Camera("the pose is not rigid"));
        }
        if !(fov_degrees > 0.0 && fov_degrees < 180.0) {
            return Err(WorldError::Camera("the field of view is not in (0, 180)"));
        }
        if !(near > 0.0 && far > near && far.is_finite()) {
            return Err(WorldError::Camera("needs 0 < near < far"));
        }
        for (index, object) in self.objects.iter().enumerate() {
            let refuse = |what| Err(WorldError::Object(index, what));
            if !finite(&object.pose) {
                return refuse("the pose is not finite");
            }
            if !object.color.iter().all(|c| (0.0..=1.0).contains(c)) {
                return refuse("a colour is not in [0, 1]");
            }
            if object.cutout && object.texture.is_none() {
                return refuse("a cutout needs a texture");
            }
            if !has_mesh(object.mesh) {
                return Err(WorldError::UnknownMesh(object.mesh));
            }
            if let Some(texture) = object.texture.filter(|&t| !has_texture(t)) {
                return Err(WorldError::UnknownTexture(texture));
            }
        }
        Ok(())
    }
}

/// A triangle list: `positions` as XYZ triples, `uvs` as one pair per vertex, `indices` into them.
pub fn check_mesh(positions: &[f32], uvs: &[f32], indices: &[u32]) -> Result<(), WorldError> {
    let vertices = positions.len() / 3;
    if vertices == 0 || positions.len() % 3 != 0 || uvs.len() != vertices * 2 {
        return Err(WorldError::Mesh("needs XYZ and UV for every vertex"));
    }
    if !positions.iter().chain(uvs).all(|v| v.is_finite()) {
        return Err(WorldError::Mesh("a value is not finite"));
    }
    if indices.is_empty() || indices.len() % 3 != 0 {
        return Err(WorldError::Mesh("the indices are not a triangle list"));
    }
    if indices.iter().any(|&i| i as usize >= vertices) {
        return Err(WorldError::Mesh("an index is out of range"));
    }
    Ok(())
}

/// Straight RGBA8, rows from the top.
pub fn check_texture(
    width: u32,
    height: u32,
    rgba: &[u8],
    max_side: u32,
) -> Result<(), WorldError> {
    if width == 0 || height == 0 || width > max_side || height > max_side {
        return Err(WorldError::Texture("the size is not supported"));
    }
    if rgba.len() as u64 != u64::from(width) * u64::from(height) * 4 {
        return Err(WorldError::Texture("the bytes do not match the size"));
    }
    Ok(())
}

/// `[a, b, near, far]` for the shader's clip Z, `a - b * w`, where clip W is the view distance `w`.
/// A Z row in the matrix would round with the pose, away from W. From `near` to `far` the shader
/// clamps Z to the clip volume. Depth is reversed (near is 1, far is -1), so the pass shares the 2D
/// executor's `GREATER` test and clear depth 0; its depth range keeps a surface on the far plane in
/// front of that clear depth.
///
/// All of this is 32-bit arithmetic, and the planes are only as exact as its rounding. With near
/// 0.1 and far 20 a surface exactly on far is drawn, and far cuts less than 0.0001 late. In rare
/// poses a surface exactly on near is left out, because W rounds to in front of it. Other ranges
/// have further limits:
/// - Far cuts slightly late, later the larger far / near is, and at extreme ratios not at all.
/// - A surface exactly on far can vanish in rare poses when far is only 2 to 3 times near.
/// - Front and back can swap when near and far are almost equal.
///
/// Whoever allows another range must first cut far by its own distance, not by the rounded clip Z.
pub fn clip_depth(camera: &Camera) -> [f32; 4] {
    let (near, far) = (f64::from(camera.near), f64::from(camera.far));
    let [a, b] = [2.0 * far * near, far + near].map(|v| (v / (far - near)) as f32);
    [a, b, camera.near, camera.far]
}

/// The column-major matrix from an object's local space to clip space, for a target of `aspect`
/// (width over height). Its Z row is zero: see [`clip_depth`].
pub fn clip_from_local(camera: &Camera, aspect: f32, object: &Pose) -> [f32; 16] {
    let eye = camera.pose.basis.map(|row| row.map(f64::from));
    let model = object.basis.map(|row| row.map(f64::from));
    let offset: [f64; 3] =
        std::array::from_fn(|r| f64::from(object.origin[r]) - f64::from(camera.pose.origin[r]));
    // view = transpose(eye) * (model * p + offset), as three rows of four.
    let view: [[f64; 4]; 3] = std::array::from_fn(|r| {
        std::array::from_fn(|c| {
            (0..3)
                .map(|k| eye[k][r] * if c < 3 { model[k][c] } else { offset[k] })
                .sum()
        })
    });
    let focal = 1.0 / (f64::from(camera.fov_degrees).to_radians() / 2.0).tan();
    let rows: [[f64; 4]; 4] = [
        view[0].map(|v| v * focal / f64::from(aspect)),
        view[1].map(|v| v * focal),
        [0.0; 4],
        view[2].map(|v| -v),
    ];
    std::array::from_fn(|i| rows[i % 4][i / 4] as f32)
}

#[cfg(test)]
mod tests {
    use super::*;

    const UPRIGHT: Pose = Pose {
        basis: [[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]],
        origin: [0.0; 3],
    };
    /// A quarter turn about Y: local -Z is global -X.
    const LEFT: [[f32; 3]; 3] = [[0.0, 0.0, 1.0], [0.0, 1.0, 0.0], [-1.0, 0.0, 0.0]];
    const CAMERA: Camera = Camera {
        pose: UPRIGHT,
        fov_degrees: 90.0,
        near: 1.0,
        far: 9.0,
    };

    fn ndc(camera: &Camera, object: &Pose, p: [f32; 3]) -> [f32; 3] {
        let m = clip_from_local(camera, 2.0, object);
        let clip: [f32; 4] =
            std::array::from_fn(|r| m[r] * p[0] + m[4 + r] * p[1] + m[8 + r] * p[2] + m[12 + r]);
        let ([a, b, near, far], w) = (clip_depth(camera), clip[3]);
        let z = a - b * w;
        let z = if w >= near && w <= far { z.clamp(-w, w) } else { z };
        [clip[0], clip[1], z].map(|v| v / w)
    }

    fn near(a: [f32; 3], b: [f32; 3]) {
        assert!((0..3).all(|i| (a[i] - b[i]).abs() < 1e-5), "{a:?} {b:?}");
    }

    #[test]
    fn camera_looks_down_minus_z_and_depth_is_reversed() {
        // At 90 degrees and aspect 2 the edges at depth d are x = ±2d and y = ±d.
        near(ndc(&CAMERA, &UPRIGHT, [2.0, 1.0, -1.0]), [1.0, 1.0, 1.0]);
        near(ndc(&CAMERA, &UPRIGHT, [-18.0, -9.0, -9.0]), [-1.0; 3]);
        let [closer, farther] = [-2.0, -3.0].map(|z| ndc(&CAMERA, &UPRIGHT, [0.0, 0.0, z])[2]);
        assert!(closer > farther);
        // With exact view distances, a surface on the near or far plane is inside the clip volume.
        for (z, depth) in (0..1024).map(|i| (i as f32 / 128.0, [CAMERA.near, CAMERA.far][i % 2])) {
            let origin = [0.0, 0.0, -depth - z];
            assert!(ndc(&CAMERA, &Pose { origin, ..UPRIGHT }, [0.0, 0.0, z])[2].abs() <= 1.0);
        }
        // One just beyond far is outside it.
        let camera = Camera { near: 0.1, far: 20.0, ..CAMERA };
        assert!(ndc(&camera, &UPRIGHT, [0.0, 0.0, -20.0005])[2] < -1.0);
    }

    #[test]
    fn poses_are_row_major_and_the_view_inverts_the_camera() {
        // The camera at x = 1 looks down global -X. The object, a quarter turn about Z (local
        // +X is global +Y), is 2 in front of it.
        let pose = Pose { basis: LEFT, origin: [1.0, 0.0, 0.0] };
        let camera = Camera { pose, ..CAMERA };
        let object = Pose {
            basis: [[0.0, -1.0, 0.0], [1.0, 0.0, 0.0], [0.0, 0.0, 1.0]],
            origin: [-1.0, 0.0, 0.0],
        };
        for (local, expected) in [([0.0; 3], [0.0, 0.0]), ([1.0, 0.0, 0.0], [0.0, 0.5])] {
            let [x, y, _] = ndc(&camera, &object, local);
            near([x, y, 0.0], [expected[0], expected[1], 0.0]);
        }
    }

    #[test]
    fn check_refuses_bad_cameras_objects_and_handles() {
        type Change = fn(&mut World);
        // The start of each refusal's message.
        let cases: [(Change, &str); 12] = [
            (|_| {}, "ok"),
            (|w| w.camera.pose.basis = LEFT, "ok"),
            (|w| w.camera.pose.basis[0][0] = 2.0, "world camera"),
            (|w| w.camera.pose.basis[0][0] = -1.0, "world camera"),
            (|w| w.camera.pose.origin[1] = f32::NAN, "world camera"),
            (|w| w.camera.fov_degrees = 180.0, "world camera"),
            (|w| w.camera.far = w.camera.near, "world camera"),
            (|w| w.objects[0].pose.origin[0] = f32::INFINITY, "world object 0"),
            (|w| w.objects[0].color[2] = 1.1, "world object 0"),
            (|w| w.objects[0].texture = None, "world object 0"),
            (|w| w.objects[0].mesh = 2, "world: unknown mesh 2"),
            (|w| w.objects[0].texture = Some(1), "world: unknown texture 1"),
        ];
        for (change, refusal) in cases {
            let mut world = World {
                camera: CAMERA,
                objects: vec![Object {
                    pose: UPRIGHT,
                    mesh: 1,
                    color: [1.0, 0.5, 0.0],
                    texture: Some(2),
                    cutout: true,
                }],
            };
            change(&mut world);
            let checked = world.check(|mesh| mesh == 1, |texture| texture == 2);
            let got = checked.map_or_else(|e| e.to_string(), |()| "ok".into());
            assert!(got.starts_with(refusal), "{got}, not {refusal}");
        }
    }

    #[test]
    fn check_refuses_bad_bodies() {
        let (p, uv) = ([0.0; 9], [0.0; 6]);
        assert_eq!(check_mesh(&p, &uv, &[0, 1, 2]), Ok(()));
        assert_eq!(check_texture(2, 1, &[0; 8], 2), Ok(()));
        let refused = [
            check_mesh(&p[..8], &uv, &[0, 1, 2]),
            check_mesh(&p, &uv[..4], &[0, 1, 2]),
            check_mesh(&p, &[f32::NAN; 6], &[0, 1, 2]),
            check_mesh(&p, &uv, &[0, 1]),
            check_mesh(&p, &uv, &[0, 1, 3]),
            check_texture(2, 1, &[0; 7], 2),
            check_texture(3, 1, &[0; 12], 2),
            check_texture(0, 1, &[], 2),
        ];
        assert!(refused.iter().all(Result::is_err), "{refused:?}");
    }
}
