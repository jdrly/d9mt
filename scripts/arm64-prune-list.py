#!/usr/bin/env python3
"""arm64-prune-list.py: which assets of the pre-release arm64-builds its workflow may delete.

    arm64-prune-list.py <assets.tsv> <protected-pins.txt> <just published archive>

assets.tsv has one "<created_at>\t<id>\t<name>" line per release asset. The 30 newest
d9mt-arm64-<commit>.tar.xz stay, each with its .sha256, and so does every commit the pins file
names. Prints "<id> <name>" for each asset to delete, an archive's .sha256 before the archive: an
archive left alone is found again by the next run, a .sha256 isn't.

A deleted archive is gone, so it fails and prints nothing when a line of either file can't be
parsed, when no commit is pinned, or when the archive just published isn't in the list.
"""
import re
import sys

KEEP = 30
ASSET = re.compile(r'(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ)\t(\d+)\t(\S+)')
ARCHIVE = re.compile(r'd9mt-arm64-([0-9a-f]{40})\.tar\.xz')
PIN = re.compile(r'[0-9a-f]{7,40}')


def read(path, pattern):
    rows = []
    with open(path, encoding='utf-8') as f:
        for number, line in enumerate(f, 1):
            match = pattern.fullmatch(line.rstrip('\n'))
            if not match:
                sys.exit(f'arm64-prune-list: {path}:{number}: cannot parse {line!r}, so nothing may be deleted')
            rows.append(match)
    return rows


def main(argv):
    if len(argv) != 3:
        sys.exit(__doc__)
    assets_path, pins_path, published = argv
    pins = tuple(m[0] for m in read(pins_path, re.compile(rf'#.*|{PIN.pattern}')) if not m[0].startswith('#'))
    if not pins:
        sys.exit(f'arm64-prune-list: {pins_path} pins no commit, so nothing may be deleted')
    ids, archives = {}, []
    for created, asset, name in (m.groups() for m in read(assets_path, ASSET)):
        ids[name] = asset
        archive = ARCHIVE.fullmatch(name)
        if archive:
            archives.append((created, int(asset), name, archive[1]))
    if published not in ids or published + '.sha256' not in ids:
        sys.exit(f'arm64-prune-list: the asset list lacks {published}, so nothing may be deleted')
    for _, _, name, commit in sorted(archives, reverse=True)[KEEP:]:
        if commit.startswith(pins):
            continue
        for old in (name + '.sha256', name):
            if old in ids:
                print(ids[old], old)


if __name__ == '__main__':
    main(sys.argv[1:])
