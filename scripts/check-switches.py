#!/usr/bin/env python3
"""check-switches.py: the gate on d9mt's environment switches (docs/configuration.md).

Fails when driver/, bridge/, air/ or airlib/ (the last two are linked into the bridge) names a
D9MT_* variable in a string literal that ALLOWED below doesn't list, or when ALLOWED lists one that
none of them names any more. A new switch needs an entry here, so adding one is a decision in review.

    check-switches.py [<root>]      <root>: the tree to check (default: this one)

It reads whole string literals ("D9MT_X", L"D9MT_X"), not the call around them, so a read through
any wrapper counts. Exit 1 if a check fails.
"""
import pathlib
import re
import sys

ALLOWED = frozenset('''
D9MT_AIR_CACHE D9MT_AIR_ERRLOG D9MT_AIR_FASTMATH D9MT_AIR_INVARIANT D9MT_AIR_LEGACY D9MT_AIR_MACOS
D9MT_APP_PROFILE D9MT_ASYNC_SKIP
D9MT_BG_FPS D9MT_BG_FPS_MINIMIZED
D9MT_COMMIT_FEEDBACK_TEST D9MT_COMPILE_THREADS
D9MT_DEBUG_FILE D9MT_DEPTH_BIAS_TEST_UNHOOK D9MT_DEPTH_BIAS_VS D9MT_DRAWABLE_TIMEOUT_MS D9MT_DUMP_TRIGGER
D9MT_EARLY_COMMIT D9MT_EXIT_TRACE
D9MT_FATAL_LOG D9MT_FORCE_COMPOSITED D9MT_FPS_CAP D9MT_FPS_CAP_ALIGN D9MT_FPS_CAP_SPIN_US
D9MT_GPUCAPTURE D9MT_GPUCAPTURE_COMMITS D9MT_GPU_CANARY D9MT_GPU_CANARY_TEST_FAULT D9MT_GPU_HUNG
D9MT_HITCH_MS D9MT_IMAGE_MAP D9MT_LABELS D9MT_LIFETIME_CHECK
D9MT_MEMORY_PROFILE D9MT_MEMSTATS D9MT_METALFX D9MT_METALFX_TRACE
D9MT_NO_AB D9MT_NO_ATTACHMENT_OPT
D9MT_OVERLAY D9MT_OVERLAY_OFFSET D9MT_OVERLAY_POS D9MT_OVERLAY_SCALE
D9MT_PRESENT_TRACE D9MT_PROFILE D9MT_PROFILE_INSTRUMENT
D9MT_PSO_ARCHIVE D9MT_PSO_ARCHIVE_DIR D9MT_PSO_FLUSH_EVERY D9MT_PSO_HEALTH D9MT_PSO_WAIT_MS
D9MT_RT_SAMPLE D9MT_RT_SAMPLE_STACK
D9MT_SAMPLER_LOD_BIAS D9MT_SCENE_SCALE D9MT_SHADER_DUMP_PATH D9MT_STALL_PACE
D9MT_STATE_CACHE D9MT_STATE_CACHE_EAGER_PREWARM D9MT_STATE_CACHE_EXE D9MT_STATE_CACHE_MAX D9MT_STATE_CACHE_OFFLINE
D9MT_STATE_CACHE_SEED D9MT_STATE_CACHE_SHADER_STORE D9MT_STATE_CACHE_THREADS
D9MT_STATE_CACHE_TEST_FAIL_PREWARM D9MT_STATE_CACHE_TEST_NO_VALIDATE
D9MT_TEX_PFV D9MT_TRACE D9MT_UNWRITTEN_NULL D9MT_USE_DEFAULT_METAL_CACHE
D9MT_WRITEONLY_DIRECT D9MT_WSILOG
'''.split())

FOLDERS = ('driver', 'bridge', 'air', 'airlib')
SOURCES = {'.c', '.cc', '.cpp', '.h', '.hpp', '.inc', '.m', '.mm'}
NAME = re.compile(r'"(D9MT_\w*)"')


def main(argv):
    if len(argv) > 1:
        print(__doc__, file=sys.stderr)
        return 64
    root = pathlib.Path(argv[0]) if argv else pathlib.Path(__file__).resolve().parent.parent
    found, failed = set(), 0
    for folder in FOLDERS:
        if not (root / folder).is_dir():
            print(f'check-switches: FAIL: no {folder}/ in {root}')
            return 1
        for path in sorted((root / folder).rglob('*')):
            if path.suffix not in SOURCES or not path.is_file():
                continue
            for number, line in enumerate(path.read_text(encoding='utf-8', errors='replace').splitlines(), 1):
                for name in NAME.findall(line):
                    found.add(name)
                    if name not in ALLOWED:
                        failed += 1
                        print(f'check-switches: FAIL: {path.relative_to(root)}:{number}: {name} '
                              "isn't in ALLOWED (scripts/check-switches.py)")
    for name in sorted(ALLOWED - found):
        failed += 1
        print(f'check-switches: FAIL: ALLOWED lists {name}, which nothing reads')
    if not failed:
        print(f'check-switches: ok ({len(found)} switches)')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
