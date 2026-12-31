"""Copies private BufferCache methods unchanged, to run them over a fake runtime."""
from pathlib import Path
import re
import sys

source = Path(sys.argv[1]).read_text(encoding='utf-8')


def method(anchor_text):
    anchor = source.index(anchor_text)
    start = source.rfind('template <class P>', 0, anchor)
    brace = re.compile(r'\) (?:const )?{').search(source, anchor).end() - 1
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


names = ['BufferCache<P>::RunGarbageCollector(', 'BufferCache<P>::TrimMemory(',
         'BufferCache<P>::ResolveOverlaps(', 'BufferCache<P>::JoinOverlap(',
         'BufferCache<P>::CreateBuffer(', 'BufferCache<P>::RecordUpload(',
         'BufferCache<P>::DownloadBufferMemory(Buffer& buffer, DAddr device_addr, uint64_t size)',
         'BufferCache<P>::RecordDownload(', 'BufferCache<P>::ForEachReadbackPages(',
         'BufferCache<P>::EvictBuffer(', 'BufferCache<P>::IsEvictionQueued(',
         'BufferCache<P>::QueueEvictionReadback(', 'BufferCache<P>::FinishEvictionReadbacks(',
         'BufferCache<P>::WriteEvictedData(', 'BufferCache<P>::LastUseTick(',
         'BufferCache<P>::CancelEvictionReadback(', 'BufferCache<P>::CanReadInPlace(']
output = Path(sys.argv[2])
output.parent.mkdir(parents=True, exist_ok=True)
output.write_text('\n\n'.join(method(name) for name in names), encoding='utf-8')
