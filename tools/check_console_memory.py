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

# scripts/xbox_preflight_audit.py (the playbook's guardrail) has one escape hatch:
# a per-line `xbox-audit-ignore` comment. It is the right mechanism for the
# vendored desktop arms of upstream/bbhost and for assertions that *forbid* a bad
# constant, but a bare marker is a silent "trust me". Require a reason on the
# marker, so the next reader can tell the two apart without opening the guard.
MARKER = 'xbox-audit-ignore'
MARKER_RE = re.compile(re.escape(MARKER) + r':\s*(\S.*)$')
MIN_REASON = 20


def marker_violations(source):
    """Lines carrying the audit's escape hatch without a reason."""
    out = []
    for index, line in enumerate(source.splitlines(), 1):
        if MARKER not in line:
            continue
        match = MARKER_RE.search(line)
        if match is None or len(match.group(1).strip()) < MIN_REASON:
            out.append(index)
    return out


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

    def test_audit_marker_needs_a_reason(self):
        self.assertEqual(marker_violations('x = PAGE_EXECUTE_READWRITE;  // xbox-audit-ignore\n'), [1])
        self.assertEqual(marker_violations('x = 1;  // xbox-audit-ignore: too short\n'), [1])
        self.assertEqual(marker_violations(
            'x = 1;  // xbox-audit-ignore: desktop-only arm, not compiled under BBX_UWP\n'), [])
        self.assertEqual(marker_violations('x = 1;  // an ordinary comment\n'), [])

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
    # Every escape hatch in the tree needs a reason, vendored code included: the
    # audit script reads the whole repository, so an unexplained marker in a
    # desktop arm is exactly as invisible as one in the console's own sources.
    for path in sorted((root / 'upstream' / 'bbhost' / 'src').rglob('*')):
        if path.suffix not in ('.cpp', '.h', '.inc', '.hpp'):
            continue
        for line in marker_violations(path.read_text(encoding='utf-8')):
            print(f'{path.relative_to(root)}:{line}: xbox-audit-ignore without a reason',
                  file=sys.stderr)
            failed = True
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
