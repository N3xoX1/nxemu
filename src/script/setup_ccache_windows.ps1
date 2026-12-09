$ErrorActionPreference = 'Stop'

# Install a pinned prebuilt ccache for CI; CMake uses it as a launcher with
# Ninja. Unlike sccache, ccache's direct mode skips the MSVC preprocessor on a
# hit, which is most of the cost of a warm Windows build.
$version = '4.14.4'
$archiveName = "ccache-$version-windows-x86_64.zip"
$archiveHash = 'e3084bd3660319dd27d561edb95e33a926b11ca1617985ea50ed8a2ec24fe80e'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$toolDir = Join-Path $repo 'build/ccache-tools'
New-Item -ItemType Directory -Force -Path $toolDir | Out-Null
$archive = Join-Path $toolDir $archiveName
if (!(Test-Path $archive -PathType Leaf) -or (Get-FileHash $archive -Algorithm SHA256).Hash -ne $archiveHash) {
    Invoke-WebRequest -UseBasicParsing -Uri "https://github.com/ccache/ccache/releases/download/v$version/$archiveName" -OutFile $archive
}
if ((Get-FileHash $archive -Algorithm SHA256).Hash -ne $archiveHash) {
    throw 'The downloaded ccache archive failed its SHA256 check.'
}
Expand-Archive -Path $archive -DestinationPath $toolDir -Force
$ccache = Get-ChildItem -Path $toolDir -Recurse -Filter ccache.exe | Where-Object { $_.DirectoryName -ne $toolDir } | Select-Object -First 1
if (!$ccache) {
    throw 'The ccache archive does not contain ccache.exe.'
}
Copy-Item $ccache.FullName (Join-Path $toolDir 'ccache.exe') -Force
$env:PATH = "$toolDir;$env:PATH"
