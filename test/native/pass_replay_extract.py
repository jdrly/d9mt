#!/usr/bin/env python3
"""pass_replay_extract.py: cut MtlContextImpl's passes, visits, clears, copies, resolves and attachment
optimization out of the driver by name, for test/native/pass_replay_test.cpp.

    pass_replay_extract.py <driver/backend> <out dir>

Writes helpers.inc, types.inc, state.inc and methods.inc. Exit 2 if an anchor is missing or not unique.
"""
import pathlib
import sys

RECORD = ('bindRenderTargets', 'resolveVisit', 'realizeVisit', 'foldClear', 'clearRenderTarget',
          'flushPendingClears', 'materializePass', 'flushCmdChunk', 'closePass', 'markVertexHazards',
          'createPassEncoder', 'attApplyAfter', 'attSampled', 'shaderTextureSlots', 'drawSamplesImage',
          'passSampled', 'attBindSampled', 'attRead', 'attWrite', 'attOverwrite', 'attRestore',
          'discardImage', 'keepDepthStencil', 'bindTexture', 'prepareDirectEncode', 'noteClear', 'rejectInpassClear',
          'noteSampledClears', 'closeIfDrawingSamplesDs', 'clearDepthStencilInPass',
          'splitPassId', 'splitNoteClosed', 'splitCheck',
          'keepRectClear', 'dropRectClears', 'dsHolds', 'canHoldRectClears', 'holdRectClears', 'takeHeldClears',
          'flushHeldClears', 'dropHeldClears', 'splitRectClears', 'drawPendingRectClears', 'rectClearPso',
          'drawRectClear', 'drawReads', 'waitForShaders', 'holdCopy', 'makeCopy', 'flushHeldCopy',
          'settleHeldCopy', 'noteCopyOverwritten', 'readUnreadCopy', 'dropReleased')
TRANSFER = ('passTargetsMatch', 'attachResolve', 'attachDepthResolve', 'resolveTexture', 'resolveDepthStencil',
            'copyTexture', 'clearDepthStencilRect')


def fail(msg):
    print(f'pass_replay_extract: {msg}', file=sys.stderr)
    sys.exit(2)


def cut(text, start, end):
    for anchor in (start, end):
        if text.count(anchor) != 1:
            fail(f'{anchor.strip()!r} found {text.count(anchor)} times')
    return text[text.index(start):text.index(end)]


def method(text, name, through=None, tail=''):
    anchor = ' MtlContextImpl::' + name + '('
    if text.count(anchor) != 1:
        fail(f'{text.count(anchor)} definitions of {name}')
    start = text.rindex('\n', 0, text.index(anchor))
    body = text[start:text.index('\n  }\n', start)]
    if through is not None:
        if body.count(through) != 1:
            fail(f'{name}: {through!r} found {body.count(through)} times')
        body = body[:body.index(through) + len(through)] + tail
    return body.replace('MtlContextImpl::', '') + '\n  }\n'


def main():
    if len(sys.argv) != 3:
        fail('usage: pass_replay_extract.py <driver/backend> <out dir>')
    src, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    rec = (src / 'mtl_context_record.cpp').read_text()
    tra = (src / 'mtl_context_transfer.cpp').read_text()
    hdr = (src / 'mtl_context_impl.h').read_text()
    out.mkdir(parents=True, exist_ok=True)

    helpers = '  namespace {\n' + cut(rec, '    // Images the attachment optimization tracks',
                                      '  void MtlContextImpl::carryOpenPass(')
    helpers += '  namespace {\n' + cut(tra, '    // Whether a copy covers all of its only destination',
                                       '  void MtlContextImpl::copyTexture(')
    helpers += '  namespace {\n' + cut(tra, '    // The viewport and scissor of a triangle that fills',
                                       '  bool MtlContextImpl::ensureBlitPipeline(')
    (out / 'helpers.inc').write_text(helpers)

    # the holds' own state, so that a new member doesn't need a copy here
    types = cut(hdr, '    // A part-surface depth/stencil clear not drawn yet', '    struct PendingPass {')
    (out / 'types.inc').write_text(types)
    (out / 'state.inc').write_text(
        cut(hdr, '    /* deferRectClears: the part-surface clears', '    CmdChunk           m_cmdChunk;'))

    # which app profile gets what, as the constructor decides it
    body = '\n  void configure() {\n' + cut(rec, '    m_deferRectClears = ', '    m_dynamicStride = ') + '  }\n'
    body += ''.join(method(rec, name) for name in RECORD)
    # prepareDraw as far as the pass is open and safe to draw into; the rest is argument tables and state
    body += method(rec, 'prepareDraw', 'closeIfDrawingSamplesDs();', '\n    return true;')
    body += ''.join(method(tra, name) for name in TRANSFER)
    # clearImageView as far as a clear of the whole image
    body += method(tra, 'clearImageView', 'm_split.note(m_rs, rstats::Cause::ClearView);\n      return;\n    }')
    slots = method(tra, 'resolvePso')
    slots = slots[slots.index('    if (unlikely(passSamples > 1u)) {'):slots.index('      static bool warned')]
    body += '\n  void noteShaderSlots(uint32_t passSamples) {\n' + slots + '    }\n  }\n'
    (out / 'methods.inc').write_text(body)


if __name__ == '__main__':
    main()
