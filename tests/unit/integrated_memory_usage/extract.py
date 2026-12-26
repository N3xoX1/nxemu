"""Run the production device memory usage method unchanged, over a model of the driver."""
from pathlib import Path
import sys

root, output = map(Path, sys.argv[1:3])
output.parent.mkdir(parents=True, exist_ok=True)

source = (root / 'src/yuzu_video_core/vulkan_common/vulkan_device.cpp').read_text()
start = source.index('uint64_t Device::GetDeviceMemoryUsage() const')
brace = source.index('{', start)
depth, end = 1, brace + 1
while depth:
    depth += (source[end] == '{') - (source[end] == '}')
    end += 1
output.write_text(source[start:end])
