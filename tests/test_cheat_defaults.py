# SPDX-License-Identifier: GPL-3.0-or-later
"""The cheats start off: the shipped default settings (tools/android/thor.ini, packed as bbport.default.ini)
and the app's Cheats menu defaults (SettingsDialog.java) all say 0."""
from paths import ROOT
import re
import unittest

CHEATS = ('cheat_health', 'cheat_items', 'cheat_keep_echoes')


class CheatDefaultsTests(unittest.TestCase):
    def test_default_ini_has_every_cheat_off(self):
        text = (ROOT / 'tools/android/thor.ini').read_text(encoding='utf-8')
        values = dict(re.findall(r'^(cheat_\w+)\s*=\s*(\S*)', text, re.M))
        for key in CHEATS:
            self.assertEqual(values.get(key), '0', f'{key} must default to 0 in thor.ini')
        self.assertEqual({k: v for k, v in values.items() if v != '0'}, {}, 'every cheat_* in thor.ini must be 0')

    def test_cheats_menu_defaults_are_off(self):
        src = (ROOT / 'tools/android/frontend/src/com/ducvd89/bloodborne/SettingsDialog.java').read_text(encoding='utf-8')
        for key in CHEATS:
            # {"cheat_health","Infinite health","...","0"}: the row's last field is its default.
            row = re.search(r'\{"' + key + r'"(?:,"(?:[^"\\]|\\.)*"(?:\s*\+\s*"(?:[^"\\]|\\.)*")*)*\}', src, re.S)
            self.assertIsNotNone(row, f'{key} row not found in SettingsDialog.java')
            self.assertTrue(row.group(0).rstrip('}').endswith('"0"'), f'{key} must default to "0": {row.group(0)[:120]}')


if __name__ == '__main__':
    unittest.main()
