# Copies the check of the bound texture buffers from the production buffer cache, unchanged.
from pathlib import Path
import sys

source, output = map(Path, sys.argv[1:])
text = source.read_text()
start = text.index('template <class P>\nbool BufferCache<P>::TextureBuffersWrittenInSubmission(')
output.write_text(text[start:text.index('\n}\n', start) + 3])
