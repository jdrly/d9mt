#!/usr/bin/env python3
"""env_parsing_extract.py: cut the driver's own reads of D9MT_COMPILE_THREADS and D9MT_MEMSTATS out
of files that need Windows, for test/native/env_parsing_test.cpp.

    env_parsing_extract.py <driver> <out dir>

Writes <out dir>/compile_threads.inc and memstats.inc. Exit 2 if an anchor is missing or not unique.
"""
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).parent))   # python3 -I leaves it out
from extract_lib import Source, fail


def main():
    if len(sys.argv) != 3:
        fail('usage: env_parsing_extract.py <driver> <out dir>')
    driver, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    (out / 'compile_threads.inc').write_text(
        Source(driver / 'backend/mtl_device_impl.cpp').block('static uint32_t compileThreadCount() {'))
    profile = Source(driver / 'mtl/mtl_memory_profile.cpp')
    (out / 'memstats.inc').write_text(profile.text(
        profile.find('std::string stats = env::getEnvVar("D9MT_MEMSTATS");'),
        profile.find('p.statsInterval = 256u;')))


if __name__ == '__main__':
    main()
