# Copies the code that decides which uploads run early, and the copies it must not pass, from
# production, unchanged.
from pathlib import Path
import sys

root, output = map(Path, sys.argv[1:])
vulkan = root / 'src/yuzu_video_core/renderer_vulkan'
functions = []
for name, signature in (
        ('vk_buffer_cache.cpp', 'void BufferCacheRuntime::NotifyRecorded('),
        ('vk_buffer_cache.cpp', 'bool BufferCacheRuntime::CanReorderUpload('),
        ('vk_rasterizer.cpp',
         'template <bool IS_IMAGE_UPLOAD>\nbool AccelerateDMA::DmaBufferImageCopy('),
        ('vk_query_cache.cpp',
         'template <typename SyncValuesType>\nvoid QueryCacheRuntime::SyncValues(')):
    text = (vulkan / name).read_text()
    start = text.index(signature)
    end = text.index('\n}\n', start) + 3
    functions.append(text[start:end])
output.write_text('\n'.join(functions))
