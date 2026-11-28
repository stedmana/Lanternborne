# SPDX-License-Identifier: GPL-3.0-or-later
# Ported from Lantern Engine (engine/tests/test_log_privacy.py) by the tests lane. Adapted: Android's online module is gpu/bbnet20
# (vendored shadPS4 network libraries and bbhost live under vendor/). Lantern masks IPv4 addresses in the log (BbNet::Mask, include/ip_mask.h);
# only the first check applies here: no log statement prints a raw address.
import re
from pathlib import Path
import unittest

BBNET = Path(__file__).resolve().parents[1] / 'gpu' / 'bbnet20'
SOURCES = sorted(p for p in BBNET.rglob('*') if p.suffix in ('.cpp', '.h') and 'third_party' not in p.parts
                 and 'bbhost' not in p.parts and 'vendor' not in p.parts)

LOG_CALL = re.compile(r'\b(?:Log|LOG_[A-Z]+)\s*\(')
DOTTED = re.compile(r'%[ud]\.%[ud]\.%[ud]\.%[ud]|\{\}\.\{\}\.\{\}\.\{\}')
RAW_TEXT = re.compile(r'\binet_ntoa\b|\binet_ntop\s*\(|\bwrite_ipv4\s*\(')
HEX_ADDR = re.compile(r'(?i)\b(?!server)\w*(?:addr|ip|ipv4|endpoint)\w*=\{:#x\}')

FORMATTERS = {
    ('include/ip_mask.h', 'snprintf'): 1,
    ('thd/thd_net.cpp', 'snprintf'): 1,
    ('thd/thd_session.cpp', 'snprintf'): 1,
}


def statements(text):
    for m in LOG_CALL.finditer(text):
        depth, i = 0, m.end() - 1
        while i < len(text):
            if text[i] == '(':
                depth += 1
            elif text[i] == ')':
                depth -= 1
                if depth == 0:
                    break
            i += 1
        yield text.count('\n', 0, m.start()) + 1, text[m.start():i + 1]


class LogPrivacyTests(unittest.TestCase):
    def test_no_log_statement_prints_a_raw_address(self):
        bad = []
        for path in SOURCES:
            text = path.read_text(encoding='utf-8', errors='replace')
            for line, stmt in statements(text):
                if DOTTED.search(stmt) or RAW_TEXT.search(stmt) or HEX_ADDR.search(stmt):
                    bad.append(f'{path.relative_to(BBNET)}:{line}')
        self.assertTrue(SOURCES, 'no sources found under gpu/bbnet20')
        self.assertEqual(bad, [])


if __name__ == '__main__':
    unittest.main()
