#!/usr/bin/env python3
"""test-cache-paths.py: where the AIR cache and the PSO archives go by default, on x86_64 and on arm64.

Takes the two path choices out of bridge/unix/air_cache.c and winemetal_unix.c, rewrites their few
Objective-C strings as C, and runs them with bridge/unix/cache_paths.h compiled for each
architecture. x86_64 must keep the paths its players have, arm64 gets its own, and D9MT_AIR_CACHE
and D9MT_PSO_ARCHIVE_DIR win on both. CC names the compiler (default: cc).
"""
import os
import pathlib
import re
import subprocess
import sys
import tempfile

UNIX = pathlib.Path(__file__).resolve().parent.parent / 'bridge/unix'
WANT = {
    'x86_64': ['d9mt/air-cache.sqlite3', '/mine/air.db', '/cache/d9mt/pso', '/mine/pso'],
    'arm64': ['d9mt/air-cache-arm64.sqlite3', '/mine/air.db', '/cache/d9mt/pso-arm64', '/mine/pso'],
}


def cut(source, pattern):
    found = re.findall(pattern, (UNIX / source).read_text(encoding='utf-8'), re.S | re.M)
    if len(found) != 1:
        sys.exit(f'FATAL: {source}: the path choice is there {len(found)} times, need 1')
    code = found[0]
    for objc, c in (('NSString *', 'const char *'),
                    (r'\[NSString stringWithUTF8String:(\w+)\]', r'\1'),
                    (r'\[(\w+) stringByAppendingPathComponent:@(\w+)\]', r'join(\1, \2)'),
                    (r'@(\w+)', r'\1'),
                    (r'\breturn;', 'return 0;')):
        code = re.sub(objc if '\\' in objc else re.escape(objc), c, code)
    if re.search(r'[@\[]\s*NS|@|stringBy', code):
        sys.exit(f'FATAL: {source}: Objective-C this test has no C for:\n{code}')
    return code


# No system header: the arm64 build has __aarch64__ defined on an x86_64 host.
PROGRAM = '''
#include "cache_paths.h"
#define PATH_MAX 1024
#define _CS_DARWIN_USER_CACHE_DIR 0
int printf(const char *, ...);
int snprintf(char *, __SIZE_TYPE__, const char *, ...);
static __SIZE_TYPE__ confstr(int name, char *buf, __SIZE_TYPE__ size) {
  (void)name;
  return (__SIZE_TYPE__)snprintf(buf, size, "/cache/") + 1u;
}
static const char *join(const char *dir, const char *leaf) {
  static char path[PATH_MAX];
  snprintf(path, sizeof(path), "%%s%%s", dir, leaf);
  return path;
}
static const char *air(const char *env) {
%s
  return path;
}
static const char *pso(const char *env) {
%s
  return base;
}
int main(void) {
  printf("%%s\\n", air(0));
  printf("%%s\\n", air("/mine/air.db"));
  printf("%%s\\n", pso(0));
  printf("%%s\\n", pso("/mine/pso"));
  return 0;
}
''' % (cut('air_cache.c', r'^  NSString \*path = env [^;]*;'),
       cut('winemetal_unix.c', r'^  NSString \*base;\n.*?(?=^  if \(!base\))'))

fails = 0
with tempfile.TemporaryDirectory() as tmp:
    src, exe = pathlib.Path(tmp) / 'paths.c', pathlib.Path(tmp) / 'paths'
    src.write_text(PROGRAM)
    for arch, want in WANT.items():
        define = ['-D__aarch64__=1'] if arch == 'arm64' else []
        subprocess.run([os.environ.get('CC', 'cc'), '-Wall', '-Werror', '-U__aarch64__', *define, f'-I{UNIX}',
                        str(src), '-o', str(exe)], check=True)
        got = subprocess.run([str(exe)], capture_output=True, text=True, check=True).stdout.splitlines()
        ok = got == want
        fails += not ok
        print(f'  {arch}: {"ok" if ok else f"FAIL: want {want}"} {got}')
print(f'[cache-paths] {fails} failure(s)')
sys.exit(1 if fails else 0)
