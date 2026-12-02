//! Off-frame-path cached-subtree diagnostics, shared in shape with rs-core-check.
use render_stream_core::apply::Applier;

pub(super) fn json(applier: Option<&Applier>) -> String {
    let Some(a) = applier else {
        return "{\"roots\":[],\"totals\":{\"registrations\":0,\"releases\":0,\"bakes\":0,\"invalidations\":0,\"live_fallbacks\":0,\"target_texels\":\"0\"}}".into();
    };
    let mut roots: Vec<_> = a.static_cache.roots().collect();
    roots.sort_unstable();
    let rows: Vec<_> = roots.into_iter().map(|root| {
        let s = a.static_cache.stats(root).unwrap();
        let reason = s.reason.map_or_else(|| "null".into(), |r| format!("\"{}\"", r.as_str()));
        let last = s.last_invalidation.map_or_else(|| "null".into(), |i| {
            format!("{{\"frame\":{},\"reason\":\"{:?}\"}}", i.frame, i.reason)
        });
        format!("{{\"root\":{root},\"state\":\"{}\",\"reason\":{reason},\"bakes\":{},\"last_invalidation\":{last}}}", s.state.as_str(), s.bakes)
    }).collect();
    let t = a.static_cache.totals();
    format!("{{\"roots\":[{}],\"totals\":{{\"registrations\":{},\"releases\":{},\"bakes\":{},\"invalidations\":{},\"live_fallbacks\":{},\"target_texels\":\"{}\"}}}}", rows.join(","), t.registrations, t.releases, t.bakes, t.invalidations, t.live_fallbacks, t.target_texels)
}
