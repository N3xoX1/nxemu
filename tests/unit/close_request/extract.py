"""Exercise the production service request and reply methods unchanged, with the kernel replaced by a model."""
from pathlib import Path
import sys

root, output = map(Path, sys.argv[1:3])
output.mkdir(parents=True, exist_ok=True)


def method(path, signature):
    source = (root / path).read_text()
    start = source.index(signature)
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


(output / 'handle_sync_request.inc').write_text(method(
    'src/nxemu-os/core/hle/service/service.cpp',
    'Result ServiceFrameworkBase::HandleSyncRequest('))
(output / 'complete_sync_request.inc').write_text(method(
    'src/nxemu-os/core/hle/service/server_manager.cpp',
    'Result ServerManager::CompleteSyncRequest('))
