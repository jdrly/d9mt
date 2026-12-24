#!/usr/bin/env python3
"""commit_guard_extract.py: cut MtlContextImpl's commit path out of mtl_context_record.cpp by its
source anchors, for test/native/commit_guard_test.cpp (scripts/test-residency.sh): everything
from commitRecorded to the end of submit (commitRecorded, abandonRecording if the tree has it,
commitPrefix, submit), and the destructor, as the driver has them.

    commit_guard_extract.py <mtl_context_record.cpp> <out dir>

Writes <out dir>/commit_path.inc, <out dir>/context_dtor.inc, and <out dir>/commit_path_sig.h, which says what
commitRecorded returns (void before #63, bool since) for the test's declarations.
Exit 2 if an anchor is missing or not unique.
"""
import pathlib
import sys

STARTS = ('  bool MtlContextImpl::commitRecorded() {', '  void MtlContextImpl::commitRecorded() {')
END = '  static bool canaryEnabled() {'
DTOR_START = '  MtlContextImpl::~MtlContextImpl() {'
DTOR_END = '  void MtlContextImpl::beginRecording() {'


def fail(msg):
    print(f'commit_guard_extract: {msg}', file=sys.stderr)
    sys.exit(2)


def main():
    if len(sys.argv) != 3:
        fail('usage: commit_guard_extract.py <mtl_context_record.cpp> <out dir>')
    src = pathlib.Path(sys.argv[1]).read_text()
    found = [s for s in STARTS if src.count(s) == 1]
    if len(found) != 1 or any(src.count(s) > 1 for s in STARTS):
        fail('commitRecorded: no unique definition')
    if src.count(END) != 1:
        fail(f'anchor {END.strip()!r} found {src.count(END)} times')
    start = src.index(found[0])
    end = src.index(END, start)
    body = src[start:end]
    for needed in ('void MtlContextImpl::commitPrefix() {', 'void MtlContextImpl::submit(bool waitCompleted) {'):
        if body.count(needed) != 1:
            fail(f'{needed!r} not in the extracted range')
    for anchor in (DTOR_START, DTOR_END):
        if src.count(anchor) != 1:
            fail(f'anchor {anchor.strip()!r} found {src.count(anchor)} times')
    dstart = src.index(DTOR_START)
    dtor = src[dstart:src.index(DTOR_END, dstart)]
    out = pathlib.Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    (out / 'fold.inc').unlink(missing_ok=True)
    (out / 'commit_path.inc').write_text(body)
    (out / 'context_dtor.inc').write_text(dtor)
    if 'm_clearVisitCarry' in src:
        transfer = pathlib.Path(sys.argv[1]).with_name('mtl_context_transfer.cpp').read_text()

        shader = (pathlib.Path(sys.argv[1]).parents[1] / 'd3d9/d3d9_shader.cpp').read_text()
        start = shader.index('\n', shader.index('ApplyCbvSlotMap(m_fn.ptr(), cbvMap);'))
        end = shader.index(';', shader.index('m_fn->abCbvMask =', start))
        (out / 'ab_mask.inc').write_text(shader[start:end + 1] + '\n')

        def method(text, name, through=None, tail=""):
            anchor = ' MtlContextImpl::' + name + '('
            if text.count(anchor) != 1:
                fail(f'no unique {name}')
            start = text.rindex('\n', 0, text.index(anchor))
            body = text[start:text.index('\n  }', start)]
            if through:
                body = body[:body.index(through) + len(through)] + tail
            return body.replace('MtlContextImpl::', '') + '\n  }\n'

        flush = method(transfer, 'flushResources')
        start = flush.index('const uint64_t fnId = uint64_t(fn->library);')
        end = flush.index('const texkind::NullIds', start)
        upload = flush.index('const bool upload =', end)
        decision = flush[upload:flush.index(';', upload) + 1]
        (out / 'ab_flush.inc').write_text(flush[start:end] + decision + '\n          return upload;\n        }\n')

        carry = ''.join(method(src, name) for name in (
            'flushCommandList', 'bindRenderTargets', 'resolveVisit', 'realizeVisit', 'closePass',
            'carryOpenPass', 'completeCarry', 'prepareDirectEncode'))
        carry += method(src, 'prepareDraw', 'materializePass();', '\n    return true;')
        carry += method(transfer, 'beginQuery', 'ensureVisBuffer();')
        carry += method(transfer, 'signalGpuEvent')
        carry += method(transfer, 'invalidateBuffer', 'ensureCommandBuffer();')
        upscale = method(transfer, 'encodeUpscale')
        carry += upscale[:upscale.index('    const fx::Key key =')] + '    return WMTFXSuccess;\n  }\n'
        (out / 'carry.inc').write_text(carry)
        hoist = method(transfer, 'tryHoistBufferCopy')
        start = hoist.index('    if (!on')
        (out / 'hoist.inc').write_text(hoist[start:hoist.index('return false;', start) + len('return false;')] + '\n')
        resolve = method(transfer, 'resolveTexture')
        resolve = resolve[resolve.rindex('    prepareDirectEncode('):resolve.rindex('  }')]
        (out / 'resolve_pass.inc').write_text(resolve)

        # test/native/resolve_fold_cases.h
        if 'MtlContextImpl::attachDepthResolve(' in transfer:
            helpers = src[src.index('    // Images the attachment optimization tracks'):
                          src.index('  bool MtlContextImpl::carryOpenPass(')]
            (out / 'fold_helpers.inc').write_text('  namespace {\n' + helpers)
            fold = ''.join(method(src, name) for name in (
                'bindRenderTargets', 'realizeVisit', 'foldClear', 'clearRenderTarget', 'flushPendingClears',
                'closePass', 'markVertexHazards', 'createPassEncoder', 'attApplyAfter', 'attSampled',
                'shaderTextureSlots', 'passSampled',
                'attBindSampled', 'discardImage', 'bindTexture', 'prepareDirectEncode'))
            fold += method(src, 'prepareDraw', 'materializePass();', '\n    return true;')
            fold += method(src, 'clearDepthStencilInPass', 'return false;', '\n    return true;')
            fold += ''.join(method(transfer, name) for name in (
                'copyTexture', 'passTargetsMatch', 'tryFoldPresentResolve', 'attachResolve',
                'attachDepthResolve', 'resolveTexture', 'resolveDepthStencil'))
            slots = method(transfer, 'resolvePso')
            slots = slots[slots.index('    if (unlikely(passSamples > 1u)) {'):slots.index('      static bool warned')]
            fold += '\n  void noteShaderSlots(uint32_t passSamples) {\n' + slots + '    }\n  }\n'
            (out / 'fold.inc').write_text(fold)
    ret = 'bool' if found[0].startswith('  bool') else 'void'
    (out / 'commit_path_sig.h').write_text(
        f'#define HAS_CLEAR_CARRY {int("m_clearVisitCarry" in src)}\n'
        f'#define HAS_DEPTH_FOLD {int((out / "fold.inc").exists())}\n'
        f'#define COMMIT_RECORDED_RET {ret}\n'
        f'#define HAS_ABANDON_RECORDING {1 if "void MtlContextImpl::abandonRecording() {" in body else 0}\n')


if __name__ == '__main__':
    main()
