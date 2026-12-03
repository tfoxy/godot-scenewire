//! Production cached-subtree registration shared by the two replay commands.

use super::Args;
use render_stream_core::{apply::Applier, state::Id, wire::Error};
use serde_json::{json, Value};

pub(super) fn parse(args: &Args) -> Result<Vec<Id>, Error> {
    let Some(value) = args.get("static-root") else {
        return Ok(Vec::new());
    };
    if args.get("ablate").is_some_and(|s| !s.is_empty())
        || args.get("overrides").is_some_and(|s| s != "off")
    {
        return Err(Error::new(
            "static-root",
            "cannot combine --static-root with another override driver",
        ));
    }
    let mut roots = Vec::new();
    for id in value.split(',') {
        let root = id
            .trim()
            .parse::<Id>()
            .map_err(|_| Error::new("static-root", "expected comma-separated u32 item ids"))?;
        if roots.contains(&root) {
            return Err(Error::new(
                "static-root",
                format!("item {root} is listed twice"),
            ));
        }
        roots.push(root);
    }
    Ok(roots)
}

pub(super) fn register(a: &mut Applier, roots: &[Id]) -> Result<(), Error> {
    if roots.is_empty() {
        return Ok(());
    }
    let mut values =
        Vec::with_capacity(roots.len() * render_stream_core::apply::overrides::OVERRIDE_FLOATS);
    for _ in roots {
        values.extend_from_slice(&[
            1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
        ]);
    }
    a.set_overrides(roots, &values)
        .map_err(|e| Error::new("override-table", e))
}

pub(super) fn report(a: &Applier, roots: &[Id]) -> Value {
    let totals = a.static_cache.totals();
    json!({
        "roots": roots.iter().map(|&root| {
            a.static_cache.stats(root).map_or_else(|| json!({"root": root, "state": "released"}), |s| {
                json!({"root": root, "state": s.state.as_str(),
                    "reason": s.reason.map(|r| r.as_str()), "bakes": s.bakes,
                    "last_invalidation": s.last_invalidation.map(|i| json!({
                        "frame": i.frame, "reason": format!("{:?}", i.reason)
                    }))})
            })
        }).collect::<Vec<_>>(),
        "totals": {"registrations": totals.registrations, "releases": totals.releases,
            "bakes": totals.bakes, "invalidations": totals.invalidations,
            "live_fallbacks": totals.live_fallbacks, "target_texels": totals.target_texels.to_string()}
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use render_stream_core::apply::{geom, Viewport};

    #[test]
    fn static_root_registration_is_production_cached_override() {
        let args = Args::parse(&["--static-root".into(), "7,42".into()]).unwrap();
        let roots = parse(&args).unwrap();
        assert_eq!(roots, [7, 42]);
        let mut a = Applier::new(Viewport {
            width: 32,
            height: 32,
            clear: [0.; 4],
            global_xform: geom::IDENTITY,
            cull_mask: 1,
            format: gsw_canvas_draw_list::Format::Rgb10A2,
        });
        register(&mut a, &roots).unwrap();
        assert_eq!(a.overrides().count(), 2);
        assert!(a.overrides().all(|(_, o)| o.cached
            && o.frozen
            && o.visible
            && o.xform == geom::IDENTITY
            && o.modulate == [1.; 4]));
        assert_eq!(report(&a, &roots)["totals"]["registrations"], 2);
    }

    #[test]
    fn static_root_rejects_malformed_or_competing_override_drivers() {
        assert!(parse(&Args::parse(&[]).unwrap()).unwrap().is_empty());
        for ids in ["", "1,", "a", "-1", "4294967296", "1,1"] {
            assert!(
                parse(&Args::parse(&["--static-root".into(), ids.into()]).unwrap()).is_err(),
                "{ids}"
            );
        }
        for (name, value) in [("ablate", "drop:text"), ("overrides", "synthetic")] {
            let args = Args::parse(&[
                "--static-root".into(),
                "1".into(),
                format!("--{name}"),
                value.into(),
            ])
            .unwrap();
            assert!(parse(&args).is_err());
        }
    }
}
