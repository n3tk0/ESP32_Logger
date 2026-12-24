#!/usr/bin/env python3
"""
check_route_order.py — a longer web route is registered before the shorter one.

WHY THIS EXISTS
---------------
In ESPAsyncWebServer a plain server.on("/x") also matches "/x/…", and the first
registered handler that matches wins. "/api/alerts" stood before
"/api/alerts/snooze", so a snooze reached the handler that replaces the whole
rule list: its body has no "rules", and every rule was deleted. The toasts and
/api/sensors/read_now were hidden the same way. Nothing fails at build time,
and a mock server that compares whole paths does not show it.

Only routes given as a string literal are seen; the per-module ones are built
at run time. Two such routes in different files are reported as well, because
their order then depends on who calls whom.

    python3 tools/check_route_order.py
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, 'src')

ROUTE_RE = re.compile(r'\bserver\.on\(\s*"([^"]+)"\s*,\s*(HTTP_\w+)')
# Comments go, newlines stay, so that line numbers hold. A string is matched
# first: "http://…" is not a comment.
SKIP_RE = re.compile(r'"(?:\\.|[^"\\\n])*"|//[^\n]*|/\*.*?\*/', re.S)


def strip_comments(src):
    return SKIP_RE.sub(
        lambda m: m.group(0) if m.group(0)[0] == '"'
        else '\n' * m.group(0).count('\n'), src)


def routes():
    out = []
    for d, _, names in sorted(os.walk(SRC)):
        for name in sorted(names):
            if not name.endswith(('.cpp', '.h')):
                continue
            path = os.path.join(d, name)
            with open(path, encoding='utf-8') as f:
                src = strip_comments(f.read())
            for m in ROUTE_RE.finditer(src):
                out.append((os.path.relpath(path, ROOT),
                            src.count('\n', 0, m.start()) + 1,
                            m.group(1), m.group(2)))
    return out


def main():
    found = routes()
    if len(found) < 50:
        print('FAIL: only %d routes found; the pattern no longer fits the code.'
              % len(found))
        return 1

    problems = []
    for sf, sl, short, sm in found:
        for lf, ll, long_, lm in found:
            if not long_.startswith(short + '/'):
                continue
            if sm != lm and 'HTTP_ANY' not in (sm, lm):
                continue
            if sf == lf and ll < sl:
                continue
            problems.append('%s:%d %s is hidden by %s:%d %s'
                            % (lf, ll, long_, sf, sl, short))

    if problems:
        print('FAIL: %d route(s) that a shorter one answers first.\n'
              % len(problems))
        for p in problems:
            print('  ' + p)
        print('\nRegister the longer path first.')
        return 1

    print('OK: %d routes, every longer path before the shorter one.' % len(found))
    return 0


if __name__ == '__main__':
    sys.exit(main())
