# Copies the guest barriers of RasterizerVulkan from production, unchanged.
from pathlib import Path
import sys

source, output = map(Path, sys.argv[1:])
text = source.read_text()
functions = []
for signature in ('void RasterizerVulkan::WaitForIdle() {',
                  'bool RasterizerVulkan::KeepPassAtBarrier() {',
                  'void RasterizerVulkan::FragmentBarrier() {',
                  'void RasterizerVulkan::TiledCacheBarrier() {'):
    start = text.index(signature)
    end = text.index('\n}\n', start) + 3
    functions.append(text[start:end])
output.write_text('\n'.join(functions))
