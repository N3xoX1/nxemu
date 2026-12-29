# SPDX-License-Identifier: GPL-2.0-or-later
# Copies the avatar functions of acc.cpp, which are private to it, for the test to include.
import pathlib
import sys

source = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")
start = source.index("static void JPGToMemory(")
end = source.index("class IManagerForSystemService", start)
pathlib.Path(sys.argv[2]).write_text(source[start:end], encoding="utf-8")
