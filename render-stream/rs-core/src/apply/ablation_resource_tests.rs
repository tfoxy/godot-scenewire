#[test]
fn cached_body_inputs_keep_their_storage_on_unchanged_frames() {
    let (s, a, store) = synthetic();
    let mut selector = Ablation::default();
    selector.classify_cached(&s, &full_delta(&s), &store, &a);
    let addresses = |selector: &Ablation| {
        let cache = selector.cache.as_ref().unwrap();
        (
            cache
                .shader_code
                .values()
                .next()
                .map(|v| v as *const _ as usize),
            cache
                .mesh_bodies
                .values()
                .next()
                .map(|v| v as *const _ as usize),
            cache
                .texture_bodies
                .values()
                .next()
                .map(|v| v as *const _ as usize),
        )
    };
    let before = addresses(&selector);
    assert!(before.0.is_some() && before.2.is_some());
    selector.classify_cached(&s, &TxDelta::default(), &store, &a);
    assert_eq!(
        before,
        addresses(&selector),
        "unchanged body inputs must keep their allocations"
    );
}

#[test]
fn resource_edges_follow_rebinding_removal_and_diffuse_cycles() {
    use super::{Resource as R, ResourceDependencies};
    let (mut s, _, _) = synthetic();
    let mut index = ResourceDependencies::default();
    // Repeated commands must share a reverse edge, including when the item is removed.
    s.items.get_mut(&1).unwrap().material = Some(1);
    s.items.get_mut(&1).unwrap().commands.list = vec![
        Command::Mesh {
            mesh: 42,
            tex: Some(5),
            transform: geom::IDENTITY,
            modulate: [1.0; 4],
        },
        Command::Mesh {
            mesh: 42,
            tex: Some(5),
            transform: geom::IDENTITY,
            modulate: [1.0; 4],
        },
        Command::Multimesh {
            multimesh: 8,
            tex: None,
        },
        Command::Particles {
            particles: 9,
            tex: None,
        },
    ];
    index.item(&s, 1);
    index.resource(R::Material(1), Some(R::Shader(2)));
    index.resource(R::Multimesh(8), Some(R::Mesh(41)));
    index.resource(R::Particles(9), Some(R::Mesh(41)));
    index.resource(R::Texture(5), Some(R::Texture(50)));
    index.resource(R::Texture(50), Some(R::Texture(51)));
    index.resource(R::Texture(51), Some(R::Texture(50)));
    for root in [
        R::Canvas(1),
        R::Shader(2),
        R::Material(1),
        R::Mesh(41),
        R::Mesh(42),
        R::Texture(50),
        R::Particles(9),
        R::Multimesh(8),
    ] {
        assert_eq!(index.affected([root]).1, BTreeSet::from([1]), "{root:?}");
    }
    index.resource(R::Material(1), Some(R::Shader(3)));
    index.resource(R::Multimesh(8), Some(R::Mesh(43)));
    index.resource(R::Particles(9), None);
    index.resource(R::Texture(5), Some(R::Texture(52)));
    for root in [R::Shader(2), R::Mesh(41), R::Texture(50)] {
        assert!(index.affected([root]).1.is_empty(), "stale edge: {root:?}");
    }
    for root in [R::Shader(3), R::Mesh(43), R::Texture(52)] {
        assert_eq!(index.affected([root]).1, BTreeSet::from([1]));
    }
    s.items.remove(&1);
    index.item(&s, 1);
    assert!(index.item_users.is_empty());
    assert!(index.item_inputs.is_empty());
}

#[test]
fn cached_diffuse_changes_match_fresh_after_rebind_remove_and_full() {
    let (mut s, a, store) = synthetic();
    for id in [50, 51] {
        let mut texture = s.textures[&5].clone();
        texture.id = id;
        texture.kind = TextureKind::Canvas;
        texture.hash = None;
        texture.canvas = Some(CanvasTexture {
            diffuse: Some(5),
            filter: Filter::Default,
            repeat: Repeat::Default,
            maps: None,
        });
        s.textures.insert(id, texture);
    }
    s.items.get_mut(&9).unwrap().commands.list = vec![Command::TextureRect {
        tex: Some(50),
        tile: false,
        transpose: false,
        rect: [0.0, 0.0, 64.0, 32.0],
        modulate: [1.0; 4],
    }];
    let mut selector = Ablation::default();
    assert_cache_matches_fresh(&mut selector, &s, &full_delta(&s), &store, &a);
    for step in 0..7 {
        let delta = match step {
            0 => {
                s.textures.get_mut(&5).unwrap().status = EntryStatus::Unsupported;
                TxDelta {
                    textures_upserted: vec![5],
                    ..TxDelta::default()
                }
            }
            1 => {
                s.textures
                    .get_mut(&50)
                    .unwrap()
                    .canvas
                    .as_mut()
                    .unwrap()
                    .diffuse = Some(51);
                TxDelta {
                    textures_upserted: vec![50],
                    ..TxDelta::default()
                }
            }
            2 => {
                s.textures
                    .get_mut(&51)
                    .unwrap()
                    .canvas
                    .as_mut()
                    .unwrap()
                    .diffuse = Some(50);
                TxDelta {
                    textures_upserted: vec![51],
                    ..TxDelta::default()
                }
            }
            3 => {
                s.textures.remove(&51);
                TxDelta {
                    textures_removed: vec![51],
                    ..TxDelta::default()
                }
            }
            4 => {
                s.textures
                    .get_mut(&50)
                    .unwrap()
                    .canvas
                    .as_mut()
                    .unwrap()
                    .diffuse = Some(5);
                TxDelta {
                    textures_upserted: vec![50],
                    ..TxDelta::default()
                }
            }
            5 => {
                s.textures.get_mut(&5).unwrap().status = EntryStatus::Ok;
                TxDelta {
                    textures_upserted: vec![5],
                    ..TxDelta::default()
                }
            }
            _ => {
                s.items.remove(&9);
                s.canvases.get_mut(&1).unwrap().items.retain(|id| *id != 9);
                // Resolved full deltas include ids removed from the previous state.
                let mut delta = full_delta(&s);
                delta.items_removed.push(9);
                delta
            }
        };
        assert_cache_matches_fresh(&mut selector, &s, &delta, &store, &a);
    }
}

#[test]
fn cached_mesh_presence_and_rebound_hash_match_fresh() {
    let (mut s, a, mut store) = clipped_multimesh();
    let mut selector = Ablation::default();
    assert_cache_matches_fresh(&mut selector, &s, &full_delta(&s), &store, &a);
    let hash = s.meshes[&1].surfaces[0].hash.unwrap();
    let body = store.meshes.remove(&hash).unwrap();
    assert_cache_matches_fresh(&mut selector, &s, &TxDelta::default(), &store, &a);
    store.meshes.insert(hash, body.clone());
    assert_cache_matches_fresh(&mut selector, &s, &TxDelta::default(), &store, &a);
    let rebound = Hash([43; 32]);
    store.meshes.insert(rebound, body);
    s.meshes.get_mut(&1).unwrap().surfaces[0].hash = Some(rebound);
    assert_cache_matches_fresh(
        &mut selector,
        &s,
        &TxDelta {
            meshes_upserted: vec![1],
            ..TxDelta::default()
        },
        &store,
        &a,
    );
    s.meshes.remove(&1);
    assert_cache_matches_fresh(
        &mut selector,
        &s,
        &TxDelta {
            meshes_removed: vec![1],
            ..TxDelta::default()
        },
        &store,
        &a,
    );
}
