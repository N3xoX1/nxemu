# Copies the members of TurboMode from production, unchanged.
from pathlib import Path
import sys

source, output = map(Path, sys.argv[1:])
text = source.read_text()
output.write_text(text[text.index('TurboMode::~TurboMode()'):text.index('} // namespace Vulkan')])
