"""Extract the unchanged CPU write reporting of nxemu-os/core/memory.cpp."""
from pathlib import Path
import re
import sys

# Memory::Impl definitions, in source order. Each pattern matches the start of a definition;
# a type definition keeps its closing semicolon.
DEFINITIONS = [
    r'struct RasterizerWriteCollectContext\b',
    r'static void HandleRasterizerWriteCollectExact\(',
    r'static void HandleRasterizerWriteCollectCoarse\(',
    r'enum class WriteReport\b',
    r'void HandleRasterizerWrite\(uint64_t v_address',
    r'struct GPUDirtyState\b',
    r'static size_t DirtyMemoryCore\(',
    r'uint64_t\s*&\s*LastWrittenPage\(',
    r'void InvalidateGPUMemory\(',
    r'uint64_t InvalidateNceGPUMemory\(',
]


def definition(source, pattern):
    matches = list(re.finditer(pattern, source))
    if len(matches) != 1:
        sys.exit(f'rasterizer_write_threads/extract.py: {len(matches)} definitions match {pattern!r}')
    match = matches[0]
    start = source.rfind('\n', 0, match.start()) + 1
    brace = source.index('{', match.end())
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    if source.startswith(';', end):
        end += 1
    return source[start:end]


def main():
    root, output = map(Path, sys.argv[1:3])
    output.mkdir(parents=True, exist_ok=True)
    source = (root / 'src/nxemu-os/core/memory.cpp').read_text()
    text = '\n\n'.join(definition(source, pattern) for pattern in DEFINITIONS) + '\n'
    path = output / 'impl.inc'
    if not path.exists() or path.read_text() != text:
        path.write_text(text)


if __name__ == '__main__':
    main()
