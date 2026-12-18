//! Tests for item trigger resolution.

use super::trigger_item;

#[test]
fn trigger_item_resolves_only_while_the_drawn_items_are_current() {
    let lookup = |row: u32| (row == 4).then_some(77);
    assert_eq!(trigger_item((2, 9), (2, 9), 4, lookup), Some(77));
    assert_eq!(trigger_item((2, 9), (2, 9), 5, lookup), None);
    // An item freed since the draw (epoch moved), or a replaced applier (generation moved).
    assert_eq!(trigger_item((2, 9), (2, 10), 4, lookup), None);
    assert_eq!(trigger_item((2, 9), (3, 0), 4, lookup), None);
    assert_eq!(trigger_item((2, 9), (3, 9), 4, lookup), None);
    assert_eq!(trigger_item((2, 9), (2, 9), u32::MAX, |_| Some(1)), None);
}
