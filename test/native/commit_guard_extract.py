#!/usr/bin/env python3
"""commit_guard_extract.py: cut MtlContextImpl's commit path out of mtl_context_record.cpp by its
source anchors, for test/native/commit_guard_test.cpp (scripts/run-native-tests.sh): everything
from commitRecorded to the end of submit (commitRecorded, abandonRecording,
commitPrefix, submit), and the destructor, as the driver has them.

    commit_guard_extract.py <mtl_context_record.cpp> <out dir>

Writes commit_path.inc, context_dtor.inc, carry.inc, resolve_pass.inc, fold_helpers.inc and fold.inc.
Exit 2 if an anchor is missing or not unique.
"""
import pathlib
import sys

START = '  bool MtlContextImpl::commitRecorded() {'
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
    for anchor in (START, END, DTOR_START, DTOR_END):
        if src.count(anchor) != 1:
            fail(f'anchor {anchor.strip()!r} found {src.count(anchor)} times')
    start = src.index(START)
    end = src.index(END, start)
    body = src[start:end]
    for needed in ('void MtlContextImpl::commitPrefix() {', 'void MtlContextImpl::submit(bool waitCompleted, rstats::Cause origin) {'):
        if body.count(needed) != 1:
            fail(f'{needed!r} not in the extracted range')
    dstart = src.index(DTOR_START)
    dtor = src[dstart:src.index(DTOR_END, dstart)]
    out = pathlib.Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    (out / 'commit_path.inc').write_text(body)
    (out / 'context_dtor.inc').write_text(dtor)
    transfer = pathlib.Path(sys.argv[1]).with_name('mtl_context_transfer.cpp').read_text()

    def method(text, name, through=None, tail=""):
        anchor = ' MtlContextImpl::' + name + '('
        if text.count(anchor) != 1:
            fail(f'no unique {name}')
        start = text.rindex('\n', 0, text.index(anchor))
        body = text[start:text.index('\n  }', start)]
        if through:
            body = body[:body.index(through) + len(through)] + tail
        return body.replace('MtlContextImpl::', '') + '\n  }\n'

    carry = ''.join(method(src, name) for name in (
        'flushCommandList', 'bindRenderTargets', 'resolveVisit', 'realizeVisit', 'closePass',
        'judgeCarry', 'carryOpenPass', 'completeCarry', 'prepareDirectEncode', 'splitPassId', 'splitNoteClosed', 'splitCheck'))
    carry += method(src, 'prepareDraw', 'materializePass();', '\n    return true;')
    carry += method(transfer, 'beginQuery', 'ensureVisBuffer();')
    carry += method(transfer, 'signalGpuEvent')
    carry += method(transfer, 'invalidateBuffer', 'ensureCommandBuffer();')
    upscale = method(transfer, 'encodeUpscale')
    carry += upscale[:upscale.index('    const fx::Key key =')] + '    return WMTFXSuccess;\n  }\n'
    (out / 'carry.inc').write_text(carry)
    resolve = method(transfer, 'resolveTexture')
    resolve = resolve[resolve.rindex('    prepareDirectEncode('):resolve.rindex('  }')]
    (out / 'resolve_pass.inc').write_text(resolve)

    # test/native/resolve_fold_cases.h
    helpers = src[src.index('    // Images the attachment optimization tracks'):
                  src.index('  void MtlContextImpl::carryOpenPass(')]
    (out / 'fold_helpers.inc').write_text('  namespace {\n' + helpers)
    fold = ''.join(method(src, name) for name in (
        'bindRenderTargets', 'realizeVisit', 'foldClear', 'clearRenderTarget', 'flushPendingClears',
        'closePass', 'markVertexHazards', 'createPassEncoder', 'attApplyAfter', 'attSampled',
        'shaderTextureSlots', 'passSampled', 'attOverwrite',
        'attBindSampled', 'discardImage', 'bindTexture', 'prepareDirectEncode', 'noteClear', 'rejectInpassClear',
        'splitPassId', 'splitNoteClosed', 'splitCheck'))
    fold += method(src, 'prepareDraw', 'materializePass();', '\n    return true;')
    fold += method(src, 'clearDepthStencilInPass', 'return rejectInpassClear(Reject::Query);', '\n    return true;')
    fold += ''.join(method(transfer, name) for name in (
        'copyTexture', 'passTargetsMatch', 'attachResolve',
        'attachDepthResolve', 'resolveTexture', 'resolveDepthStencil'))
    slots = method(transfer, 'resolvePso')
    slots = slots[slots.index('    if (unlikely(passSamples > 1u)) {'):slots.index('      static bool warned')]
    fold += '\n  void noteShaderSlots(uint32_t passSamples) {\n' + slots + '    }\n  }\n'
    (out / 'fold.inc').write_text(fold)


if __name__ == '__main__':
    main()
