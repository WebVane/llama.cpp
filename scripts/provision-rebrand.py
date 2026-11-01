#!/usr/bin/env python3
"""Fork rebranding: user-visible "llama.cpp" / "llama-server" in the code of provision-server and its web UI.

An upstream merge brings log lines, error messages, API descriptions and UI texts that name the product
"llama.cpp" or the binary "llama-server"; in this fork they read "Provision LLM Engine" and
"provision-server". Run after every upstream merge (see CLAUDE.md):

    python scripts/provision-rebrand.py          # list what is left; exit code 1 when anything is
    python scripts/provision-rebrand.py --fix    # rename it in place, then review the diff

Left alone: comments, URLs and paths (github.com/ggml-org/llama.cpp/..., ~/.cache/llama.cpp,
/app/llama-server, llama-server.exe), parts of longer names (x-llama-server-proxy-header-,
the llama-cpp/ User-Agent) and the lines in KEEP, each with its reason. A new path or protocol
value from upstream goes into KEEP instead of being renamed.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# what provision-server and its UI are built from
SCOPES = [
    (re.compile(r'^(src|common|tools/mtmd|ggml/src)/.*\.(c|cc|cpp|h|hpp|cu|cuh|m)$'), 'c'),
    (re.compile(r'^tools/server/[^/]+\.(cpp|h|hpp)$'), 'c'),
    (re.compile(r'^tools/ui/src/.*\.(ts|js|svelte|html)$'), 'c'),
    (re.compile(r'^tools/ui/static/openapi\.json$'), 'json'),
]
SKIP_FILES = re.compile(r'(\.test\.ts|\.spec\.ts|\.stories\.svelte)$')

RENAMES = [
    # the product, also "Llama.cpp" and "llamacpp". Not after / \ - or a word character (URL, path,
    # longer name), not before / \ a word character or ".x" (path, file name)
    (re.compile(r'(?<![\w/\\-])llama\.?cpp(?![\w/\\]|\.\w)', re.IGNORECASE), 'Provision LLM Engine'),
    # the binary; not before "-" either (x-llama-server-proxy-header-)
    (re.compile(r'(?<![\w/\\-])llama-server(?![\w/\\-]|\.\w)', re.IGNORECASE), 'provision-server'),
]

# (file, regex searched in the line, reason): occurrences that must keep the upstream name
KEEP = [
    ('common/arg.cpp', r'program_data / "llama\.cpp" / "config\.ini"',
     'config file location, shared with upstream builds'),
    ('common/arg.cpp', r'^\s*"llama-server",\s*$',
     'program names the generated bash completion script registers'),
    ('common/common.cpp', r'cache_directory / "llama\.cpp"',
     'default model cache (LLAMA_CACHE): existing downloads must stay where they are'),
    ('common/common.cpp', r'config_directory / "llama\.cpp"',
     'config directory, as above'),
    ('tools/server/server-admin.cpp', r'mem\.by\s*=\s*"llama\.cpp"',
     'API value: "by" of the model memory (enum in openapi.json)'),
    ('tools/ui/static/openapi.json', r'"nvidia-smi", "llama\.cpp"',
     'documents that API value'),
    ('tools/server/server-context.cpp', r'"owned_by",\s*"llamacpp"',
     'OpenAI-compatible owned_by of /v1/models (clients and the UI types know it)'),
    ('tools/server/server-models.cpp', r'"owned_by",\s*"llamacpp"',
     'as above, router'),
    ('tools/server/server-task.cpp', r'llamacpp:',
     'Prometheus metric names: dashboards and test_metrics.py depend on them'),
    ('tools/ui/static/openapi.json', r'owned_by\\?":\s*\\?"llamacpp|`owned_by` is always `llamacpp`|"example": "llamacpp"',
     'documents the owned_by value of /v1/models'),
    ('tools/ui/static/openapi.json', r'`llamacpp:` prefix',
     'documents the Prometheus metric names'),
]

LINE_COMMENT = ('//', '/*', '*', '<!--')


def tracked_files() -> list[tuple[str, str]]:
    out = subprocess.run(['git', 'ls-files'], cwd=ROOT, check=True, capture_output=True, text=True).stdout
    files = []
    for path in out.splitlines():
        if SKIP_FILES.search(path):
            continue
        for pattern, kind in SCOPES:
            if pattern.match(path):
                files.append((path, kind))
                break
    return files


def code_part(line: str, kind: str) -> str:
    """The line with its comments blanked out (same length, so offsets match the line).

    Line based on purpose: a block comment is only recognized on its own lines (starting with
    /*, * or <!--), so a "/*" inside a string ("image/*") cannot hide the lines after it.
    """
    if kind == 'json':
        return line
    if line.lstrip().startswith(LINE_COMMENT):
        return ' ' * len(line)
    blank = lambda m: ' ' * len(m.group(0))  # noqa: E731
    line = re.sub(r'/\*.*?\*/', blank, line)
    line = re.sub(r'<!--.*?-->', blank, line)
    # a trailing // comment: after whitespace, so "https://" stays
    m = re.search(r'(^|\s)//', line)
    return line[:m.start()] + ' ' * (len(line) - m.start()) if m else line


def renamed(line: str, kind: str) -> str | None:
    """The line with its user-visible names renamed, or None when it has none; comments stay as they are."""
    code = code_part(line, kind)
    spans = [(m.start(), m.end(), new) for rx, new in RENAMES for m in rx.finditer(code)]
    if not spans:
        return None
    for start, end, new in sorted(spans, reverse=True):
        line = line[:start] + new + line[end:]
    return line


def kept(path: str, line: str) -> bool:
    return any(path == keep_path and re.search(regex, line) for keep_path, regex, _ in KEEP)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--fix', action='store_true', help='rename in place instead of only listing')
    args = parser.parse_args()

    hits = 0
    for path, kind in tracked_files():
        file = ROOT / path
        try:
            with open(file, encoding='utf-8', newline='') as f:  # keeps CRLF / LF as they are
                text = f.read()
        except (OSError, UnicodeDecodeError):
            continue
        lines = text.splitlines(keepends=True)
        changed = False
        for i, line in enumerate(lines):
            fixed = renamed(line, kind)
            if fixed is None or kept(path, line):
                continue
            hits += 1
            print(f'{path}:{i + 1}: {line.strip()[:200]}')
            if args.fix:
                lines[i] = fixed
                changed = True
        if changed:
            with open(file, 'w', encoding='utf-8', newline='') as f:
                f.write(''.join(lines))

    if args.fix:
        print(f'renamed on {hits} line(s); review the diff and update the tests that expect the old texts')
        return 0
    if hits:
        print(f'{hits} line(s) still name llama.cpp / llama-server: '
              f'python scripts/provision-rebrand.py --fix, or add a KEEP entry with its reason')
        return 1
    print('ok: no user-visible llama.cpp / llama-server left')
    return 0


if __name__ == '__main__':
    sys.exit(main())
