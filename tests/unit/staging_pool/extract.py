# Copies RasterizerVulkan::FlushWork and FlushCommands from production, unchanged.
from pathlib import Path
import sys

source, output = map(Path, sys.argv[1:])
text = source.read_text()
functions = []
for signature in ('void RasterizerVulkan::FlushCommands() {',
                  'void RasterizerVulkan::FlushWork(const VideoCommon::IR::DrawBlocks* draw) {'):
    start = text.index(signature)
    end = text.index('\n}\n', start) + 3
    functions.append(text[start:end])
output.write_text('\n'.join(functions))
