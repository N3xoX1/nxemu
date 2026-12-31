# Copies the Linux and Android branch of Memory::NceTrackReads from production, unchanged.
from pathlib import Path
import sys

source, output = map(Path, sys.argv[1:])
text = source.read_text()
begin = text.index('bool Memory::NceTrackReads(uint64_t vaddr)')
begin = text.index('#elif defined(__linux__)\n', begin)
begin = text.index('\n', begin) + 1
output.write_text(text[begin:text.index('#else\n', begin)])
