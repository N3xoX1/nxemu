# LZMA SDK, 7z decoder

The 7z reading part of the LZMA SDK in 7-Zip 25.01 (https://www.7-zip.org/sdk.html, mirrored at
https://github.com/ip7z/7zip, tag 25.01), unchanged. NXDB uses it to install mods their authors ship as .7z.

Every file here is in the public domain, as stated at its top. Only the decoder is kept: LZMA, LZMA2, PPMd, BCJ,
BCJ2, ARM/ARM64/x86 branch filters and Delta. The SDK's file layer (7zFile.c) is left out: NXDB reads through its own
stream (src/nxemu-core/nxdb/nxdb_7z.cpp).
