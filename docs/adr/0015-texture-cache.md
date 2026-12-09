# 0015 Texture cache

## Host scratch allocation

Destructive scratch growth releases the old allocation first. Capacity and size
stay zero if the allocation throws, so the next request can try again.

Block-linear write-back reserves scratch for the largest split mip layer before
changing guest bytes. Contiguous layers write directly. If the collector runs
out of scratch, it keeps the image registered with its GPU contents. A failed
full upload restores the CPU-dirty flag and releases its page tracking so a
later use can upload it again, 60 frames after its own failure; other images
keep uploading meanwhile (ADR 0030).

## Address spaces

An image records the GPU address space it was registered in. Unregistering
clears that space's page tables, whichever channel is bound. Downloads are
written back through the memory manager of that space: nvdrv owns the manager
through a shared pointer, the cache keeps a weak one, and a write-back holds the
manager while it runs. When the space is closed, another live space that maps
the image's GPU address to the same device address takes the write. Sparse
images are dropped instead, they are not shared between spaces.

FindImage and FindDMAImage return an image registered in another address space
only when the current space maps the requested range to the same device bytes
(MapsCurrentBacking, the same SharesBacking check a join uses). The same GPU
address in another space can point at different memory; without the check a
lookup returned the other space's image and its contents.

## Clears and padded targets

A clear covers an image only inside the render area (the surface clip) and the
flipped scissor of a lower-left window origin. ClearCovers decides this for the
join-time check and for IsFullClear alike.

A Switch 2 render target is padded to whole GOBs and sampled at the width of the
surface clip. Targets and blit surfaces wider than the clip's right edge by
padding only are looked up at the clip's width, so target and texture are one
image. The clip has no dirty flag of its own, so targets are looked up again
whenever its right edge moves.

## Mapping runs, joins and aliases

An image's backing is the list of GPU/device runs recorded when it is created.
Every lookup that asks "which images share these bytes" walks those runs, not
the device interval from the first page onwards: JoinImages searches the runs of
the new image, so a layer that sits on a second, distant run is joined and its
GPU-written content is copied in. GetFlushArea widens a flush only to the runs
of an image that the flush hits; widening to the image's first and last device
address flushed whole gaps between runs (1 GiB in the review case).

Two linear images with the same address and pitch become aliases only when they
map the same device bytes over their common range (SharesBacking). Otherwise the
alias copy at the next PrepareImage would move one image's page into the other
image's different backing.

DownloadMemory writes images back oldest first and takes every GPU-modified image
that shares bytes with one it picked, also outside the requested range. An alias
group is flushed together: a newer image's bytes land last instead of being
overwritten by an older alias, and an older alias does not stay GPU-modified to
overwrite them in a later flush.

When DownloadMemory finds an image it cannot write back (a page remapped since
it was recorded), every older image in the list that shares device bytes with it
is skipped and stays GPU-modified. Writing the older image would put its bytes
where the newer, unwritable image holds the latest data.
The refused image itself stays GPU-modified too, so a second flush skips the
same older images again instead of writing them over the newer bytes: any image
whose write-back fails stays GPU-modified, the refused one and one remapped
between its download and its write-back alike.

Deleting an image ends the alias copies into its older aliases. An older alias
that is not GPU-modified holds no data beyond memory, and memory got the deleted
image's bytes when it was written back. Such an alias is marked CPU-modified
with modification tick 0: it reloads from memory on its next use and no longer
donates its stale bytes to a new alias.

WriteBackImage writes through an address space only where it still maps the
image's recorded runs: every current run must lie inside a recorded run at the
same device offset. A page unmapped since the image was recorded is skipped, the
rest of the image still lands; a page remapped to other memory refuses the whole
write, as before.

A remap notification can arrive after the GPU thread already created images for
the new mapping (the page table is published before the cache is told). Such an
image's recorded runs equal the current translation; UnmapGPUMemory leaves it
alone instead of marking it remapped and dropping its GPU data.

WriteDmaCopy decides per destination image, not per copy piece: the written and
GPU-held ranges are sorted and merged once, and each image view is checked with
a binary search. The cost grows with pieces + views, not pieces × views × ranges.
The source side works the same way: the GPU-modified source images are grouped,
each image's views are merged once, and each piece looks up only the views it
overlaps.

Known gap from upstream, tracked separately: when the image holding the newest
data of a linear alias pair is remapped or unmapped on a page the older alias
does not cover, its data never reaches memory: JoinImages drops a remapped
GPU-modified image, UnmapMemory drops every image on an unmapped page, and a
remapped image is CPU-modified, so IsSafeGpuCopy keeps it out of every download.
The older alias's bytes surface instead. All three paths are unchanged from
main. The memory-model test marks exactly the seeds that hit it (1269, 3328,
4219, 4600, 6501, 6776, 6784, 7359, 7542, 7717, 7984, 8112, 8171) as known,
with their exact failure.

The memory-model test also runs 1000 seeds with two address spaces that share
device memory. That mode keeps linear and block images on separate device
pages: the cache does not keep a linear image and a block image on the same
bytes in sync (JoinImages skips mixed pairs, unchanged from main), so such seeds
would only report that known gap.
It also maps a device page in both spaces only at the same GPU page: a page
shared at different offsets puts the two images in a bad overlap, which the cache
does not synchronise (unchanged from main).

Known gap, tracked separately: images of two spaces that share only part of
their backing stay incoherent. A lookup from the other space no longer returns
such an image (MapsCurrentBacking), so JoinImages meets it instead and either
copies it whole into the new image or, when kept apart, both images hold their
own copy of the shared pages with one modification tick each. Keeping the old
image out of the join made more seeds fail, not fewer. Main has no backing check
in either path. The remaining two-space failures are recorded seed by seed in
src/tests/expect/texture_cache_two_space_gaps.txt; a change in that file shows
up as an expect diff.

MapsCurrentBacking fixed 133 of the 212 two-space seeds that failed before it
and introduced 5: 274, 669, 695, 726 and 846 (with the check neutralised the
set is exactly the old 212). All five lose GPU data in the model: a lookup
refuses the larger image of the other space, the new image covers its
GPU-modified page, and a later CPU write reloads the new image over it (274 and
726 flush stale bytes, 669, 695 and 846 sample the old CPU bytes). They stay in
the expect file with the other 79. Follow-up: Orchid item 140.

## Trimmed mip levels

A 2D array whose host copy would take more than 1 GiB keeps only its smaller
mip levels on the host (TrimmedHostInfo, host_level_offset = guest level of host
level 0). This held for accelerated ASTC decode and, since issue 170, also for
native BCn on devices that cannot leave sparse images unbacked (AMD/RADV, see
the sparse image policy). Mario Kart World creates a BC6H_UFLOAT array of
8192x8192, 68 layers and 12 levels in a lazily backed region at its map loading
screen: 5805 MiB guest size, backed whole as one dedicated allocation, which
pushed the peak to about 14.1 GiB on a 16 GiB card. Kept from level 2 on
(2048x2048) it takes about 363 MiB.

Trimmed images upload through RefreshContents only. TrimmedLevelsInfo describes
the kept levels as an image of their own (size shifted, fewer levels, layer
stride minus the dropped levels' bytes); the block-linear block size of a level
depends only on its tile count and the base block, so unswizzling that image per
layer equals unswizzling guest levels >= host_level_offset. MapSizeBytes sizes
the staging buffer the same way. Copies between images subtract each side's
host_level_offset from the level and skip levels the host does not hold;
reinterpreting copies on trimmed images are skipped.

HostImageCopies (util.cpp) does that remap for the Vulkan CopyImage, whose
barriers cover exactly the copies it keeps. When either side is trimmed it first
checks each copy against the guest image on both sides with the vkCmdCopyImage
rules: level inside the level count (not negative), layers inside the array,
offsets not negative and aligned to the format's block, offset plus extent
inside the level, and an extent that is a whole number of blocks or ends at the
level edge. For a destination with other block dimensions the extent is scaled
from source texels to destination blocks and checked in whole blocks, so a
copy into a mip smaller than one block passes. A copy that fails is dropped and
logged ("Dropped a copy outside a trimmed image"). It is not re-uploaded from
guest memory: copy sources are GPU-written images, so guest memory is not
authoritative for them. Copies between untrimmed images pass unchecked because
rescaled images carry copies in scaled texels that exceed the guest size;
trimmed images are never rescaled (rescaleable needs a single level). Item 170
point 2, tests `[trimmed_copies]` in `src/tests/video_core/trimmed_image_copies.cpp`:
the Mario Kart World BC6H array (8192x8192, 68 layers, 12 levels) with level
offsets 2 and 3 against an independent level size table, legal edge copies down
to 1x1, BC6H to R32G32B32A32_UINT, ASTC 8x8, sixteen invalid remaps, four
copies Vulkan rejects at the smallest levels and the trimmed staging size. Not
yet observed on a GPU. GPU writes into dropped levels are lost, which can show
as lower detail only where a game samples them.

Review R1 of item 170 (2026-12-04) closed three of the gaps found earlier:

- Joins keep what they cannot copy. JoinImages deletes a GPU-modified overlap
  after copying it into the new image. When the new image or the overlap is
  trimmed and HostCopiesComplete (util.cpp) finds that HostImageCopies would
  drop a copy, or the runtime's CanCopyHostFormats vetoes the pair, the overlap
  stays registered and both images list each other in overlapping_images; the
  new image gets neither GpuModified nor the overlap's tick. Deleting it would
  lose GPU-written data that guest memory does not hold.
- AddImageAlias gives trimmed aliases with the same block dimensions extents in
  texels, and does not alias a trimmed image to one with other block
  dimensions (the alias copy builder has no unit that fits both sides).
- The Vulkan runtime compares host formats when either side is trimmed:
  CanCopyHostFormats requires the same texel block size and extent
  (vkuFormatTexelBlockSize, vkuFormatTexelBlockExtent), so a trimmed ASTC image
  decoded to RGBA8 no longer meets BC6H in vkCmdCopyImage. CopyImage returns
  without a copy on a veto; JoinImages checks first, so the source survives.
  Untrimmed pairs pass unchecked as before.

Tests in `[trimmed_copies]`: texture_cache_lifetime.cpp drives JoinImages with
an untrimmed, a trimmed and a trimmed two-level source and a vetoed pair;
trimmed_image_copies.cpp checks the texel extents of trimmed ASTC aliases, the
cross-block refusal and HostCopyCompatible on six format pairs. Against the
previous commit the join and alias tests failed with 14 assertions (source
deleted, copy reported, texel extents in blocks, cross-block alias accepted);
HostCopyCompatible is new with the change.

Review R3 of item 170 (2026-12-04) replaced the all-or-nothing rule of R2 with
a per-pair state, checked against a reference model:

- AddImageAlias emits a copy only for levels both host images hold (guest level
  at or above each side's host_level_offset). A level one side trims on purpose
  is not a gap, so HostCopiesComplete stays strict and two images trimmed alike
  (the ASTC fixture: 4 levels, both from level 2) get 2 complete copies instead
  of 4 of which 2 always failed. Images without a shared host level are not
  aliased.
- CopyImage still records nothing for an incomplete pair and returns false
  (CanCopyCompletely, as in R2). With the builder filter an incomplete alias
  pair is a host-format veto or a bytes-per-block mismatch, which has no region
  the host could copy; alias extents are the smaller level on both sides, so
  CopyFitsBoth does not drop single regions. Recording such pairs anyway left
  the model test green and was dropped.
- Each AliasedImage keeps copied_tick and copied_completely: the source tick it
  last copied and whether that copy was complete. SynchronizeAliases copies only
  sources newer than both the image and copied_tick, oldest first. The image
  takes the newest tick of its complete pairs, capped below the oldest
  incomplete pair that is newer than the image, so a vetoed or partial source
  keeps the image visibly behind it. GpuModified comes from complete pairs.
  A later sync without new writes finds every pair copied and records nothing.
- The join alias branch does the same per pair: a complete pair sets the tick
  and GpuModified (GpuModified was missing before, also at 7f7d40fb99), an
  incomplete one caps the new image's tick below its source after the loop.
  The join leaves copied_tick at zero: the first sync tries the vetoed pair
  once more, records nothing and stores it.

Limits: the tick is per image, so after a capped sync the image's own content
from complete pairs looks older than it is; images linked only to the capped
image and not to the newer source will not copy it. A join that deletes a non-alias overlap
and also meets a stale alias caps the new image below the alias, so the
deleted overlap's newer content is marked older. An image capped this way walks
its aliases on every sync until it or a source is written again.

Test: "TextureCache: alias syncs keep every trimmed level current or older than
its source" in texture_cache_lifetime.cpp models content version, tick and
GpuModified per image and level (five targeted sequences, 300 random seeds).
After every sync each present level holds the newest version or no copyable
image holds that version and some holder is newer; changed content needs
GpuModified; the tick is not below the lower of the newest version held and
the oldest image with other content minus one; a repeated sync copies nothing.
The model's images carry real layer strides: TrimmedLevelsInfo subtracts the
trimmed levels from layer_stride and wraps at zero (a 4 GiB upload read), which
a hand-built ImageInfo with stride 0 reaches, and a TIC whose layer needs more
than 32 bits (see review R4 below). With real strides, images of different level
counts are bad overlaps (IsLayerStrideCompatible), not aliases, so each random
seed uses one level count. Red on 1f6273f82a (R3 findings)
and on 7f7d40fb99 (R1/R2 findings); each part of the fix reverted alone turns
it red (logs in the item 170 cpu-guards folder).
AddImageAlias checks the trimmed case in one branch: different block extents
refuse the alias, equal ones clear the compressed flags so copies use texels.
The R1 form folded `!trimmed &&` into the block-size test and left six
equivalent mutants.

Review R4 of item 170 (2026-12-05) tied the cached copy to the target's
content and closed the 32-bit layer stride:

- copied_tick said "this source's content is in the target" and survived every
  rewrite of the target. A CPU upload into the target (full or partial) after
  a complete copy from A, with an older vetoed B capping the target's tick,
  overwrote A's levels from guest memory, and the next sync skipped A because
  copied_tick still matched. ImageBase::ForgetAliasCopies zeroes copied_tick of
  every alias of an image; RefreshContents calls it before any upload path
  (partial pages, sparse layers and tiles, chunked, trimmed and accelerated
  uploads, and the queue of an async decode or unswizzle), and TickAsyncDecode
  and TickAsyncUnswizzle call it again when the deferred data lands, since a
  sync can copy in between. Zeroing instead of storing a target version: the
  only reader is the `copied_tick < tick` test, and zero makes every source
  newer than the target a copy candidate again, which a version compare would
  also do, with one field fewer. Paths that rewrite the target and also bump its
  tick (DMA image copies through PrepareImage, render target writes through
  MarkModification) need nothing: a newer target skips older sources anyway.
  DeleteImage erases the aliases of the removed image from every partner, so
  a replacement in the same slot starts with fresh entries.
- IsValidEntry rejects a block-linear TIC whose single layer needs more than
  32 bits (LayerStrideFits: the level sizes summed in 64 bits exceed the u32
  layer_stride the ImageInfo constructor computed). Such a layer wraps
  layer_stride, and with it the trimmed upload's source offset per layer, the
  trimmed staging size and the base layer offset of CreateImageView. Rejecting
  is one check in front of every sampled image; carrying the stride in 64 bits
  would touch ImageInfo, the trim helpers, MapSizeBytes and both upload paths
  for layers no game is known to use. The whole image is a different matter
  (review R5 below). The
  rejected view is the null view. A BC6H array of 61440x61440, 2 layers,
  4 levels and 1-GOB blocks has a 0x12ad40000-byte layer (stored as
  0x2ad40000) and is rejected; 30720x30720 or one level fits. A 2048x2048
  RGBA32F volume with blocks 2 GOBs wide, 4 tall and 4 deep is rejected at
  depth 112 (7 GiB, stored as 3 GiB) and accepted at depth 56, so each GOB
  shift of the 64-bit sum is checked against a wrapped stride. Mario Kart
  World's 8192x8192x68 array has a layer below 4 GiB and is still accepted.

The alias model gained CPU writes and image replacement. A CPU write marks the
image CpuModified (whole) or one written page (partial, for untrimmed tracked
images); the next sync must upload exactly the levels the written range
touches, stamped with a new upload version. Removal goes through UntrackImage,
UnregisterImage and DeleteImage; an older, not GPU-modified alias must then
be re-read from guest memory (DeleteImage marks it CpuModified). Model limits:
a CPU write reaches only the one image, not every image over the same pages,
so the model settles pending CPU writes before it creates or removes an image
(a new image reads guest memory, which holds them already). An upload is guest
content, not a GPU version: aliases do not copy it, so it does not raise the
newest version others must hold, and a level whose version is at least as old
as the newest counts as current. Two more tick facts of the production cap are
accepted: a holder of the newest version whose format this image cannot copy
and whose tick is exactly this image's tick minus one was capped by this image
(both are behind each other, which one tick per image cannot express); and an
image keeps a cap set by a source that was deleted since, until its next write
or sync changes its tick, so the lower tick bound is not checked in between.
Red on ea89999c35 in the full and the partial upload sequences and in a random
seed; also red with only the RefreshContents call removed. The model drives
neither async decode nor async unswizzle; two separate sections land a
finished decode and an unswizzle batch through TickAsyncDecode and
TickAsyncUnswizzle directly (the test runtime's AsyncBuffer is its staging
map) after a sync copied the alias, and expect the next sync to copy it again.
CopyImage reports success without copying when either image is an unwritten
sparse image or only one side holds opaque ASTC: guest memory holds the data,
so the target takes the source's tick instead of being capped below it (own
test case). A join whose GPU-written source cannot be copied completely lists
both images in each other's overlapping_images (checked in the trimmed join
test).

Still open from before issue 170: between untrimmed compressed aliases
AddImageAlias still gives extents in blocks, so larger levels copy only a
sixteenth of the level (1/64 for ASTC 8x8 decoded to RGBA8). Changing it
touches every compressed alias and needs a GPU check first.

Review R5 of item 170 (2026-12-05): a layer that fits 32 bits does not make
the image fit. The guest, unswizzled and converted sizes were u32 products of
layer_stride and layers, so arrays past 4 GiB wrapped: 64 layers of 64 MiB to
zero, two layers of 0xe1000000 to 0xc2000000, and the 8192x8192x68 BC6H array
(0x16aabe800 bytes with 1-GOB blocks; Mario Kart World logged 0x16ad80000) to
0x6aabe800. Registration, CPU write tracking, the page table entries and the
upload then covered only the wrapped part, or nothing. The sizes are now u64
from the multiply on (CalculateGuestSizeInBytes, CalculateUnswizzledSizeBytes,
CalculateConvertedSizeBytes, MapSizeBytes, the three ImageBase fields), and
every consumer already took u64 or size_t (page iteration, region lookup,
staging buffers, LockMapping, the sparse and continuity checks). The copy and
conversion offsets that accumulate them (UnswizzleBlockLinearImage,
FullDownloadCopies, ConvertImage) and the address differences of TryFindBase
and the 3D right-overlap resolve are size_t or u64 too; the per-layer stride and
the per-level offsets stay u32 behind LayerStrideFits. Widening instead of
rejecting: a real game samples the 5.7 GiB array, and a reject would turn it
into the null view. The trimmed host image stays small (MapSizeBytes counts the
kept levels), so only the guest range grows, not the allocation; untrimmed
arrays past 4 GiB now really allocate that much on the host instead of a
wrapped size. Buffer views keep their u32 buffer_size as before.

TicImageAddress is the one place that turns a TIC into the image's start
address, used by IsValidEntry and CreateImageView. Buffer TICs keep their
address (their layer bitfields overlap the width). Every other TIC must pass
LayerStrideFits, its base layer offset (BaseLayer times layer_stride in 64 bits)
must not exceed the TIC address, and the image from that start must end inside
the 40-bit GPU address space. CreateImageView used to subtract a u32 product,
so a base layer offset past 4 GiB wrapped to a wrong start; a base layer above
address zero underflowed. Test "TextureCache: array descriptors keep their
whole guest range past 4 GiB" covers the two wraps, the trimmed 8192x8192x68
array (guest range, page count and the small trimmed host size), the underflow
and a view at base layer 2 past 4 GiB; all five sections were red on
307993fd95. Only checked on the CPU: a 5.7 GiB guest range now goes through
CPU tracking and the page table at full length on real hardware.

## Preemptive downloads

A CPU read of GPU-written image memory marks the image `forced_flushed` (`GetFlushArea`). With
`preemptive_cpu_reads` on, a later read of a `forced_flushed` image skips the synchronous
`gpu_thread.ReadMemory` and takes the copy the last async download left. That copy is only
current if every GPU write to the image queued a download, so a write to a `forced_flushed`
image queues one: storage writes through `MarkModification(ImageId)`, render targets through
`BindRenderTarget`, blits and copies through `PrepareImage`. Same as Eden 1cd2ecd
(`texture_cache.h` `QueuePreemptiveDownload`), with two differences: `Unbacked` and
`TrimmedLevels` images queue nothing, as in `BindRenderTarget`, because their guest memory is not
what the image holds; and the "already queued" check ignores downloads of retired images, whose
slot id may now name a new image.
