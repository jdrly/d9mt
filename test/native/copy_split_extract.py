#!/usr/bin/env python3
"""copy_split_extract.py: cut the driver's own draws, buffer copies, queries, fences and pass starts and
ends out of MtlContextImpl, for test/native/copy_split_test.cpp.

    copy_split_extract.py <driver/backend> <out dir>

Writes <out dir>/copy_split.inc. Exit 2 if an anchor is missing or not unique.
"""
import pathlib
import sys

RECORD = ('judgeCopy', 'bindRenderTargets', 'realizeVisit', 'flushPendingClears', 'flushCmdChunk',
          'closePass', 'splitPassId', 'splitNoteClosed', 'splitCheck', 'carryOpenPass', 'setVertexLayout', 'bindVertexBuffer', 'bindIndexBuffer',
          'bindUniformBuffer', 'updateDrawLimits', 'draw', 'drawIndexed', 'prepareDraw', 'prepareDirectEncode')
TRANSFER = ('copyBuffer', 'initBuffer', 'flushResources', 'invalidateBuffer', 'emitGraphicsBarrier', 'beginQuery',
            'removeActiveOcclusion', 'endQuery', 'writeTimestamp', 'signal', 'signalGpuEvent')
HEADER_START, HEADER_END = '    void         noteBufferRead(', '    void prepareDirectEncode('


def fail(msg):
    print(f'copy_split_extract: {msg}', file=sys.stderr)
    sys.exit(2)


def method(text, name, through=None, tail=''):
    anchor = ' MtlContextImpl::' + name + '('
    if text.count(anchor) != 1:
        fail(f'{text.count(anchor)} definitions of {name}')
    start = text.rindex('\n', 0, text.index(anchor))
    body = text[start:text.index('\n  }\n', start)]
    if through:
        if body.count(through) != 1:
            fail(f'{name}: {through!r} found {body.count(through)} times')
        body = body[:body.index(through)] + tail
    return body.replace('MtlContextImpl::', '') + '\n  }\n'


def main():
    if len(sys.argv) != 3:
        fail('usage: copy_split_extract.py <driver/backend> <out dir>')
    backend, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    record = (backend / 'mtl_context_record.cpp').read_text()
    transfer = (backend / 'mtl_context_transfer.cpp').read_text()
    header = (backend / 'mtl_context_impl.h').read_text()
    for anchor in (HEADER_START, HEADER_END):
        if header.count(anchor) != 1:
            fail(f'{anchor.strip()!r} found {header.count(anchor)} times')
    body = header[header.index(HEADER_START):header.index(HEADER_END)]
    body += ''.join(method(record, name) for name in RECORD)
    # up to what a pass without the attachment optimization needs
    body += method(record, 'materializePass', '    const bool count = prof::g_profEnabled;', '    m_pass.encoder = 1u;\n    m_pass.active = true;\n    m_pass.pending = false;\n    m_dirty = DirtyEverything;')
    body += ''.join(method(transfer, name) for name in TRANSFER)
    out.mkdir(parents=True, exist_ok=True)
    (out / 'copy_split.inc').write_text(body)


if __name__ == '__main__':
    main()
