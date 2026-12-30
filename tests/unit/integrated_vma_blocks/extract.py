"""Copy the production VMA allocator settings and image and buffer creation, unchanged."""
from pathlib import Path
import re
import sys

root, output = map(Path, sys.argv[1:3])
output.mkdir(parents=True, exist_ok=True)
vulkan_common = root / 'src/yuzu_video_core/vulkan_common'


def function(source, signature):
    start = source.rindex('\n', 0, source.index(signature)) + 1
    depth, end = 1, source.index('{', start) + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end] + '\n'


device = (vulkan_common / 'vulkan_device.cpp').read_text()
constants = re.findall(r'^constexpr VkDeviceSize \w+ = [^;]+;$', device, re.MULTILINE)
start = device.index('const VmaAllocatorCreateInfo allocator_info')
end = device.index('};', start) + 2
(output / 'allocator_create_info.inc').write_text('\n'.join(constants + [device[start:end]]) + '\n')

allocator = (vulkan_common / 'vulkan_memory_allocator.cpp').read_text()
(output / 'memory_usage.inc').write_text(''.join(function(allocator, name) for name in (
    'MemoryUsagePreferredVmaFlags(MemoryUsage usage)',
    'MemoryUsageVmaFlags(MemoryUsage usage)',
    'MemoryUsageVma(MemoryUsage usage)'))
    + '\n'.join(re.findall(r'^constexpr float PRIORITY_\w+ = [^;]+;', allocator, re.MULTILINE)) + '\n'
    + ''.join(function(allocator, name) for name in (
        'ImagePriority(VkImageUsageFlags usage)', 'BufferPriority(MemoryUsage usage)')))
(output / 'memory_allocator.inc').write_text(''.join(function(allocator, name) for name in (
    'vk::Image MemoryAllocator::CreateImage(',
    'vk::Image MemoryAllocator::TryCreateImage(',
    'VkResult MemoryAllocator::AllocateImage(',
    'vk::Buffer MemoryAllocator::CreateBuffer(',
    'vk::Buffer MemoryAllocator::TryCreateMappedBuffer(',
    'VkResult MemoryAllocator::AllocateBuffer(')))
