"""Exercise the production thread core SVCs unchanged, with the process and thread replaced by a model."""
from pathlib import Path
import sys

root, output = map(Path, sys.argv[1:3])
output.mkdir(parents=True, exist_ok=True)
source = (root / 'src/nxemu-os/core/hle/kernel/svc/svc_thread.cpp').read_text()


def function(signature):
    start = source.index(signature)
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


(output / 'valid_virtual_core_id.inc').write_text(function('constexpr bool IsValidVirtualCoreId('))
(output / 'thread_core_svcs.inc').write_text('\n\n'.join(function(signature) for signature in (
    'Result CreateThread(Core::System& system,',
    'Result GetThreadCoreMask(Core::System& system,',
    'Result SetThreadCoreMask(Core::System& system,')))
