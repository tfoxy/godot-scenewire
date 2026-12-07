use gsw_canvas_draw_list::{DrawList, Item};

use super::{
    ExecOptions, ExecStats, ITEMS_PER_ROW, ItemRect, Sabotage, item_rows_for, item_upload_rects,
};

pub(super) enum ItemUpload<'a> {
    Image { rows: u32, bytes: Option<&'a [u8]> },
    SubImage { rect: ItemRect, bytes: &'a [u8] },
}

/// Issue the data updates for the active list's item texture.
pub(super) fn upload_items(
    list: &DrawList,
    all: bool,
    item_rows: &mut u32,
    options: ExecOptions,
    scratch: &mut Vec<Item>,
    stats: &mut ExecStats,
    mut issue: impl FnMut(ItemUpload<'_>),
) {
    let rows = item_rows_for(list.items.len());
    let grown = rows > *item_rows;
    if grown {
        *item_rows = rows.next_power_of_two();
    }
    let items_all = all || grown;
    let dirty = list.dirty.items.as_slice();
    let skip_dirty = options.sabotage == Some(Sabotage::StaleItemRow);
    if options.respecify_items {
        if items_all
            || (!skip_dirty
                && dirty
                    .iter()
                    .any(|&(start, _)| (start as usize) < list.items.len()))
        {
            // Match the allocated texture size, including the texels after the last item.
            let count = *item_rows * ITEMS_PER_ROW;
            let items = if list.items.len() == count as usize {
                list.items.as_slice()
            } else {
                scratch.clear();
                scratch.extend_from_slice(&list.items);
                scratch.resize(count as usize, Item::default());
                scratch.as_slice()
            };
            let bytes = bytemuck::cast_slice(items);
            issue(ItemUpload::Image {
                rows: *item_rows,
                bytes: Some(bytes),
            });
            stats.item_rows += count;
            stats.item_bytes += bytes.len() as u32;
            stats.upload_calls += 1;
            stats.item_respecifications += 1;
        }
        return;
    }
    if grown {
        issue(ItemUpload::Image {
            rows: *item_rows,
            bytes: None,
        });
    }

    let mut patch = |start, end: u32| {
        for rect in item_upload_rects(start, end.min(list.items.len() as u32)) {
            let items = &list.items[rect.first as usize..(rect.first + rect.count) as usize];
            let bytes = bytemuck::cast_slice(items);
            issue(ItemUpload::SubImage { rect, bytes });
            stats.item_rows += rect.count;
            stats.item_bytes += bytes.len() as u32;
            stats.upload_calls += 1;
        }
    };
    if items_all {
        patch(0, list.items.len() as u32);
    } else if !skip_dirty {
        for &(start, end) in dirty {
            patch(start, end);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::canvas_items::ITEM_TEXELS;

    const ITEM_BYTES: usize = size_of::<Item>();
    const ROW_BYTES: usize = ITEMS_PER_ROW as usize * ITEM_BYTES;
    const TEXEL_BYTES: usize = ITEM_BYTES / ITEM_TEXELS as usize;

    #[derive(Default)]
    struct RecordingTexture {
        rows: u32,
        bytes: Vec<u8>,
        scratch: Vec<Item>,
        images: Vec<(u32, bool)>,
        patches: Vec<ItemRect>,
    }

    impl RecordingTexture {
        fn with_rows(rows: u32) -> Self {
            Self {
                rows,
                bytes: vec![0; rows as usize * ROW_BYTES],
                ..Self::default()
            }
        }

        fn upload(&mut self, list: &DrawList, options: ExecOptions) -> ExecStats {
            self.images.clear();
            self.patches.clear();
            let mut stats = ExecStats::default();
            upload_items(
                list,
                list.dirty.all,
                &mut self.rows,
                options,
                &mut self.scratch,
                &mut stats,
                |call| match call {
                    ItemUpload::Image { rows, bytes } => {
                        self.images.push((rows, bytes.is_some()));
                        self.bytes = vec![0; rows as usize * ROW_BYTES];
                        if let Some(bytes) = bytes {
                            self.bytes.copy_from_slice(bytes);
                        }
                    }
                    ItemUpload::SubImage { rect, bytes } => {
                        self.patches.push(rect);
                        let width = rect.width as usize * TEXEL_BYTES;
                        assert_eq!(bytes.len(), width * rect.height as usize);
                        for (row, data) in bytes.chunks_exact(width).enumerate() {
                            let offset =
                                (rect.y as usize + row) * ROW_BYTES + rect.x as usize * TEXEL_BYTES;
                            self.bytes[offset..offset + width].copy_from_slice(data);
                        }
                    }
                },
            );
            stats
        }
    }

    fn respecify() -> ExecOptions {
        ExecOptions {
            respecify_items: true,
            ..ExecOptions::default()
        }
    }

    #[test]
    fn patch_upload_call_counts() {
        let k = ITEMS_PER_ROW;
        let mut list = DrawList::default();
        let mut patch = RecordingTexture::with_rows(1);
        list.items.resize((k + 1) as usize, Item::default());

        let stats = patch.upload(&list, ExecOptions::default());
        assert_eq!(patch.images, [(2, false)]);
        assert_eq!(patch.patches.len(), 2);
        assert_eq!(stats.upload_calls, 2);
        assert_eq!(stats.item_rows, k + 1);
        assert_eq!(stats.item_bytes, (k + 1) * ITEM_BYTES as u32);
        assert_eq!(stats.item_respecifications, 0);

        list.dirty.items.add(k - 2, k + 1);
        let stats = patch.upload(&list, ExecOptions::default());
        assert!(patch.images.is_empty());
        assert_eq!(patch.patches.len(), 2);
        assert_eq!(stats.upload_calls, 2);
        assert_eq!(stats.item_rows, 3);

        list.consumed();
        assert_eq!(
            patch.upload(&list, ExecOptions::default()),
            ExecStats::default()
        );
        assert!(patch.images.is_empty() && patch.patches.is_empty());
    }

    #[test]
    fn respecify_matches_patched_item_texels_over_many_frames() {
        let k = ITEMS_PER_ROW as usize;
        let mut list = DrawList::default();
        let mut patch = RecordingTexture::with_rows(1);
        let mut full = RecordingTexture::default();
        let mut seed = 17_u32;
        let mut random = |limit: usize| {
            seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            (seed >> 12) as usize % limit
        };

        for frame in 0..100 {
            let changed = match frame {
                0 | 10 | 35 | 70 => {
                    let len = match frame {
                        0 => k - 1,
                        10 => 3 * k + 19,
                        35 => 4 * k,
                        _ => k + 17,
                    };
                    list.items.resize(len, Item::default());
                    list.dirty.all = frame != 10;
                    true
                }
                _ if frame % 5 == 0 => false,
                _ => {
                    for _ in 0..5 {
                        let start = random(list.items.len());
                        let end = (start + 1 + random(k)).min(list.items.len());
                        for item in &mut list.items[start..end] {
                            item.xform[4] = random(65536) as f32;
                            item.modulate[3] = random(256) as f32 / 255.0;
                        }
                        list.dirty.items.add(start as u32, end as u32);
                    }
                    true
                }
            };

            patch.upload(&list, ExecOptions::default());
            let stats = full.upload(&list, respecify());
            if changed {
                assert_eq!(full.images, [(patch.rows, true)], "frame {frame}");
                assert_eq!(stats.item_rows, patch.rows * ITEMS_PER_ROW);
                assert_eq!(stats.item_bytes as usize, patch.rows as usize * ROW_BYTES);
            } else {
                assert!(full.images.is_empty(), "frame {frame}");
                assert_eq!(stats, ExecStats::default());
            }
            assert!(full.patches.is_empty(), "frame {frame}");
            assert_eq!(stats.upload_calls, u32::from(changed));
            assert_eq!(stats.item_respecifications, u32::from(changed));
            let used = list.items.len() * ITEM_BYTES;
            assert_eq!(&full.bytes[..used], &patch.bytes[..used], "frame {frame}");
            assert!(full.bytes[used..].iter().all(|&b| b == 0), "frame {frame}");
            list.consumed();
        }
    }

    #[test]
    fn respecify_stale_item_row_skips_dirty_upload_but_all_still_uploads() {
        let mut texture = RecordingTexture::with_rows(1);
        let mut list = DrawList::default();
        list.items.push(Item::default());
        list.dirty.items.add(0, 1);
        let options = ExecOptions {
            sabotage: Some(Sabotage::StaleItemRow),
            ..respecify()
        };
        assert_eq!(texture.upload(&list, options), ExecStats::default());
        assert!(texture.images.is_empty() && texture.patches.is_empty());

        list.dirty.all = true;
        list.items[0].xform[0] = 1.0;
        assert_eq!(texture.upload(&list, options).item_respecifications, 1);
        assert_eq!(
            &texture.bytes[..ITEM_BYTES],
            bytemuck::bytes_of(&list.items[0])
        );
    }
}
