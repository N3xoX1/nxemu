# Copies the code that decides which uploads run early, and the copies it must not pass, from
# production, unchanged.
from pathlib import Path
import sys

root, output = map(Path, sys.argv[1:])
video_core = root / 'src/yuzu_video_core'
functions = []
for name, signature in (
        ('renderer_vulkan/vk_buffer_cache.cpp', 'void BufferCacheRuntime::NotifyRecorded('),
        ('renderer_vulkan/vk_buffer_cache.cpp', 'bool BufferCacheRuntime::CanReorderUpload('),
        ('renderer_vulkan/vk_buffer_cache.cpp', 'uint64_t BufferCacheRuntime::DirectDownloadTick('),
        ('renderer_vulkan/vk_query_cache.cpp',
         'template <typename SyncValuesType>\nvoid QueryCacheRuntime::SyncValues(')):
    text = (video_core / name).read_text()
    start = text.index(signature)
    end = text.index('\n}\n', start) + 3
    functions.append(text[start:end])
output.write_text('\n'.join(functions))

# Metal keeps the marks of the submission being recorded only
text = (video_core / 'renderer_metal/mtl_buffer_cache.cpp').read_text()
functions = []
for signature in ('void Buffer::MarkUsage(', 'void Buffer::TouchUsageTick(',
                  'bool Buffer::IsRegionUsed('):
    start = text.index(signature)
    end = text.index('\n}\n', start) + 3
    functions.append(text[start:end])
output.with_name('metal_usage.inc').write_text('\n'.join(functions))

# The image copies of the DMA engine are a member of the class shared by the hosts
text = (video_core / 'accelerate_dma.h').read_text()
start = text.index('    template <bool IS_IMAGE_UPLOAD>\n    bool DmaBufferImageCopy(')
end = text.index('\n    }\n', start) + 7
output.with_name('image_copy.inc').write_text(text[start:end])
