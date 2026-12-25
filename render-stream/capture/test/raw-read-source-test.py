#!/usr/bin/env python3
"""Every read of engine memory in the capture sources is listed with what shows it.

A forked engine can move anything that is not reached through a proven slot or the
GDExtension interface. tools/raw_reads.py lists each such read with the engine fact it needs
and the fork_layouts check or refusal that covers it.
"""
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import fork_layouts  # noqa: E402
import raw_reads  # noqa: E402

HOW = ('list the read in capture/tools/raw_reads.py, with the fork_layouts check that shows its '
       'layout or the feature a fork must refuse')


class RawReads(unittest.TestCase):
    def test_every_read_is_listed(self):
        self.assertEqual(raw_reads.unlisted(), [], HOW)

    def test_groups_name_real_checks_and_every_layout_has_a_reader(self):
        checks = {name for name, _function in fork_layouts.CHECKS}
        named = {check for _fact, each, _refused in raw_reads.GROUPS.values() for check in each}
        self.assertLessEqual(named, checks)
        # The other checks judge numbering and argument passing, which are not memory reads.
        self.assertEqual(checks - named, set(fork_layouts.NOT_READS))
        used = {group for _reads, _stand_in, groups in raw_reads.INVENTORY.values()
                for group in groups}
        self.assertEqual(used, set(raw_reads.GROUPS))

    def test_a_new_read_is_noticed(self):
        for line in ('std::memcpy(&word, bytes.data + 8, sizeof(word));',
                     'auto *vptr = *static_cast<void **>(singleton);',
                     'const auto n = cowdata_size(cow);',
                     'if (!word(reader, at + 8, &value)) return false;',
                     'void hook(void *self, const Vector<Color> *colors);'):
            with tempfile.TemporaryDirectory() as folder:
                Path(folder, 'new_hook.cpp').write_text(line + '\n')
                self.assertTrue(any(item.startswith('new_hook.cpp:')
                                    for item in raw_reads.unlisted(folder)), line)

    def test_comments_strings_and_local_bit_copies_are_not_reads(self):
        for line in ('// std::memcpy(&a, p + 8, 8);', 'log("cowdata_size(");',
                     'std::memcpy(&bits, &value, sizeof(bits));',
                     'std::memcpy(dest, source, size);', 'std::vector<float> floats;'):
            with tempfile.TemporaryDirectory() as folder:
                Path(folder, 'new_hook.cpp').write_text(line + '\n')
                self.assertNotIn('new_hook.cpp', raw_reads.scan(folder), line)


if __name__ == '__main__':
    unittest.main()
