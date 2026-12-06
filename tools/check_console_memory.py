#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Reject Xbox driver-crashing memory/cache APIs in production sources.

There is currently no supported reserved-resource path in this backend. Forbid
its entry points entirely, including wrappers and member-pointer references,
not just one spelling of a buffer call. Comments and string diagnostics are OK.
This complements, and does not replace, the packaged binary's UWP import audit.
"""
import argparse
from pathlib import Path
import re
import sys
import unittest

# Preserve newlines so diagnostics retain their original source line numbers.
NON_CODE = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'', re.S)
FORBIDDEN = re.compile(r'\b(UpdateTileMappings|CreateReservedResource(?:1|2)?|GetCachedBlob)\b')


def violations(source):
    code = NON_CODE.sub(lambda m: '\n' * m.group().count('\n'), source)
    return [(code.count('\n', 0, m.start()) + 1, m.group()) for m in FORBIDDEN.finditer(code)]


class GuardTest(unittest.TestCase):
    def test_calls_and_wrappers(self):
        for api in ('UpdateTileMappings', 'CreateReservedResource', 'CreateReservedResource1',
                    'CreateReservedResource2', 'GetCachedBlob'):
            self.assertEqual(violations(f'device->\n{api} (args);'), [(2, api)])
            self.assertEqual(violations(f'&Device::{api}'), [(1, api)])

    def test_comments_and_diagnostics(self):
        self.assertEqual(violations('// UpdateTileMappings(x);\n/* GetCachedBlob\n() */\n'
                                    'log("CreateReservedResource failed");'), [])

    def test_line_numbers_survive_comments_and_strings(self):
        self.assertEqual(violations('/* comment\n */\nlog("a\\\"b");\npso->GetCachedBlob(x);'),
                         [(4, 'GetCachedBlob')])

    def test_similar_names_and_safe_allocations(self):
        self.assertEqual(violations('CreateHeap(x); CreatePlacedResource(x); '
                                    'CreateCommittedResource(x); GetCachedBlobCount();'), [])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--self-test', action='store_true')
    args = parser.parse_args()
    if args.self_test:
        result = unittest.TextTestRunner().run(unittest.defaultTestLoader.loadTestsFromTestCase(GuardTest))
        if not result.wasSuccessful():
            return 1
    root = Path(__file__).resolve().parent.parent
    failed = False
    for directory in ('src', 'xbox'):
        for path in sorted((root / directory).rglob('*')):
            if path.suffix not in ('.cpp', '.h', '.inc', '.hpp'):
                continue
            for line, api in violations(path.read_text(encoding='utf-8')):
                print(f'{path.relative_to(root)}:{line}: forbidden Xbox API: {api}', file=sys.stderr)
                failed = True
    if not failed:
        print('console memory API guard: PASS')
    return int(failed)


if __name__ == '__main__':
    sys.exit(main())
