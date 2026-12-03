use super::*;

#[test]
fn cell_map_classes_and_partial_edges() {
    // Four blocks: opaque, zero, neither, mixed. The last block has one texel.
    let o = Opacity::from_cell_map(97, 1, 2, &[0xc9], &[1, 0, 0, 0, 0, 0, 0, 0]);
    assert!(o.region(0, 0, 31, 0));
    assert!(!o.texel(32, 0));
    assert!(!o.texel(64, 0));
    assert!(o.texel(96, 0));
    assert!(!o.texel(97, 0));
    assert!(o.any());
    assert!(!o.all());
    assert!(o.nonzero().is_none());
    assert_ne!(o.id(), Opacity::from_cell_map(1, 1, 2, &[1], &[]).id());
}

#[test]
fn cell_map_normalizes_whole_and_empty_proofs() {
    for cell in 0..=3 {
        assert!(Opacity::from_cell_map(33, 5, cell, &[5], &[]).all());
        assert!(!Opacity::from_cell_map(33, 5, cell, &[10], &[]).any());
        let mut mask = vec![0; ((32usize >> cell).pow(2)).div_ceil(8)];
        assert!(!Opacity::from_cell_map(1, 1, cell, &[3], &mask).any());
        mask[0] = 1;
        let o = Opacity::from_cell_map(1, 1, cell, &[3], &mask);
        assert!(o.all());
        assert!(o.any());
        assert!(o.texel(0, 0));
        assert_eq!(o, Opacity::from_rgba8(1, 1, &[0, 0, 0, 255]));
    }
}

#[test]
fn invalid_cell_maps_fail_closed() {
    for (w, h, cell, classes, masks) in [
        (0, 1, 2, &[1][..], &[][..]),
        (1, 0, 2, &[1][..], &[][..]),
        (1, 1, 4, &[1][..], &[][..]),
        (1, 1, 2, &[][..], &[][..]),
        (1, 1, 2, &[5][..], &[][..]),
        (1, 1, 2, &[3][..], &[][..]),
        (1, 1, 2, &[1][..], &[0][..]),
        (1, 1, 3, &[3][..], &[2, 0][..]),
    ] {
        let o = Opacity::from_cell_map(w, h, cell, classes, masks);
        assert!(!o.any());
        assert!(!o.all());
        assert!(!o.texel(0, 0));
        assert!(o.nonzero().is_none());
    }
}
