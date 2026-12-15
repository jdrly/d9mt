#!/usr/bin/env python3
"""shadow_pool_extract.py: cut MtlDeviceImpl::createImageView (mtl_device_impl.cpp) and
MtlContextImpl::renameShadowTexture (mtl_context_record.cpp) by source anchors, for
test/native/shadow_pool_test.cpp (scripts/test-residency.sh).

    shadow_pool_extract.py <mtl_device_impl.cpp> <mtl_context_record.cpp> <out dir>

Writes <out dir>/create_image_view.inc and <out dir>/rename_shadow_texture.inc.
Exit 2 if an anchor is missing or not unique.
"""
import pathlib
import sys

DEV_START = '  Rc<MtlTextureView> MtlDeviceImpl::createImageView('
DEV_END   = '  Rc<MtlSamplerState> MtlDeviceImpl::createSampler('
CTX_START = '  bool MtlContextImpl::shadowFrameFits() {'
CTX_END   = '  bool MtlContextImpl::tryBeginDrawingVisit() {'


def cut(path, start_anchor, end_anchor):
    src = pathlib.Path(path).read_text()
    for anchor in (start_anchor, end_anchor):
        if src.count(anchor) != 1:
            print(f'shadow_pool_extract: {path}: anchor {anchor.strip()!r} found {src.count(anchor)} times',
                  file=sys.stderr)
            sys.exit(2)
    start = src.index(start_anchor)
    return src[start:src.index(end_anchor, start)]


def main():
    if len(sys.argv) != 4:
        print('usage: shadow_pool_extract.py <mtl_device_impl.cpp> <mtl_context_record.cpp> <out dir>',
              file=sys.stderr)
        sys.exit(2)
    out = pathlib.Path(sys.argv[3])
    out.mkdir(parents=True, exist_ok=True)
    header = pathlib.Path(sys.argv[1]).with_suffix('.h')
    (out / 'shadow_pool.inc').write_text(cut(header, '  struct ShadowBacking {', '  class MtlTextureImpl :'))
    (out / 'shadow_stamp.inc').write_text(cut(header, '    void stampActiveBacking(', '    ~MtlTextureImpl();'))
    (out / 'shadow_retire.inc').write_text(cut(header, '  inline void ShadowBackingPool::retire(',
                                              '  inline void MtlBufferImpl::recycleStorage('))
    (out / 'create_image_view.inc').write_text(cut(sys.argv[1], DEV_START, DEV_END))
    (out / 'rename_shadow_texture.inc').write_text(cut(sys.argv[2], CTX_START, CTX_END))


if __name__ == '__main__':
    main()
