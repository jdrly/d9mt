#!/usr/bin/env python3
"""presenter_handoff_extract.py: cut the drawable handoff out of the presenter and the CS thread's
present task out of the swapchain, for test/native/presenter_handoff_test.cpp
(scripts/run-native-tests.sh), as the driver has them.

    presenter_handoff_extract.py <mtl_presenter_impl.cpp> <d3d9_swapchain.cpp> <out dir>

Writes <out dir>/presenter_limits.inc, <out dir>/presenter_handoff.inc and <out dir>/present_task.inc.
Exit 2 if an anchor is missing or not unique.
"""
import pathlib
import sys


def fail(msg):
    print(f'presenter_handoff_extract: {msg}', file=sys.stderr)
    sys.exit(2)


def cut(src, start, end):
    if src.count(start) != 1:
        fail(f'anchor {start.strip()!r} found {src.count(start)} times')
    first = src.index(start)
    last = src.find(end, first)
    if last < 0:
        fail(f'no {end.strip()!r} after {start.strip()!r}')
    return src[first:last]


def main():
    if len(sys.argv) != 4:
        fail('usage: presenter_handoff_extract.py <mtl_presenter_impl.cpp> <d3d9_swapchain.cpp> <out dir>')
    presenter = pathlib.Path(sys.argv[1]).read_text()
    swapchain = pathlib.Path(sys.argv[2]).read_text()
    out = pathlib.Path(sys.argv[3])
    out.mkdir(parents=True, exist_ok=True)
    (out / 'presenter_limits.inc').write_text(
        cut(presenter, '    constexpr std::chrono::milliseconds kBusyWaitCap ', '    constexpr uint64_t kVisUnknown'))
    handoff = ''.join((
        cut(presenter, '    dxvk::thread              m_acqThread;', '    std::atomic<uint64_t>     m_lastVis'),
        cut(presenter, '    void recreate(', '    void setSyncInterval('),
        cut(presenter, '    MtlAcquiredDrawable acquireNextImage(', '    MtlExtent2D getImageExtent('),
        cut(presenter, '    bool isDrawableStalled(', '  private:'),
        cut(presenter, '    void startAcquirer(', '    void applyProps('),
    ))
    (out / 'presenter_handoff.inc').write_text(handoff.replace(' override {', ' {'))
    task = cut(swapchain, '      cScreenBreak  = screenBreak\n    ] (MtlContext* ctx) {\n', '\n    });\n')
    (out / 'present_task.inc').write_text(task.split('\n', 2)[2] + '\n')


if __name__ == '__main__':
    main()
