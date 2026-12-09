# 0052. Vulkan pipeline cache files: driver blob and used list

Status: accepted, 2026-12-09.

## Context

Next to its own transferable cache (`vulkan.<suffix>.bin`, guest shaders and pipeline keys) the
pipeline cache can keep a `VkPipelineCache` blob of the driver (`vulkan_pipelines.<suffix>.bin`).
At boot the whole file is read into memory and handed to `vkCreatePipelineCache`; after the boot
load and every few hundred new pipelines it is fetched with `vkGetPipelineCacheData` and written
back whole.

- NVIDIA's and AMD's proprietary drivers keep a disk cache of built pipelines of their own. Eden's
  blob on top only kept every pipeline the title ever built in host memory (title 1: a 245 MB
  file, about 0.35 GB of RAM for the session) and copied it whole at each save, which stalled
  frames; pipelines built no slower without it (70b39fe1d2).
- RADV has the Mesa shader disk cache, which Orchid sets to 10 GiB (7b3c1c0388, ADR 0043). The
  blob duplicated it: Kirby Air Riders (040077201be50000) had grown a 7.9 GB blob on the
  maintainer's PC, read whole at every boot and imported into the driver's memory on top.
  Measured on an RX 9070 XT (RADV, Mesa 26.99.99 git) with that blob's body behind a current
  header and a warm Mesa cache (2 boots each, medians): the pipeline load took 7.5 s instead of
  0.08 s, read 7.7 GB instead of 0.15 GB, peaked at 8.3 GB resident at the end of the load instead
  of 1.4 GB, and the first frame came after 15.9 s instead of 8.3 s. With the title's normal 33 MB
  blob (3 boots each) the blob saved nothing: load 0.10 s against 0.09 s, first frame within noise,
  no pipeline over 2 ms built on the GPU thread in either build.

## Decision

- `DriverCachesPipelines` lists the drivers whose own disk cache replaces the blob: NVIDIA
  proprietary, AMD proprietary and RADV. On them `use_vulkan_pipeline_cache` is off whatever the
  `use_vulkan_driver_pipeline_cache` setting says, and the blob is neither read nor written.
- Old blobs on RADV stay on disk untouched; nothing deletes them.
- Other Mesa drivers (ANV, NVK, Turnip) share the Mesa disk cache too but are not on the list until
  someone measures them.

## Consequences

- On RADV a pipeline that is not in the Mesa disk cache (first boot after a Mesa update, a cache
  evicted by its size limit, `MESA_SHADER_CACHE_DISABLE`) is compiled again instead of coming from
  the blob. A Mesa update invalidated the blob as well (the driver ignores a blob with another
  pipeline cache UUID), so only the eviction case loses something. Measured with the Mesa cache
  deleted and the 33 MB blob present (3 boots each): the first frame came after 21.5 s instead of
  9.2 s, because the 612 boot pipelines are compiled again. The maintainer's Mesa cache held
  1.1 GB of its 10 GiB limit, so eviction is rare in practice.

## Used list written off the GPU thread

`vulkan_used.<suffix>.bin` lists the graphics pipelines recent sessions used (key hash and
sessions since the last use). It is saved at shutdown and, during play, when a pipeline is used
for the first time two minutes or more after the last save. That save ran inside
`CurrentGraphicsPipelineSlowPath` on the GPU thread: map build and file write included.

- The GPU thread still collects the key hashes of this session's pipelines (`graphics_cache` and
  `used_this_session` belong to it). Merging them with the list loaded at boot and writing the file
  run as one task on `serialization_thread` (`WriteUsedPipelines`).
- The task reads `used_pipelines` and `used_pipelines_filename`, which `LoadDiskResources` sets
  once and nothing changes afterwards, so the GPU thread and the task only ever read them.
- The destructor queues its final save first and then drains the queue
  (`FlushPipelineSerializationForShutdown`), so every save has finished before the members go.
  One serialization thread means saves never overlap; the last one queued wins.
