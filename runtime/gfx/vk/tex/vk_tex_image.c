#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_hmap.h"
#include "nvn_tex.h"
#include "tex.h"
#include "vk.h"
#include "vk_defaults.h"
#include "vk_exec.h"
#include "vk_tex_gfx9.h"
#include "vk_tex_internal.h"
#include "platform/platform.h"

// ---------------------------------------------------------------- images
// MKW_TEX_MAX=<texels> (default 1024 on Adreno, 0 = off elsewhere): 2D images of 8192 texels or more lose their top
// levels until they fit. Turnip has no sparseResidencyImage2D, so the game's sparse terrain arrays (8192x8192x68) and
// their 8192x8192 ASTC sources get all their memory: 5.5 GiB of textures at the first race (Odin 2, 10/11/2026) against
// 1.7 GiB on a GPU with sparse images, and the render targets failed after them (black race). The game copies only
// levels 3-11 into the arrays; their top levels were zero without sparse binding anyway. The image's level 0 is NVN level
// drop (VkTexImage.drop); sampling picks its levels from the smaller size as on a smaller texture.
static uint32_t tex_drop(VkImageType type, uint32_t w, uint32_t h, uint32_t levels, uint32_t samples) {
    static int64_t limit = -1;
    if (limit < 0) {
        const char *e = cfg_get("MKW_TEX_MAX");
        VkCtx *c = vk_ctx();
        limit = e && *e ? atoll(e) : c && c->props.vendorID == 0x5143 ? 1024 : 0;
        if (limit > 0) rt_log("vk: textures of 8192 texels or more cut to %lld (MKW_TEX_MAX)", (long long)limit);
    }
    uint32_t side = w > h ? w : h, drop = 0;
    if (limit <= 0 || type != VK_IMAGE_TYPE_2D || samples > 1 || side < 8192) return 0;
    while ((side >> drop) > (uint64_t)limit && drop + 1 < levels && drop < 15) drop++;
    return drop;
}

static VkFormatFeatureFlags features_of(VkFormat f) {
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, f, &p);
    return p.optimalTilingFeatures;
}

static VkImageAspectFlags aspect_of(const TexVkFormat *f) {
    VkImageAspectFlags a = 0;
    if (f->depth) a |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (f->stencil) a |= VK_IMAGE_ASPECT_STENCIL_BIT;
    return a ? a : VK_IMAGE_ASPECT_COLOR_BIT;
}

static int format_compressed(VkFormat f) {   // vkCmdClearColorImage takes no block-compressed format
    return (f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) ||
           (f >= VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK && f <= VK_FORMAT_ASTC_12x12_SFLOAT_BLOCK);
}

// Binds img into the pool memory behind its GPU address (physical pools, virtual pools through the page table) when
// the memory type, alignment and contiguous size allow; 0 otherwise (the caller gives it memory of its own, and a live
// texture at the address hands it its content: entry_of's alias copy, MKW_TEX_ALIAS).
// Not when the Vulkan image needs more bytes than the NVN storage: the driver lays it out for its own GPU (padding,
// and RADV's HTILE / DCC metadata after the texels), and every byte past the storage is another texture's or buffer's,
// which each render, clear or metadata update of this one overwrote (vk_texture_report counts such images).
static int bind_pool_memory(VkCtx *c, Tex *e, VkImage img, uint64_t storage) {
    static volatile int32_t n_spill;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(c->device, img, &req);
    // A Vulkan image larger than its NVN storage overwrites the pool memory after it: AMD lays out a 676x676 D32S8 in
    // 0x2e0170 bytes for NVN's 0x204000, and the minimap's depth wrote into its colour target at +0x204200 (#365,
    // diagnosed by elenotrindade). Any format: RADV's DCC / HTILE metadata follows colour texels as well. Such an image
    // gets memory of its own; MKW_POOL_SPILL=1 binds them all as before.
    static int spill_env = -1;
    if (spill_env < 0) spill_env = cfg_get("MKW_POOL_SPILL") && atoi(cfg_get("MKW_POOL_SPILL"));
    if (req.size > storage && !spill_env) {
        log_limited(&n_spill, "texture %#llx needs %#llx bytes for its Vulkan image, its NVN storage %#llx: not bound "
                    "into its pool memory (it would spill into the next storage; MKW_POOL_SPILL)",
                    (unsigned long long)e->pub.addr, (unsigned long long)req.size, (unsigned long long)storage);
        return 0;
    }
    VkMemSpan sp;
    if (!vk_mem_resolve(e->pub.addr, req.size, &sp) || !sp.alloc || sp.alloc_offset % req.alignment) return 0;
    VmaAllocationInfo info;
    vmaGetAllocationInfo(c->vma, sp.alloc, &info);
    if (!(req.memoryTypeBits >> info.memoryType & 1)) return 0;
    if (vmaBindImageMemory2(c->vma, sp.alloc, sp.alloc_offset, img, NULL) != VK_SUCCESS) return 0;
    e->bound_to = sp.alloc;
    return 1;
}

// MKW_CTL "tex ADDR" (ctl.c): every live texture whose storage covers addr, with the size NVN gives its storage and the
// size of its Vulkan image, which is what a pool-bound image really occupies from its address on; addr 0: every
// pool-bound image whose Vulkan image is larger than its NVN storage (it spills into the memory after it).
void vk_texture_report(uint64_t addr) {
    plat_once(&tex_once, tex_init, NULL);
    plat_rmutex_lock(&tex_lock);
    VkCtx *c = vk_ctx();
    int n = 0, spill = 0;
    for (uint32_t i = 0; i < by_key.cap; i++) {
        const Tex *e = by_key.vals ? by_key.vals[i] : NULL;
        if (!e || !e->pub.image) continue;
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(c->device, e->pub.image, &req);
        uint64_t nsz = e->t.L.size, vsz = e->bound_to ? req.size : nsz, end = e->pub.addr + (vsz > nsz ? vsz : nsz);
        int over = e->bound_to && req.size > nsz;
        spill += over;
        if (addr ? !(addr >= e->pub.addr && addr < end) : !over) continue;
        if (++n > 64) continue;
        uint64_t pa = 0, pa_end = 0;   // a virtual pool's pages: the physical address of the first and last byte
        int virt = vk_mem_virt_phys(e->pub.addr, &pa) && vk_mem_virt_phys(e->pub.addr + nsz - 1, &pa_end);
        VkMemSpan sp;
        int contig = vk_mem_resolve(e->pub.addr, nsz, &sp);
        rt_log("ctl: tex %#llx fmt %#x %ux%ux%u levels %u: nvn %#llx bytes, vulkan %#llx (%s)%s%s%s%s phys %#llx..%#llx%s",
               (unsigned long long)e->pub.addr, e->key.d.format, e->key.d.width, e->key.d.height,
               e->key.d.depth, e->key.d.levels, (unsigned long long)nsz,
               (unsigned long long)req.size, e->bound_to ? "in pool memory" : "own memory", e->pub.gpu_owned ? ", gpu" : "",
               e->pub.mirrored ? ", mirrored" : "", e->released ? ", released" : "", e->sparse ? ", sparse" : "",
               virt ? (unsigned long long)pa : 0ull, virt ? (unsigned long long)pa_end : 0ull,
               contig ? ", one contiguous span" : ", not one span");
    }
    rt_log("ctl: tex %#llx: %d textures listed; %d pool-bound images larger than their storage", (unsigned long long)addr,
           n, spill);
    plat_rmutex_unlock(&tex_lock);
}

// agl's BC4 encoder draws a BC texture's blocks through an RGBA16UI view, one texel per 8-byte block (refs/nxnative
// docs/agents/04-graphics.md, Breath of the Wild and Tears of the Kingdom sections). Vulkan does it with an uncompressed
// view of a BLOCK_TEXEL_VIEW_COMPATIBLE image; EXTENDED_USAGE lets the BC image carry the COLOR_ATTACHMENT usage that
// only such views support. Whether the device takes that combination for this format and shape:
// DCC (colour compression) on Mesa's AMD driver before RDNA3 stays on for a MUTABLE_FORMAT image only when it lists
// its view formats; without a list every render target was uncompressed. smo-recomp perf/dcc-format-list (Radeon 660M,
// RADV): GPU ms per frame median 14.92 -> 13.97. A colour render target lists its own format and its sRGB / UNORM twin,
// and without a twin is not mutable; a target view of another format then uses the image's own (vk_texture_view_format).
// MKW_VK_FORMAT_LIST=0 / 1: off / on; by default on with an integrated GPU.
VkFormat vk_srgb_twin(VkFormat f) {
    static const VkFormat pairs[][2] = {
        {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB}, {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB},
        {VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_FORMAT_A8B8G8R8_SRGB_PACK32}, {VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SRGB},
        {VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SRGB}};
    for (size_t i = 0; i < sizeof pairs / sizeof *pairs; i++)
        if (pairs[i][0] == f || pairs[i][1] == f) return pairs[i][pairs[i][0] == f];
    return VK_FORMAT_UNDEFINED;
}

int vk_format_numeric(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_A2B10G10R10_UINT_PACK32:
        return GFX_TYPE_UINT;
    case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32B32A32_SINT:
        return GFX_TYPE_SINT;
    default: return GFX_TYPE_FLOAT;
    }
}

static int list_storage(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("MKW_VK_FORMAT_LIST_STORAGE");
        on = !e || !*e || atoi(e) != 0;
        if (!on) rt_log("vk: render targets with storage usage do not list their view formats (MKW_VK_FORMAT_LIST_STORAGE=0)");
    }
    return on;
}

static int format_list_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("MKW_VK_FORMAT_LIST");
        on = e && *e ? atoi(e) != 0 : vk_ctx()->props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        rt_log("vk: render targets list their view formats (DCC): %s", on ? "on" : "off");
    }
    return on;
}

VkFormat vk_texture_view_format(const VkTexImage *img, VkFormat want) {
    if (!img->listed || want == img->format || want == img->twin) return want;
    static uint8_t said;
    if (!said) said = 1, rt_log("vk: a target view of format %d over an image listing %d and %d: the image's own format",
                                (int)want, (int)img->format, (int)img->twin);
    return img->format;
}

// Whether the driver takes an image of this format, type, usage, flags and view format list, and the limits its shape
// must fit: the usages each format allows one by one can still be refused together (#174: R8G8_UNORM with STORAGE and
// its sRGB twin, which has no storage, in the list, on Intel's ANV: VK_ERROR_FORMAT_NOT_SUPPORTED and the image made
// anyway), and past the query's maxExtent / maxMipLevels / maxArrayLayers / sampleCounts vkCreateImage fails — with
// the optional usages the image carries, so they are dropped below before it can (VK_IMAGE_USAGE_STORAGE_BIT on a
// format that allows it, the feedback loop).
// Asked once per kind of image, 64 kinds kept: the answer's limits belong to the query's inputs (format, type, tiling,
// usage, flags, whether a view format list rides in pNext — its formats follow the image's own), never to a shape, so
// every shape is compared against the same entry instead of asking again for each new extent, mip count or layer count
// the game's textures have (a 3D texture 256x256x256 does not send the next 32x32x8 back to the driver).
static int usage_ok(const VkImageCreateInfo *ci) {
    struct limits {
        VkFormat f;                   // the query's inputs
        VkImageType t;
        VkImageTiling til;
        VkImageUsageFlags u;
        VkImageCreateFlags fl;
        int list;                     // a VkImageFormatListCreateInfo in pNext
        int ok;                       // VkResult == VK_SUCCESS
        VkExtent3D max_extent;        // what a shape must fit when ok
        uint32_t max_mips, max_layers;
        VkSampleCountFlags samples;
    };
    static struct limits seen[64];
    static int nseen;
    static PlatMutex lk = PLAT_MUTEX_INIT;
    struct limits got = {0};
    int found = 0;
    plat_mutex_lock(&lk);
    for (int i = 0; i < nseen && !found; i++)
        if (seen[i].f == ci->format && seen[i].t == ci->imageType && seen[i].til == ci->tiling &&
            seen[i].u == ci->usage && seen[i].fl == ci->flags && seen[i].list == (ci->pNext != NULL))
            got = seen[i], found = 1;
    plat_mutex_unlock(&lk);
    if (!found) {
        VkPhysicalDeviceImageFormatInfo2 fi = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                                               .pNext = ci->pNext, .format = ci->format, .type = ci->imageType,
                                               .tiling = ci->tiling, .usage = ci->usage, .flags = ci->flags};
        VkImageFormatProperties2 p = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
        got = (struct limits){.f = ci->format, .t = ci->imageType, .til = ci->tiling, .u = ci->usage,
                              .fl = ci->flags, .list = ci->pNext != NULL};
        got.ok = vkGetPhysicalDeviceImageFormatProperties2(vk_ctx()->phys, &fi, &p) == VK_SUCCESS;
        if (got.ok) {
            const VkImageFormatProperties *q = &p.imageFormatProperties;
            got.max_extent = q->maxExtent, got.max_mips = q->maxMipLevels, got.max_layers = q->maxArrayLayers;
            got.samples = q->sampleCounts;
        }
        plat_mutex_lock(&lk);
        if (nseen < 64) seen[nseen++] = got;
        plat_mutex_unlock(&lk);
    }
    return got.ok && ci->extent.width <= got.max_extent.width && ci->extent.height <= got.max_extent.height &&
           ci->extent.depth <= got.max_extent.depth && ci->mipLevels <= got.max_mips &&
           ci->arrayLayers <= got.max_layers &&
           ((VkSampleCountFlags)ci->samples & got.samples) == (VkSampleCountFlags)ci->samples;
}

// UNDEFINED -> GENERAL; new depth / stencil images with memory of their own start cleared (LAS textures.c: the game
// copies depth without stencil, and the stencil of those images must not be whatever the memory held). One aliasing
// pool memory (bound_to) is not cleared, as the colour ones below: the memory is the pool's, zero when the pool was
// made (vk_mem_back.c, MKW_FIX_ZERO) and since then what the game's textures there hold, which a clear of a new
// descriptor of that storage would erase.
void init_image(Tex *e, VkCommandBuffer cb) {
    VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_NONE,
                                .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .image = e->pub.image, .subresourceRange = {e->pub.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
    vkCmdPipelineBarrier2(cb, &di);
    if (e->sparse) {
        // Mapped tiles get zeroed memory separately and may alias another image. Only the private small mips are ours
        // to initialize here: VMA can reuse memory holding another texture's data, even before this image was written.
        if (e->sparse_tail.zero_bytes) {
            VkBuffer zeros;
            void *map = vk_staging(e->sparse_tail.zero_bytes, &zeros, NULL);
            memset(map, 0, (size_t)e->sparse_tail.zero_bytes);
            uint32_t n = (e->pub.levels - e->sparse_tail.first) * e->pub.layers;
            VkBufferImageCopy *regions = calloc(n, sizeof *regions);
            if (!regions) rt_fatal("vk: out of memory for sparse tail initialization");
            uint32_t k = 0;
            for (uint32_t l = e->sparse_tail.first; l < e->pub.levels; l++) {
                uint32_t w = e->pub.width >> l, h = e->pub.height >> l;
                for (uint32_t layer = 0; layer < e->pub.layers; layer++)
                    regions[k++] = (VkBufferImageCopy){.imageSubresource = {e->sparse_tail.aspect, l, layer, 1},
                                                      .imageExtent = {w ? w : 1, h ? h : 1, 1}};
            }
            vkCmdCopyBufferToImage(cb, zeros, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, n, regions);
            barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
            free(regions);
        }
    } else if ((e->f.depth || e->f.stencil) && !e->bound_to) {
        VkClearDepthStencilValue zero = {0.0f, 0};
        VkImageSubresourceRange rg = {e->pub.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearDepthStencilImage(cb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
        barrier(cb, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    } else if (vk_fix_zero() && !e->bound_to && !e->pub.mirrored && !format_compressed(e->f.vk)) {
        // GPU-only storage that got memory of its own starts at zero, as the pool it stands for (vk_memory.c
        // alloc_physical). Images aliasing pool memory are not cleared: that would erase what other textures rendered
        // there; mirrored images are uploaded from their storage on first use.
        VkClearColorValue zero = {0};
        VkImageSubresourceRange rg = {e->pub.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearColorImage(cb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
        barrier(cb, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    }
}

// 1 when no ASTC block of the storage can produce alpha below 1: every block is a void-extent block with alpha
// 0xffff or uses one partition (or several of one class, CEM selector 0) with a colour endpoint mode without alpha
// (CEM 0-3, 6-9, 11). Anything else (alpha modes 4, 5, 10, 12-15, mixed classes, reserved blocks) counts as alpha;
// blocks of zeros are layout padding, and storage of only zeros (not loaded yet) is not taken as opaque. Khronos Data Format Specification 1.3, ASTC section (block mode, CEM).
#define ASTC_ALPHA_CEM (1u << 4 | 1u << 5 | 1u << 10 | 1u << 12 | 1u << 13 | 1u << 14 | 1u << 15)
static int astc_opaque(const uint8_t *p, uint64_t size) {
    int any = 0;
    static const uint16_t alpha_cem = ASTC_ALPHA_CEM;
    for (uint64_t at = 0; at + 16 <= size; at += 16) {
        uint64_t lo, hi;
        memcpy(&lo, p + at, 8), memcpy(&hi, p + at + 8, 8);
        if ((lo & 0x1ff) == 0x1fc) {   // void extent: RGBA as four u16 in the top 64 bits
            if ((hi >> 48) != 0xffff) return 0;
            continue;
        }
        if (!lo && !hi) continue;   // layout padding between rows and levels
        if (!(lo & 0x7ff)) return 0;   // reserved block mode: the error colour
        unsigned parts = (unsigned)((lo >> 11) & 3) + 1, cem;
        if (parts == 1) cem = (unsigned)((lo >> 13) & 15);
        else if (((lo >> 23) & 3) == 0) cem = (unsigned)((lo >> 25) & 15);
        else return 0;
        if (alpha_cem >> cem & 1) return 0;
        any = 1;
    }
    return any;
}

// 1 when every block of the storage decodes to alpha 255 (tex_astc.c, from each block's endpoints): the blocks
// astc_opaque takes as alpha because of their colour endpoint mode may still hold alpha 1 everywhere (728 of 768 ASTC
// images of the race stayed BC7 for their modes, bc1r; 552 of them decode to alpha 1, bca1). Decoding every texel took
// 5.4 s of the load on the replay thread (bca2). Storage is block-linear, but every 16 bytes is still one block.
// MKW_TEX_MAKE_FAST (default 1; "ab" to measure): a large storage's check spread over the ASTC decode pool
// (astc_mt_for), the caller taking part and waiting, so the answer and the moment the storage is read stay the same
// (MKW_TEX_MAKE_CHECK in a race: 6,144 checks, none different from the serial one, 20/11/2026). In a race this check
// was ~60% of making textures on the replay thread: 996 of 1,646 ms (7,168 ASTC images, pcmake, 20/11/2026), in bursts
// behind the slow precheck passes. In-race A/B (two races): the check 5.6-5.8 -> 2.4-2.9 ms and making textures
// 9.5-10.3 -> 6.1-6.9 ms per 60 frames; the frame within noise (-0.21 / +0.21 ms, medians -0.01 / -0.02).
typedef struct { const uint8_t *p; int bw, bh; volatile int32_t any, fail; } AlphaJob;
#define ALPHA_RANGE 1024   // blocks per range (16 KiB)
static int make_fast = -1;

// Blocks [at, end) of astc_alpha_one's test: 0 at the first block that may decode below alpha 1 (or once *fail is set
// by another range); *any set by a block that is not padding.
static int alpha_range(const uint8_t *p, uint64_t at, uint64_t end, int bw, int bh, int *any, volatile int32_t *fail) {
    for (; at + 16 <= end; at += 16) {
        if (fail && !((at >> 4) & 63) && __atomic_load_n(fail, __ATOMIC_RELAXED)) return 0;
        uint64_t lo, hi;
        memcpy(&lo, p + at, 8), memcpy(&hi, p + at + 8, 8);
        if (!lo && !hi) continue;   // layout padding; only zeros: not loaded yet, not opaque
        *any = 1;
        // a single partition (or one class) without an alpha mode needs no decode (astc_opaque's test)
        if ((lo & 0x1ff) != 0x1fc && (lo & 0x7ff)) {
            unsigned parts = (unsigned)((lo >> 11) & 3) + 1, cem = 16;
            if (parts == 1) cem = (unsigned)((lo >> 13) & 15);
            else if (((lo >> 23) & 3) == 0) cem = (unsigned)((lo >> 25) & 15);
            if (cem < 16 && !(ASTC_ALPHA_CEM >> cem & 1)) continue;
        }
        if (!astc_block_alpha_one(p + at, (uint32_t)bw, (uint32_t)bh)) return 0;
    }
    return 1;
}

static void alpha_job(void *arg, uint32_t i0, uint32_t i1) {
    AlphaJob *j = arg;
    for (uint32_t i = i0; i < i1 && !__atomic_load_n(&j->fail, __ATOMIC_RELAXED); i++) {
        int any = 0;
        if (!alpha_range(j->p, (uint64_t)i * ALPHA_RANGE * 16, (uint64_t)(i + 1) * ALPHA_RANGE * 16, j->bw, j->bh, &any,
                         &j->fail))
            __atomic_store_n(&j->fail, 1, __ATOMIC_RELAXED);
        if (any) __atomic_store_n(&j->any, 1, __ATOMIC_RELAXED);
    }
}

static int astc_alpha_one_(const uint8_t *p, uint64_t size, int bw, int bh);

// MKW_ALPHA_CACHE (default 0; "ab"): astc_alpha_one's answers kept by the storage's hash (XXH3, vk_texpre_hash), its
// size and block size, so a texture made again from the same bytes (a pool imported again, an entry evicted and made
// again) reads its answer instead of decoding its alpha blocks. 1.8.0 GP, boot to the race's end (wws-1..3,
// 01/12/2026): ~8,800 images made, ~2,650 of them decoded, 572-613 ms in all, ~220 us each, the bulk of the ~80 us a
// new texture took in the replay's slow precheck passes (138 made in 10.9 ms). The hash reads the bytes once; the
// decode reads them and decodes every alpha-mode block. TRACE=perf: hits counted on the "ASTC BC1" lines.
#define ALPHA_CACHE 16384u
static struct { uint64_t h, size; uint8_t bw, bh, one, used; } alpha_cache[ALPHA_CACHE];
static PlatMutex alpha_lock = PLAT_MUTEX_INIT;
static volatile int64_t alpha_hits, alpha_misses;
static int alpha_cache_k = -1;

// MKW_ALPHA_CACHE_FILE (default 1, with MKW_ALPHA_CACHE): the answers kept in <game dir>/astc-alpha-cache.bin across
// launches. Each is the answer for those exact bytes (hash, size and block size), so a texture of any launch, version
// or course reads it again; within one launch 67 % of the checks hit (boot and one race), 89 % over a full Grand Prix
// (acache*, acache-watch, 01/12/2026), the misses ~360 ms of decoding a session, at loads and race starts. Read once at
// the first check; written by a thread of its own every 30 s with new answers (the PS5's file writes can block for
// seconds: never on the replay thread).
static volatile int alpha_dirty;   // alpha_lock: answers since the last write
static void alpha_saver(void *arg) {
    (void)arg;
    plat_thread_background();
    plat_thread_priority(PLAT_PRIO_LOWEST);
    char path[1024];
    snprintf(path, sizeof path, "%s/astc-alpha-cache.bin", cfg_game_dir());
    static uint8_t buf[16 + ALPHA_CACHE * 24];
    for (;;) {
        plat_sleep_ms(30000);
        plat_mutex_lock(&alpha_lock);
        if (!alpha_dirty) { plat_mutex_unlock(&alpha_lock); continue; }
        alpha_dirty = 0;
        uint32_t n = 0;
        memcpy(buf, "MKWALPH1", 8);
        for (uint32_t i = 0; i < ALPHA_CACHE; i++) {
            if (!alpha_cache[i].used) continue;
            uint8_t *o = buf + 16 + (size_t)n * 24;
            memcpy(o, &alpha_cache[i].h, 8), memcpy(o + 8, &alpha_cache[i].size, 8);
            o[16] = alpha_cache[i].bw, o[17] = alpha_cache[i].bh, o[18] = alpha_cache[i].one;
            memset(o + 19, 0, 5);
            n++;
        }
        memcpy(buf + 8, &n, 4), memset(buf + 12, 0, 4);
        plat_mutex_unlock(&alpha_lock);
        if (!plat_file_write_atomic(path, buf, 16 + (size_t)n * 24)) rt_log("vk: cannot write %s", path);
    }
}
static void alpha_file_load(void) {
    static int done;
    if (__atomic_load_n(&done, __ATOMIC_ACQUIRE)) return;
    plat_mutex_lock(&alpha_lock);
    if (done) { plat_mutex_unlock(&alpha_lock); return; }
    __atomic_store_n(&done, 1, __ATOMIC_RELEASE);
    plat_mutex_unlock(&alpha_lock);
    if (!rt_knob("ALPHA_CACHE_FILE", "1")) return;
    char path[1024];
    snprintf(path, sizeof path, "%s/astc-alpha-cache.bin", cfg_game_dir());
    uint64_t sz = 0;
    uint8_t *d = plat_file_read(path, &sz);
    uint32_t n = 0, got = 0;
    if (d && sz >= 16 && !memcmp(d, "MKWALPH1", 8)) {
        memcpy(&n, d + 8, 4);
        if (n > ALPHA_CACHE || 16 + (uint64_t)n * 24 > sz) n = 0;
        plat_mutex_lock(&alpha_lock);
        for (uint32_t k = 0; k < n; k++) {
            const uint8_t *e = d + 16 + (size_t)k * 24;
            uint64_t h, size;
            memcpy(&h, e, 8), memcpy(&size, e + 8, 8);
            uint32_t i0 = (uint32_t)(h ^ h >> 32) % ALPHA_CACHE;
            for (uint32_t j = 0, i = i0; j < 8; j++, i = (i + 1) % ALPHA_CACHE)
                if (!alpha_cache[i].used) {
                    alpha_cache[i].h = h, alpha_cache[i].size = size, alpha_cache[i].bw = e[16], alpha_cache[i].bh = e[17];
                    alpha_cache[i].one = e[18], alpha_cache[i].used = 1;
                    got++;
                    break;
                }
        }
        plat_mutex_unlock(&alpha_lock);
    }
    free(d);
    rt_log("vk: ASTC alpha answers from %s: %u (MKW_ALPHA_CACHE_FILE)", path, got);
    if (!plat_thread_spawn(alpha_saver, NULL, "alpha cache", 0)) rt_log("vk: MKW_ALPHA_CACHE_FILE: no thread, not written");
}

static _Thread_local struct { const void *p; uint64_t n, h; uint32_t ep; } th_hash;   // (ep: only this submission's)
void tex_hash_note(const void *p, uint64_t n, uint64_t h) { th_hash.p = p, th_hash.n = n, th_hash.h = h, th_hash.ep = submit_epoch; }
uint64_t tex_hash_take(const void *p, uint64_t n) {
    if (th_hash.p == p && th_hash.n == n && p && th_hash.ep == submit_epoch) {
        th_hash.p = NULL;
        return th_hash.h;
    }
    return vk_texpre_hash(p, n);
}

static void alpha_file_load(void);
static int astc_alpha_one(const uint8_t *p, uint64_t size, int bw, int bh) {
    if (alpha_cache_k < 0) alpha_cache_k = rt_knob("ALPHA_CACHE", "0");
    if (!RT_KNOB_ON(alpha_cache_k) || !size) return astc_alpha_one_(p, size, bw, bh);
    alpha_file_load();
    // Reuse a hash already taken on this thread for the same submission (MKW_PRECHECK_MAKE's make_range hashed the
    // storage just before create_tex) and keep it noted for MKW_ARM_DEFER on the serial path.
    uint64_t h = tex_hash_take(p, size);
    tex_hash_note(p, size, h);
    uint32_t i0 = (uint32_t)(h ^ h >> 32) % ALPHA_CACHE;
    plat_mutex_lock(&alpha_lock);
    for (uint32_t k = 0, i = i0; k < 8; k++, i = (i + 1) % ALPHA_CACHE)
        if (alpha_cache[i].used && alpha_cache[i].h == h && alpha_cache[i].size == size && alpha_cache[i].bw == bw &&
            alpha_cache[i].bh == bh) {
            int one = alpha_cache[i].one;
            plat_mutex_unlock(&alpha_lock);
            __atomic_add_fetch(&alpha_hits, 1, __ATOMIC_RELAXED);
            return one;
        }
    plat_mutex_unlock(&alpha_lock);
    int one = astc_alpha_one_(p, size, bw, bh);
    __atomic_add_fetch(&alpha_misses, 1, __ATOMIC_RELAXED);
    plat_mutex_lock(&alpha_lock);
    uint32_t i = i0;   // a free one of the 8, else the first (replaced)
    for (uint32_t k = 0, j = i0; k < 8; k++, j = (j + 1) % ALPHA_CACHE)
        if (!alpha_cache[j].used) { i = j; break; }
    alpha_cache[i].h = h, alpha_cache[i].size = size, alpha_cache[i].bw = (uint8_t)bw, alpha_cache[i].bh = (uint8_t)bh;
    alpha_cache[i].one = (uint8_t)one, alpha_cache[i].used = 1;
    alpha_dirty++;
    plat_mutex_unlock(&alpha_lock);
    return one;
}

static int astc_alpha_one_(const uint8_t *p, uint64_t size, int bw, int bh) {
    if (make_fast < 0) make_fast = rt_knob("TEX_MAKE_FAST", "1");
    uint64_t blocks = size / 16;
    if (RT_KNOB_ON(make_fast) && blocks >= 4 * ALPHA_RANGE) {
        AlphaJob j = {.p = p, .bw = bw, .bh = bh};
        uint32_t n = (uint32_t)((blocks + ALPHA_RANGE - 1) / ALPHA_RANGE);
        if (size % (ALPHA_RANGE * 16)) {   // the last, partial range here
            int any = 0;
            if (!alpha_range(p, (uint64_t)(n - 1) * ALPHA_RANGE * 16, size, bw, bh, &any, NULL)) return 0;
            if (any) j.any = 1;
            n--;
        }
        if (!n || astc_mt_for(alpha_job, &j, n, 1)) return !j.fail && j.any;
    }   // small, or the pool busy: alone, as before
    int any = 0;
    return alpha_range(p, 0, size, bw, bh, &any, NULL) && any;
}

// MKW_ASTC_BC1_ALPHA (diagnosis; default 0, N logs that many textures): ASTC bytes about to be decoded into a BC1
// image (BC1 RGB, no alpha) checked for blocks that decode below alpha 1, whose alpha the image then loses. An image
// becomes BC1 when every block decoded to alpha 1 at its creation, and blocks of zeros (not loaded yet) pass that
// test: a texture made before its data came in, or its storage reused for other data, could get alpha later. Counted
// per upload and per distinct texture; the bytes are the staging the decoder reads, so this sees what the GPU decodes.
void vk_astc_bc1_alpha_note(uint64_t addr, const uint8_t *src, size_t size, uint32_t bw, uint32_t bh, const char *path) {
    static int lines = -1;
    static volatile int64_t ups, ups_alpha, blocks, blocks_alpha;
    static volatile int32_t ntex;
    static uint64_t seen[2048];   // textures with alpha blocks (open addressing; full: counted, not remembered)
    static PlatMutex lock = PLAT_MUTEX_INIT;
    if (lines < 0) lines = cfg_get("MKW_ASTC_BC1_ALPHA") ? atoi(cfg_get("MKW_ASTC_BC1_ALPHA")) : 0;
    if (lines <= 0 || !src || bw < 4 || bh < 4) return;
    uint64_t nb = 0, na = 0;
    for (size_t at = 0; at + 16 <= size; at += 16) {
        uint64_t lo, hi;
        memcpy(&lo, src + at, 8), memcpy(&hi, src + at + 8, 8);
        if (!lo && !hi) continue;   // padding, or not loaded: decodes as the error colour, opaque
        nb++;
        if ((lo & 0x1ff) == 0x1fc) {   // void extent: alpha in the top u16
            na += (hi >> 48) != 0xffff;
            continue;
        }
        if (!(lo & 0x7ff)) continue;   // reserved: the error colour
        unsigned parts = (unsigned)((lo >> 11) & 3) + 1, cem = 16;
        if (parts == 1) cem = (unsigned)((lo >> 13) & 15);
        else if (((lo >> 23) & 3) == 0) cem = (unsigned)((lo >> 25) & 15);
        if (cem < 16 && !(ASTC_ALPHA_CEM >> cem & 1)) continue;
        na += !astc_block_alpha_one(src + at, bw, bh);
    }
    __atomic_add_fetch(&ups, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&blocks, (int64_t)nb, __ATOMIC_RELAXED);
    if (!na) return;
    int64_t u = __atomic_add_fetch(&ups_alpha, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&blocks_alpha, (int64_t)na, __ATOMIC_RELAXED);
    int fresh = 0;
    plat_mutex_lock(&lock);
    uint32_t i = (uint32_t)((addr * 0x9e3779b97f4a7c15ull) >> 53), probes = 0;
    while (seen[i] && seen[i] != addr && ++probes < 2048) i = (i + 1) & 2047;
    if (probes < 2048 && !seen[i]) seen[i] = addr, fresh = 1;
    plat_mutex_unlock(&lock);
    int32_t t = fresh ? plat_inc32(&ntex) : __atomic_load_n(&ntex, __ATOMIC_RELAXED);
    if (fresh && t <= lines)
        rt_log("vk: ASTC BC1 alpha: texture %#llx (%s, ASTC %ux%u): %llu of %llu blocks decode below alpha 1 into a BC1 "
               "image, which drops it (f%llu)", (unsigned long long)addr, path, bw, bh, (unsigned long long)na,
               (unsigned long long)nb, (unsigned long long)vk_exec_presented);
    if (fresh || u % 256 == 0)
        rt_log("vk: ASTC BC1 alpha: %d textures, %lld of %lld uploads into BC1 images with alpha (%lld of %lld blocks)", t,
               (long long)u, (long long)ups, (long long)blocks_alpha, (long long)blocks);
}

// Texture memory made before play (MKW_VK_TEX_POOL_MIN=<blocks>, default half the VRAM up to 8, 0 off; by default on
// discrete GPUs only, a value set makes it on any): a pool of fixed 256 MiB blocks, that many of them allocated at
// start on a thread of their own, takes the textures of its memory type.
// On a GTX 1050 Ti the race load spent 79-93 % of a 2.2 s frame on the replay thread in vkAllocateMemory: VMA's
// default pools, over the driver's budget (which counts the imported host memory), give every texture its own
// allocation (VmaBlockVector::AllocatePage), and a pool whose blocks are made on demand only moved that time into
// CreateBlock (wslow3, wslow4, 06/11/2026). A pool with an explicit block size never falls back to dedicated memory;
// with its blocks made ahead the load only suballocates. An image the pool cannot hold takes the default path.
// 8 blocks: the two long frames after «VALE» 2 642 + 2 471 ms → 1 661 + 1 476 (wtp8 / wtp0); race the same (wtp8r 49
// ms, wres1 48).
#define TEX_POOL_BLOCK (256ull << 20)
static VmaPool tex_pool;              // set once its blocks exist (tex_pool_main)
static uint32_t tex_pool_type;
static PlatThread *tex_pool_thread;
#ifdef MKW_PS5_NATIVE
static VmaPool mir_pools[VK_MAX_MEMORY_TYPES];
#endif
static void rt_reserve_stop(void);   // below vma_image's reserve
static void rt_recycle_stop(void);   // below: MKW_RT_RECYCLE's kept targets go, and none are kept after

static void tex_pool_main(void *arg) {
    plat_thread_background();   // off the frame's fast cores (MKW_FAST_CORES)
    int blocks = (int)(intptr_t)arg;
    VkCtx *c = vk_ctx();
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                            .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {1024, 1024, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    uint32_t type;
    VmaPool pool = NULL;
    uint64_t t0 = plat_now_ns();
    if (vmaFindMemoryTypeIndexForImageInfo(c->vma, &ci, &ai, &type) == VK_SUCCESS) {
        VmaPoolCreateInfo pi = {.memoryTypeIndex = type, .blockSize = TEX_POOL_BLOCK, .minBlockCount = (size_t)blocks};
        if (vmaCreatePool(c->vma, &pi, &pool) != VK_SUCCESS) pool = NULL;
    }
    rt_log("vk: texture pool: %s (%d blocks of %llu MiB, memory type %u, %.0f ms; MKW_VK_TEX_POOL_MIN)",
           pool ? "made" : "failed", blocks, (unsigned long long)(TEX_POOL_BLOCK >> 20), type, (plat_now_ns() - t0) / 1e6);
    if (!pool) return;
    __atomic_store_n(&tex_pool_type, type, __ATOMIC_RELAXED);
    __atomic_store_n(&tex_pool, pool, __ATOMIC_RELEASE);
}

// The texture pool's blocks and what is allocated in them (0 0 without a pool): its blocks are never given back, so
// the difference is VRAM only textures of its memory type can use (the "mem: vram" line's slack, vr1 21/11/2026).
void vk_tex_pool_stats(uint64_t *block_bytes, uint64_t *alloc_bytes) {
    VkCtx *c = vk_ctx();
    VmaPool pool = __atomic_load_n(&tex_pool, __ATOMIC_ACQUIRE);
    VmaStatistics s = {0};
    if (c && pool) {
        vmaGetPoolStatistics(c->vma, pool, &s);
        *block_bytes = s.blockBytes, *alloc_bytes = s.allocationBytes;
        return;
    }
    uint64_t bb = 0, ab = 0;
#ifdef MKW_PS5_NATIVE
    if (c) {
        for (uint32_t i = 0; i < VK_MAX_MEMORY_TYPES; i++) {
            VmaPool mp = __atomic_load_n(&mir_pools[i], __ATOMIC_ACQUIRE);
            if (!mp) continue;
            vmaGetPoolStatistics(c->vma, mp, &s);
            bb += s.blockBytes, ab += s.allocationBytes;
        }
    }
#endif
    *block_bytes = bb, *alloc_bytes = ab;
}

void vk_tex_pool_start(void) {
    VkCtx *c = vk_ctx();
    const char *e = cfg_get("MKW_VK_TEX_POOL_MIN");
    // A value set by hand makes the pool on any GPU: the discrete GPUs' memory paths tried on an integrated one (the
    // AMD discrete device losses of issues #4 and #5 happened with it, on a path no integrated GPU runs).
    if (!c || (c->props.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU && !(e && *e))) return;
    VkDeviceSize vram = 0;
    for (uint32_t h = 0; h < c->mem_props.memoryHeapCount; h++)
        if (c->mem_props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT && c->mem_props.memoryHeaps[h].size > vram)
            vram = c->mem_props.memoryHeaps[h].size;
    int blocks = e && *e ? atoi(e)
                         : (int)vk_default_tex_pool_blocks(
                               c->props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, vram >> 20);
    if (blocks <= 0) return;
    tex_pool_thread = plat_thread_new(tex_pool_main, (void *)(intptr_t)blocks, "vk tex pool");
    if (!tex_pool_thread) rt_log("vk: texture pool: no thread");
}

// All images are gone and the device is idle. A pool must be destroyed before VMA's allocator; its creator may
// still be allocating the minimum blocks when a short probe shuts down, so join it before taking the pool away.
void vk_tex_pool_stop(void) {
    if (tex_pool_thread) {
        plat_thread_join(tex_pool_thread);
        tex_pool_thread = NULL;
    }
    VmaPool pool = __atomic_exchange_n(&tex_pool, NULL, __ATOMIC_ACQ_REL);
    if (pool) vmaDestroyPool(vk_ctx()->vma, pool);
    rt_recycle_stop();   // (before the reserve's pools: kept targets may live in them)
    rt_reserve_stop();
}

// Render targets of GPU-only pools that take their own memory (they cannot alias their pool's) go first to a reserve
// of their own: a VMA pool per memory type with fixed blocks, its minimum never given back, so what one target frees is
// there for the next and the textures can neither take it nor cut it up. mem7 (29/11/2026, Radeon 660M with
// MKW_GPU_MEM_LIMIT=4096): at the 2nd race's load the device-local type held 10-170 MiB free in 426-913 ranges, none
// over 5.7 MiB, and 9 targets of 0.9-3.5 MB found no room: the scene black under the HUD. The idea is a PS5 port's of
// this code (discussion #944: large buffers from pieces of one reserved range). A target larger than a block, or with
// the reserve full, takes the default path. MKW_VK_RT_RESERVE=<MiB> (0: off); the default is vk_default_rt_reserve_mib
// of the heap's budget.
// On the PS5, 64 MiB blocks hold the 55.7 MiB 3072x3072x3 D16 shadow map (created 1,885 times in ko-bo2, which
// bypassed a 32 MiB block) and pack two 20-29 MiB dynamic-resolution targets per block with less internal slack.
#ifdef MKW_PS5_NATIVE
#define RT_BLOCK (64ull << 20)
#else
#define RT_BLOCK (32ull << 20)
#endif
static VmaPool rt_pools[VK_MAX_MEMORY_TYPES];
// MKW_RT_SMALL (default 0, 1 in the PS5 profile): targets of RT_SMALL_MAX or less out of rt_pool's large blocks: those over
// RT_SMALL_OWN each in memory of its own size, the rest packed in blocks of RT_SMALL_BLOCK, none kept. A block goes back to the system only once it is
// empty: with 4 players (10-21/12/2026, 1.9.0) rt_pool held 11-14 blocks, 704-896 MiB, for 39-50 live targets of
// 104-137 MiB, 7-12 of the blocks under a quarter full, and nothing evicts a render target. 3 players ran out of memory
// in the third race (issue 119). The dynamic resolutions' targets are 4-15 MiB, the large ones 19-56.
// Packing them all in 32 MiB blocks was not enough (3 players, 22/12/2026): the race's start has 146 targets, the 39 that
// live on (104 MiB) lay scattered over 13 blocks, 11 of them under a quarter full, and the pools held 640 MiB all race.
#define RT_SMALL_MAX (16ull << 20)
#define RT_SMALL_OWN (2ull << 20)
#define RT_SMALL_BLOCK (8ull << 20)
static VmaPool rt_small_pools[2][VK_MAX_MEMORY_TYPES];   // rt_lock; [1]: memory of their own (no blocks, for the counts)
static int rt_blocks = -1, rt_reserved;     // rt_lock (rt_reserved: minBlockCount kept for the first type only)
static PlatMutex rt_lock = PLAT_MUTEX_INIT;
static _Thread_local int tl_mir_got;       // the last vma_image placed its image in mir_pool (Tex.mir)
static _Thread_local int tl_rt_got;        // ... in rt_pool, or a kept render target was taken (Tex.rtp)
static _Thread_local int tl_rt;             // create_tex_: the image being made is a GPU-only pool's render target
#ifdef MKW_PS5_NATIVE
// Evictable mirrored textures (ASTC->BC1/BC7, ~1-1.8 GiB) live in their own 16 MiB dynamic VMA pool (minBlockCount = 0)
// separate from permanent allocations (sparse tiles, physical chunks, GPU-owned textures). Without isolation, permanent
// allocations pinned 669-877 MiB of empty holes in VMA's default pool (ko-sw17 L42416, ko-sw19 L9369) and prevented
// TEX_RACE_PURGE from returning freed blocks between rallies (ko-sw20: largest=1-4 MiB, 140 relieves, missing textures).
#define MIR_BLOCK (16ull << 20)
static PlatMutex mir_lock = PLAT_MUTEX_INIT;
static _Thread_local int tl_mir;            // create_tex_: evictable mirrored texture (not GPU-owned, not RT)

static VmaPool mir_pool(VkCtx *c, uint32_t type) {
    VmaPool p = __atomic_load_n(&mir_pools[type], __ATOMIC_ACQUIRE);
    if (p) return p;
    plat_mutex_lock(&mir_lock);
    p = mir_pools[type];
    if (!p) {
        VmaPoolCreateInfo pi = {.memoryTypeIndex = type, .flags = VMA_POOL_CREATE_IGNORE_BUFFER_IMAGE_GRANULARITY_BIT,
                                .blockSize = MIR_BLOCK, .minBlockCount = 0};
        if (vmaCreatePool(c->vma, &pi, &p) != VK_SUCCESS) p = NULL;
        else rt_log("vk: mirrored texture pool created (%llu MiB blocks, memory type %u)",
                    (unsigned long long)(MIR_BLOCK >> 20), type);
        __atomic_store_n(&mir_pools[type], p, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&mir_lock);
    return p;
}
#endif

static int rt_small_on(void) {
    static int k = -1;
    if (k < 0) {
        k = rt_knob("RT_SMALL", "0") > 0;
        if (k) rt_log("vk: render targets of %llu to %llu MiB in memory of their own, smaller ones in blocks of %llu MiB "
                      "(MKW_RT_SMALL)", (unsigned long long)(RT_SMALL_OWN >> 20), (unsigned long long)(RT_SMALL_MAX >> 20),
                      (unsigned long long)(RT_SMALL_BLOCK >> 20));
    }
    return k;
}

static VmaPool rt_small_pool(VkCtx *c, uint32_t type, int own) {
    plat_mutex_lock(&rt_lock);
    VmaPool p = rt_small_pools[own][type];
    if (!p) {
        // (VMA takes dedicated memory only in a pool without a block size)
        VmaPoolCreateInfo pi = {.memoryTypeIndex = type, .blockSize = own ? 0 : RT_SMALL_BLOCK};
        if (vmaCreatePool(c->vma, &pi, &p) != VK_SUCCESS) p = NULL;
        rt_small_pools[own][type] = p;
    }
    plat_mutex_unlock(&rt_lock);
    return p;
}

static VmaPool rt_pool(VkCtx *c, uint32_t type) {
    plat_mutex_lock(&rt_lock);
    if (rt_blocks < 0) {
        VmaBudget vb[VK_MAX_MEMORY_HEAPS];
        vmaGetHeapBudgets(c->vma, vb);
        uint64_t heap_mib = vb[c->mem_props.memoryTypes[type].heapIndex].budget >> 20;   // under MKW_GPU_MEM_LIMIT
        const char *e = cfg_get("MKW_VK_RT_RESERVE");
        uint64_t mib = e && *e ? strtoull(e, NULL, 10) : vk_default_rt_reserve_mib(heap_mib);
        rt_blocks = (int)((mib + (RT_BLOCK >> 20) - 1) / (RT_BLOCK >> 20));
        rt_log("vk: render target reserve: %d blocks of %llu MiB (heap budget %llu MiB; MKW_VK_RT_RESERVE)", rt_blocks,
               (unsigned long long)(RT_BLOCK >> 20), (unsigned long long)heap_mib);
    }
    VmaPool p = rt_pools[type];
    if (!p && rt_blocks > 0) {
        size_t min_blocks = rt_reserved ? 0 : (size_t)rt_blocks;
        VmaPoolCreateInfo pi = {.memoryTypeIndex = type, .blockSize = RT_BLOCK, .minBlockCount = min_blocks};
        if (vmaCreatePool(c->vma, &pi, &p) != VK_SUCCESS) {
            rt_log("vk: render target reserve: no pool in memory type %u", type);
            p = NULL;
            if (!rt_reserved) rt_blocks = 0;
        } else if (!rt_reserved) {
            rt_reserved = 1;
        }
        rt_pools[type] = p;
    }
    plat_mutex_unlock(&rt_lock);
    return p;
}

// vk_tex_pool_stop: all images are gone.
static void rt_reserve_stop(void) {
    plat_mutex_lock(&rt_lock);
    for (uint32_t i = 0; i < VK_MAX_MEMORY_TYPES; i++)
        if (rt_pools[i]) vmaDestroyPool(vk_ctx()->vma, rt_pools[i]), rt_pools[i] = NULL;
    for (int own = 0; own < 2; own++)
        for (uint32_t i = 0; i < VK_MAX_MEMORY_TYPES; i++)
            if (rt_small_pools[own][i])
                vmaDestroyPool(vk_ctx()->vma, rt_small_pools[own][i]), rt_small_pools[own][i] = NULL;
    rt_blocks = -1, rt_reserved = 0;
    plat_mutex_unlock(&rt_lock);
#ifdef MKW_PS5_NATIVE
    plat_mutex_lock(&mir_lock);
    for (uint32_t i = 0; i < VK_MAX_MEMORY_TYPES; i++)
        if (mir_pools[i]) vmaDestroyPool(vk_ctx()->vma, mir_pools[i]), mir_pools[i] = NULL;
    plat_mutex_unlock(&mir_lock);
#endif
}

// (rt_pool's with its small targets' pools, MKW_RT_SMALL)
void tex_pool_stats(VmaDetailedStatistics out[3]) {
    memset(out, 0, 3 * sizeof *out);
    VkCtx *c = vk_ctx();
    if (!c) return;
    for (uint32_t i = 0; i < VK_MAX_MEMORY_TYPES; i++) {
        VmaPool p[5] = {NULL, __atomic_load_n(&rt_pools[i], __ATOMIC_ACQUIRE), NULL,
                        __atomic_load_n(&rt_small_pools[0][i], __ATOMIC_ACQUIRE),
                        __atomic_load_n(&rt_small_pools[1][i], __ATOMIC_ACQUIRE)};
#ifdef MKW_PS5_NATIVE
        p[0] = __atomic_load_n(&mir_pools[i], __ATOMIC_ACQUIRE);
#endif
        if (!i) p[2] = __atomic_load_n(&tex_pool, __ATOMIC_ACQUIRE);
        for (int j = 0; j < 5; j++) {
            if (!p[j]) continue;
            int k = j >= 3 ? 1 : j;
            VmaDetailedStatistics d;
            vmaCalculatePoolStatistics(c->vma, p[j], &d);
            out[k].statistics.blockCount += d.statistics.blockCount;
            out[k].statistics.blockBytes += d.statistics.blockBytes;
            out[k].statistics.allocationBytes += d.statistics.allocationBytes;
            out[k].unusedRangeCount += d.unusedRangeCount;
            if (d.unusedRangeCount && d.unusedRangeSizeMax > out[k].unusedRangeSizeMax)
                out[k].unusedRangeSizeMax = d.unusedRangeSizeMax;
        }
    }
}

static int tex_ps5_dedicated_on(void) {
#ifdef MKW_PS5_NATIVE
    // MKW_PS5_DEDICATED_TEX (default 1, as since 15/11/2026; 0 or "ab" to measure): every >= 1024x1024 sampled texture
    // (512x512 for a render target) in a dedicated allocation, which goes back to the system whole when the texture
    // does, where a VMA block gives memory back only once it is empty.
    static int ps5_ded = -1;
    if (ps5_ded < 0) ps5_ded = rt_knob("PS5_DEDICATED_TEX", "1");
    return RT_KNOB_ON(ps5_ded);
#else
    return 0;
#endif
}

// The memory an image of ci takes (0 if it cannot be made).
static VkDeviceSize image_bytes(VkCtx *c, const VkImageCreateInfo *ci) {
    VkImage probe;
    if (vkCreateImage(c->device, ci, NULL, &probe) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(c->device, probe, &mr);
    vkDestroyImage(c->device, probe, NULL);
    return mr.size;
}

VkResult vma_image(VkCtx *c, const VkImageCreateInfo *ci, const VmaAllocationCreateInfo *ai, VkImage *img,
                   VmaAllocation *alloc) {
    tl_mir_got = tl_rt_got = 0;
    VmaPool pool = __atomic_load_n(&tex_pool, __ATOMIC_ACQUIRE);
    uint32_t type;
    if (tl_rt && !ai->pool && vmaFindMemoryTypeIndexForImageInfo(c->vma, ci, ai, &type) == VK_SUCCESS) {
        VmaAllocationCreateInfo pa = *ai;
        if (rt_small_on()) {
            VkDeviceSize n = image_bytes(c, ci);
            if (n > RT_SMALL_OWN) pa.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
            if (n && n <= RT_SMALL_MAX && (pa.pool = rt_small_pool(c, type, n > RT_SMALL_OWN)) &&
                vmaCreateImage(c->vma, ci, &pa, img, alloc, NULL) == VK_SUCCESS)
                return tl_rt_got = 1, VK_SUCCESS;   // (else rt_pool's holes)
        }
        VmaPool rp = rt_pool(c, type);
        pa.pool = rp, pa.flags = ai->flags;
        if (rp && vmaCreateImage(c->vma, ci, &pa, img, alloc, NULL) == VK_SUCCESS) return tl_rt_got = 1, VK_SUCCESS;
    }
#ifdef MKW_PS5_NATIVE
    if (tl_mir && !ai->pool && vmaFindMemoryTypeIndexForImageInfo(c->vma, ci, ai, &type) == VK_SUCCESS) {
        VmaPool mp = mir_pool(c, type);
        if (mp) {
            VmaAllocationCreateInfo pa = *ai;
            pa.pool = mp;
            if (vmaCreateImage(c->vma, ci, &pa, img, alloc, NULL) == VK_SUCCESS) return tl_mir_got = 1, VK_SUCCESS;
        }
    }
#endif
    if (pool && !ai->pool && vmaFindMemoryTypeIndexForImageInfo(c->vma, ci, ai, &type) == VK_SUCCESS &&
        type == __atomic_load_n(&tex_pool_type, __ATOMIC_RELAXED)) {
        VmaAllocationCreateInfo pa = *ai;
        pa.pool = pool;
        if (vmaCreateImage(c->vma, ci, &pa, img, alloc, NULL) == VK_SUCCESS) return VK_SUCCESS;
    }
#ifdef MKW_PS5_NATIVE
    if (tex_ps5_dedicated_on() && !ai->pool && !(ai->flags & VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT)) {
        uint64_t texels = (uint64_t)ci->extent.width * ci->extent.height * ci->extent.depth * ci->arrayLayers;
        int is_rt = (ci->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) != 0;
        if (texels >= (1ull << 20) || (is_rt && texels >= (512ull * 512))) {
            VmaAllocationCreateInfo da = *ai;
            da.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
            if (vmaCreateImage(c->vma, ci, &da, img, alloc, NULL) == VK_SUCCESS) return VK_SUCCESS;
        }
    }
#endif
    return vmaCreateImage(c->vma, ci, ai, img, alloc, NULL);
}

// defer_init: the caller records the image's first transition (init_image or alias_copy).

// RADV's GFX9 addrlib (Vega/Renoir and the rest of the pre-RDNA chips) raises SIGTRAP inside vkCreateImage when this
// image carries COLOR_ATTACHMENT: the decision, free of Vulkan, is vk_tex_gfx9.c's.
// MKW_RT_RECYCLE (default 0; 1 in the PS5 profile once measured): a GPU-only pool's render target in own memory, when
// destroyed, keeps its image and memory for the next target of the same shape (RtShape, the whole VkImageCreateInfo)
// instead of giving them back: they come to RR (vk_defer_call) once the GPU is done with them, as the destroy would have
// freed them then. 1.8.0 changes its render resolution as it goes, making and dropping its targets at each size: a
// Knockout Tour on the PS5 made 1,885 3072x3072x3 targets with one live, and 289-499 at each of four resolutions of
// three formats, 61-76 such targets of 305-524 MiB live at a time (ko-bo2, ko-memh, 01/12/2026), each a new
// allocation and a free of 10-56 MiB in memory that fragmented until a 4 MiB allocation found no room. The idea is
// EglantinePS5's (GPL, ideas only): reuse the targets' memory across resolution changes. RR_MAX_BYTES at most; one
// unused for RR_IDLE_MS goes, and all go when memory is short (vk_mem_relieve).
#define RR_MAX 48
// 160 MiB cap (was 256 MiB): keeps the 55.7 MiB shadow map and active dynamic-resolution targets without hoarding
// 256 MiB of stale resolutions inside rt_pool alongside 548-589 MiB of live targets (ko-sw21: 2,214 failed GPU targets).
#define RR_MAX_BYTES (160ull << 20)
#define RR_IDLE_MS 15000
typedef struct { RtShape s; VkImage img; VmaAllocation alloc; uint64_t bytes, at_ms; } RtRec;
static struct {
    PlatMutex lock;
    RtRec r[RR_MAX];
    int n;
    uint64_t bytes, hits, misses, kept, dropped;
} RR = {.lock = PLAT_MUTEX_INIT};

int tex_rt_recycle_on(void) {
    static int k = -1;
    if (k < 0) {
        k = rt_knob("RT_RECYCLE", "0");
        if (k) rt_log("vk: render targets' images kept for the next of their shape (MKW_RT_RECYCLE%s)",
                      k == 2 ? ", in the B blocks" : "");
    }
    return RT_KNOB_ON(k);
}

static void rt_shape_of(const VkImageCreateInfo *ci, RtShape *s) {
    memset(s, 0, sizeof *s);
    s->format = ci->format, s->type = ci->imageType, s->w = ci->extent.width, s->h = ci->extent.height;
    s->d = ci->extent.depth, s->levels = ci->mipLevels, s->layers = ci->arrayLayers, s->usage = ci->usage;
    s->flags = ci->flags, s->samples = ci->samples, s->tiling = ci->tiling;
    for (const VkBaseInStructure *p = ci->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
            const VkImageFormatListCreateInfo *fl = (const VkImageFormatListCreateInfo *)p;
            s->list2 = fl->viewFormatCount > 1 ? fl->pViewFormats[1] : VK_FORMAT_UNDEFINED;
        }
}

static volatile int rr_stopped;
// (vk_defer_call, cmd_lock held: the GPU is done with the image) into the list; when full, evicts the oldest kept
// targets so a hot freshly-destroyed target (e.g. the 55.7 MiB shadow map) is not dropped behind stale ones.
static void rt_recycle_put(void *arg) {
    RtRec *x = arg;
    VkCtx *c = vk_ctx();
    RtRec gone[RR_MAX];
    int ng = 0, keep = 0;
    plat_mutex_lock(&RR.lock);
    if (c && !rr_stopped && x->bytes <= RR_MAX_BYTES) {
        while (RR.n > 0 && (RR.n >= RR_MAX || RR.bytes + x->bytes > RR_MAX_BYTES)) {
            int old = 0;
            for (int i = 1; i < RR.n; i++)
                if (RR.r[i].at_ms < RR.r[old].at_ms) old = i;
            gone[ng++] = RR.r[old], RR.bytes -= RR.r[old].bytes, RR.r[old] = RR.r[--RR.n], RR.dropped++;
        }
        if (RR.n < RR_MAX && RR.bytes + x->bytes <= RR_MAX_BYTES)
            x->at_ms = plat_now_ms(), RR.r[RR.n++] = *x, RR.bytes += x->bytes, RR.kept++, keep = 1;
    }
    if (!keep) RR.dropped++;
    plat_mutex_unlock(&RR.lock);
    if (c) {
        for (int i = 0; i < ng; i++) vmaDestroyImage(c->vma, gone[i].img, gone[i].alloc);
        if (!keep) vmaDestroyImage(c->vma, x->img, x->alloc);
    }
    free(x);
}

void tex_rt_recycle_defer(Tex *e) {
    RtRec *x = malloc(sizeof *x);
    VkCtx *c = vk_ctx();
    if (!x || !c) {
        free(x);
        vk_defer_image(e->pub.image, e->alloc);
        return;
    }
    VmaAllocationInfo vi = {0};
    vmaGetAllocationInfo(c->vma, e->alloc, &vi);
    *x = (RtRec){e->rt_shape, e->pub.image, e->alloc, vi.size, 0};
    vk_defer_call(rt_recycle_put, x);
}

// The kept ones RR_IDLE_MS old (all with all set) go; their bytes
static uint64_t rt_recycle_sweep(int all) {
    VkCtx *c = vk_ctx();
    if (!c) return 0;
    RtRec gone[RR_MAX];
    int ng = 0;
    uint64_t now = plat_now_ms(), freed = 0;
    plat_mutex_lock(&RR.lock);
    for (int i = 0; i < RR.n;)
        if (all || now - RR.r[i].at_ms >= RR_IDLE_MS) gone[ng++] = RR.r[i], RR.bytes -= RR.r[i].bytes, RR.r[i] = RR.r[--RR.n];
        else i++;
    plat_mutex_unlock(&RR.lock);
    for (int i = 0; i < ng; i++) vmaDestroyImage(c->vma, gone[i].img, gone[i].alloc), freed += gone[i].bytes;
    return freed;
}
static void rt_recycle_stop(void) {
    __atomic_store_n(&rr_stopped, 1, __ATOMIC_RELEASE);
    rt_recycle_sweep(1);
}
uint64_t vk_texture_rt_recycle_drain(void) { return rt_recycle_sweep(1); }
uint64_t vk_texture_rt_recycle_sweep_idle(void) { return rt_recycle_sweep(0); }

// One of shape s: its image (bound to its memory) and allocation; 0 none
int tex_rt_kept(uint64_t *mem, uint64_t *bytes, int cap) {
    VkCtx *c = vk_ctx();
    int n = 0;
    if (!c) return 0;
    plat_mutex_lock(&RR.lock);
    for (int i = 0; i < RR.n && n < cap; i++, n++) {
        VmaAllocationInfo vi = {0};
        vmaGetAllocationInfo(c->vma, RR.r[i].alloc, &vi);
        mem[n] = (uint64_t)(uintptr_t)vi.deviceMemory, bytes[n] = vi.size;
    }
    plat_mutex_unlock(&RR.lock);
    return n;
}

static int rt_recycle_take(const RtShape *s, VkImage *img, VmaAllocation *alloc) {
    static uint64_t sweep_at, log_at;
    uint64_t now = plat_now_ms();
    if (now - sweep_at >= 1000) sweep_at = now, rt_recycle_sweep(0);
    int got = 0;
    plat_mutex_lock(&RR.lock);
    for (int i = 0; i < RR.n; i++)
        if (!memcmp(&RR.r[i].s, s, sizeof *s)) {
            *img = RR.r[i].img, *alloc = RR.r[i].alloc, RR.bytes -= RR.r[i].bytes, RR.r[i] = RR.r[--RR.n], got = 1;
            tl_rt_got = 1;   // (most kept targets were made in rt_pool; the census groups them by block anyway)
            break;
        }
    if (got) RR.hits++;
    else RR.misses++;
    if ((rt_trace & RT_TRACE_PERF) && now - log_at >= 10000) {
        log_at = now;
        rt_log("perf: render target recycling: %llu made from kept ones, %llu made new, %llu kept, %llu freed (list "
               "full), %d kept now %.0f MiB (MKW_RT_RECYCLE)", (unsigned long long)RR.hits,
               (unsigned long long)RR.misses, (unsigned long long)RR.kept, (unsigned long long)RR.dropped, RR.n,
               RR.bytes / 1048576.0);
    }
    plat_mutex_unlock(&RR.lock);
    return got;
}

static int gfx9_no_block_ca(const VkImageCreateInfo *bc, uint32_t bw, uint32_t bh) {
    VkCtx *c = vk_ctx();
    return vk_tex_gfx9_skip_block_ca(vk_caps.driver_id == VK_DRIVER_ID_MESA_RADV, c->props.vendorID,
                                     c->props.limits.maxImageDimension3D, bc->imageType == VK_IMAGE_TYPE_3D,
                                     bc->mipLevels, bc->extent.depth, bc->extent.width, bc->extent.height, bw, bh);
}

static volatile int32_t n_failed, n_failed_rt;   // images not made: all, render targets of GPU-only pools

void vk_tex_failed_counts(int64_t *all, int64_t *gpu_targets) {
    *all = __atomic_load_n(&n_failed, __ATOMIC_RELAXED);
    *gpu_targets = __atomic_load_n(&n_failed_rt, __ATOMIC_RELAXED);
}

_Thread_local int tex_lod_drop;
static _Thread_local uint64_t tl_vma_ns;   // create_tex_body: its first vma_image's time (the churn census)
static Tex *create_tex_body(const tex_t *t, const TexKey *k, int defer_init);

// The churn census's view of creation (vk_tex_evict.c tex_churn_made): every entry made, its time and vma_image's.
Tex *create_tex(const tex_t *t, const TexKey *k, int defer_init) {
    uint64_t t0 = plat_now_ns();
    tl_vma_ns = 0, tl_mir_got = tl_rt_got = 0;
    Tex *e = create_tex_body(t, k, defer_init);
    if (e) e->mir = e->alloc && tl_mir_got, e->rtp = e->alloc && tl_rt_got;
    if (e) tex_churn_made(k, e->pub.mirrored && !e->pub.gpu_owned, plat_now_ns() - t0, tl_vma_ns);
    return e;
}

static Tex *create_tex_body(const tex_t *t, const TexKey *k, int defer_init) {
    static volatile int32_t n_unmapped, n_unsupported, n_unbound;
    VkCtx *c = vk_ctx();
    const nvn_texdesc *d = &t->d;
    if (!c || d->target == NVN_TEXTURE_TARGET_BUFFER) return NULL;
    TexVkFormat f;
    if (!tex_vk_format(d->format, &f)) {
        log_limited(&n_unmapped, "texture format %#x has no Vulkan format: %s", d->format, f.reason);
        return NULL;
    }
    // Small ASTC textures stay RGBA8: they are mostly data (noise, distortion, lookup tables) that a lossy BC7 mode 6
    // turns into visible noise (run116: two 32x32 repeat-wrapped inputs of the world map background), and they hold
    // little memory. Over 256x256 at level 0 they are re-encoded (vk_astc_bc7).
    // Arrays and cube maps count their layers: their slices are mostly small (course thumbnails, menu cards), and kept
    // as RGBA8 they held 164-278 MiB at 7x their storage in PS5 races (memgrow2, nocache: astc_rgba [arr]). The per-slice
    // rule (run 30, 14/11/2026) came from magenta on the console, which the BC encoders cannot make: only the
    // decoders write it, and both causes found since are fixed (task 32's zeroed card units, 15/11; void extents
    // taken as errors, 16/11). A copy between ASTC textures that went to different formats decodes from the
    // source's storage (vk_exec_xfer.c copy_t2t). Slices under 64x64 stay RGBA8 as single images do: on the title
    // capture (t40, MKW_ASTC_BC_CHECK) the 24x24-45x45 arrays came out at a mean error of 5-6 and 27-28 dB in BC7 for
    // 6.5 MiB in all, the 64x64-128x128 ones at 30.7-49.9 dB (single images: 26.2 dB at worst) for 114 MiB.
    // MKW_ASTC_BC_ARRAYS=0 (diagnosis) keeps the per-slice rule.
    static int bc_arrays = -1;
    if (bc_arrays < 0) bc_arrays = !cfg_get("MKW_ASTC_BC_ARRAYS") || atoi(cfg_get("MKW_ASTC_BC_ARRAYS")) != 0;
    int array = d->target == NVN_TEXTURE_TARGET_2D_ARRAY || d->target == NVN_TEXTURE_TARGET_CUBEMAP ||
                d->target == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY;
    // Not a sparse array: vk_sparse.c binds its tiles by the image's own sparse block shape and fills the BC7 ones by
    // decoding copies (astc_into_sparse); the sparse ASTC arrays MKW makes are 8192x8192 a slice, BC7 already.
    uint64_t slices = array && bc_arrays && t->L.layers > 1 && !(d->flags & NVN_TEXTURE_FLAGS_SPARSE) &&
                      (uint64_t)d->width * d->height >= 64u * 64u ? t->L.layers : 1;
    if (f.astc_bc7 && (uint64_t)d->width * d->height * slices < 256u * 256u) {
        f.astc_bc7 = 0;
        f.vk = f.astc_srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    }
    // ASTC without alpha in any block becomes BC1 (half of BC7): run-race11 held 1 136 MiB of BC7 in a 3 GB heap and
    // the race's targets did not fit. Only storage the CPU can read (the scan), under 4096 texels a side (the 8192x8192
    // ASTC textures are copy sources of the sparse arrays, which must stay BC7 to match them: vk_exec_xfer.c).
    // MKW_ASTC_BC1 (default 1; 0 keeps BC7). On by default since 08/11/2026: the GPU the same on the 660M with 230-285
    // MiB less of textures (lb0a-lb1b), the 1920x1080 scene 17.6-18.3 -> 15.7 ms on a GTX 1050 Ti (wbc*, wms*), the
    // image 0.0039 -> 0.0063 from the game's (bca5), no GPU fault at the default 768 MiB of tiles. run-race41 hung
    // the GPU with it and MKW_SPARSE_MIB=1024 (31/10/2026).
    static int bc1_on = -1;
    if (bc1_on < 0) bc1_on = !cfg_get("MKW_ASTC_BC1") || !*cfg_get("MKW_ASTC_BC1") || atoi(cfg_get("MKW_ASTC_BC1"));
    if (f.astc_bc7 && bc1_on) {
        // why an image stays BC7, counted (bc1-t, 08/11/2026: texture memory as without BC1)
        static volatile int32_t why[6], alpha_one;   // BC1, 4096 or more, no CPU storage, GPU-only, sparse, alpha
        static volatile int64_t alpha_ns;            // the decodes' time (the replay thread's, at image creation)
        int w = d->width >= 4096 || d->height >= 4096 ? 1 : !t->mem ? 2 : nvn_gpu_only(k->addr) ? 3
              : d->flags & NVN_TEXTURE_FLAGS_SPARSE ? 4 : !astc_opaque(t->mem, t->L.size) ? 5 : 0;
        int bw = 0, bh = 0;
        uint64_t t0 = plat_now_ns();
        if (w == 5 && nvn_fmt_bpb(d->format, &bw, &bh) && astc_alpha_one(t->mem, t->L.size, bw, bh))
            plat_inc32(&alpha_one), w = 0;   // alpha modes, alpha 1 decoded: BC1 too (bca1: 553 of the 728)
        __atomic_add_fetch(&alpha_ns, (int64_t)(plat_now_ns() - t0), __ATOMIC_RELAXED);
        if (!w) {
            f.astc_bc7 = 2;
            f.vk = f.astc_srgb ? VK_FORMAT_BC1_RGB_SRGB_BLOCK : VK_FORMAT_BC1_RGB_UNORM_BLOCK;
        }
        plat_inc32(&why[w]);
        int32_t all = 0;
        for (int i = 0; i < 6; i++) all += why[i];
        if (all % 256 == 0)
            rt_log("vk: ASTC BC1 (MKW_ASTC_BC1): %d of %d images; BC7 for 4096+ %d, no CPU storage %d, GPU-only %d, "
                   "sparse %d, alpha %d (BC1 for alpha 1 decoded in every texel %d, %.0f ms decoding; MKW_ALPHA_CACHE hits %lld, "
                   "misses %lld)", why[0], all, why[1], why[2], why[3], why[4], why[5], alpha_one, alpha_ns / 1e6,
                   (long long)alpha_hits, (long long)alpha_misses);
    }
    if (!tex_vk_format_supported(&f)) {
        log_limited(&n_unsupported, "texture format %#x: VkFormat %d lacks features %#x", d->format, (int)f.vk, (unsigned)f.need);
        return NULL;
    }
    nvn_texlayout L;
    nvn_tex_layout(d, &L);
    uint32_t w = umax(d->width, 1), h = umax(d->height, 1), depth = 1, layers = 1;
    VkImageType type = VK_IMAGE_TYPE_2D;
    switch (d->target) {
    case NVN_TEXTURE_TARGET_1D: type = VK_IMAGE_TYPE_1D; h = 1; break;
    case NVN_TEXTURE_TARGET_1D_ARRAY: type = VK_IMAGE_TYPE_1D; h = 1; layers = L.layers; break;
    case NVN_TEXTURE_TARGET_3D: type = VK_IMAGE_TYPE_3D; depth = umax(d->depth, 1); break;
    case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY:
    case NVN_TEXTURE_TARGET_CUBEMAP: case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: layers = L.layers; break;
    default: break;
    }
    uint32_t levels = umax(d->levels, 1), most = 1;
    for (uint32_t s = umax(umax(w, h), depth); s > 1; s >>= 1) most++;
    if (levels > most) levels = most;
    uint32_t samples = d->samples > 1 ? (uint32_t)d->samples : 1;
    if (samples > 1) levels = 1;
    uint32_t drop = tex_drop(type, w, h, levels, samples), lod = 0;
    // MKW_ASTC_LOD_FIRST (vk_tex_slots.c by_id): over the frame's ASTC budget, the top levels left out for now
    if (tex_lod_drop > 0 && !drop && type == VK_IMAGE_TYPE_2D && samples == 1 && levels > 1)
        drop = lod = (uint32_t)tex_lod_drop < levels - 1 ? (uint32_t)tex_lod_drop : levels - 1;
    if (drop) w = umax(w >> drop, 1), h = umax(h >> drop, 1), levels -= drop;
    VkFormatFeatureFlags ff = features_of(f.vk);
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    int ds = f.depth || f.stencil;
    if (ds && (ff & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (!ds && (ff & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    // Storage usage whenever the format allows it, not only for IMAGE descriptors: one image serves every descriptor
    // of its storage (KEY_FREE_FLAGS), and the first one created may be a sampled view. Possible cost: RADV may keep
    // such images without DCC (not measured yet).
    if (!ds && (ff & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && samples == 1)
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    VkImageCreateFlags flags = ds ? 0 : VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;   // format-reinterpreting views
    // Array shape alone does not imply cube views. RX 570 samples non-base mips incorrectly when ordinary BC arrays
    // carry this flag too (transfer readbacks still match); only the NVN cube targets need it.
    if ((d->target == NVN_TEXTURE_TARGET_CUBEMAP || d->target == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY) &&
        type == VK_IMAGE_TYPE_2D && layers >= 6 && w == h && samples == 1)
        flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    // NVN renders into a 3D texture slice by slice (a view's min layer is the depth plane, nvn_mtl.m), e.g. the
    // grading LUT of the menu background blur. Vulkan needs a 2D view of the slice for that.
    if (type == VK_IMAGE_TYPE_3D && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = flags, .imageType = type, .format = f.vk,
                            .extent = {w, h, depth}, .mipLevels = levels, .arrayLayers = layers,
                            .samples = (VkSampleCountFlagBits)samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    int bw, bh, block_views = 0, block_ca_skipped = 0;
    // Not for a sparse texture of a virtual pool (vk_sparse.c): RADV has no sparse blocks for a BC image with
    // COLOR_ATTACHMENT usage (run-sp2: BC6H), and the game fills those with copies.
    int sparse_cand = (d->flags & NVN_TEXTURE_FLAGS_SPARSE) && nvn_gpu_only(k->addr);
    if (!ds && samples == 1 && f.vk == f.ideal && !sparse_cand && nvn_fmt_bpb(d->format, &bw, &bh) && bw == 4 && bh == 4) {
        VkImageCreateInfo bc = ci;   // BC formats: renderable through views of their blocks (usage_ok)
        bc.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        bc.flags |= VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        if (type == VK_IMAGE_TYPE_3D) bc.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
        if (gfx9_no_block_ca(&bc, (uint32_t)bw, (uint32_t)bh)) {   // the shape addrlib SIGTRAPs on (vk_tex_gfx9.c)
            static volatile int32_t n_gfx9;
            log_limited(&n_gfx9, "texture %#x: 3D %ux%ux%u levels %u made without block-view COLOR_ATTACHMENT (RADV "
                                 "GFX9 addrlib); a draw into it is left out and logged (vk_exec_rt.c)",
                        d->format, w, h, depth, levels);
            block_ca_skipped = 1;
        } else if (usage_ok(&bc)) ci = bc, usage = bc.usage, flags = bc.flags, block_views = 1;
    }
    // Feedback loops (vk.h VkCtx.feedback): every attachable image may be sampled by a draw of a pass that renders it,
    // so it gets the usage now; adding it when a loop shows up would mean recreating the image (that lost the
    // grass tile maps once).
    int fb_usage = c->feedback == VK_FEEDBACK_LAYOUT && !block_views &&
                   (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT));
    if (fb_usage) ci.usage = usage |= VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
    VkFormat listed[2] = {f.vk, vk_srgb_twin(f.vk)};
    VkImageFormatListCreateInfo fl = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, .pNext = ci.pNext,
                                      .viewFormatCount = listed[1] ? 2u : 1u, .pViewFormats = listed};
    // Storage images list too (MKW_VK_FORMAT_LIST_STORAGE, default 1): without a list RADV keeps them without DCC. Race,
    // runs alternated: GPU 19.71 / 20.25 -> 19.13 / 18.96 ms (dc-a*, dc-b*). They lose the R32_UINT view of 32-bit
    // texels for image atomics (vk_exec_view.c get_view warns once; none in those runs).
    int list = (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && (!(usage & VK_IMAGE_USAGE_STORAGE_BIT) || list_storage()) &&
               !block_views && (ci.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && format_list_on();
    if (list && listed[1]) ci.pNext = &fl;
    else if (list) ci.flags &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    // Storage refused only because a format of the view list lacks it (R8G8's sRGB twin on ANV, #174): EXTENDED_USAGE
    // (core 1.1) allows a usage some view formats lack, and every view in another format already names its own usages
    // (vk_exec_view.c), so storage stays. Left out, a compute pass's imageStore into it went nowhere: the 3D scene came
    // out tinted red, with red trails behind what moves (#174, Iris Xe, 13/11/2026).
    static volatile int32_t n_extended;
    if ((ci.usage & VK_IMAGE_USAGE_STORAGE_BIT) && (ci.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && !usage_ok(&ci)) {
        VkImageCreateInfo ext = ci;
        ext.flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        if (usage_ok(&ext)) {
            ci.flags = ext.flags;
            log_limited(&n_extended, "texture format %#x (VkFormat %d): storage kept with EXTENDED_USAGE", d->format,
                        (int)ci.format);
        }
    }
    // the optional usages (storage on any format that allows it, the feedback loop) go first when refused together
    static const VkImageUsageFlags optional[] = {VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT};
    static volatile int32_t n_dropped;
    for (int i = 0; i < 2 && !usage_ok(&ci); i++) {
        if (!(ci.usage & optional[i])) continue;
        log_limited(&n_dropped, "texture format %#x (VkFormat %d): usage %#x refused with usage %#x; left out", d->format,
                    (int)ci.format, (unsigned)ci.usage, (unsigned)optional[i]);
        ci.usage = usage &= ~optional[i];
        if (optional[i] == VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT) fb_usage = 0;
    }
    Tex *e = calloc(1, sizeof *e);
    if (!e) rt_fatal("vk: out of memory for a texture");
    e->key = *k;
    e->checked = e->seen = submit_epoch;   // new: not idle (evict_idle)
    e->t = *t;
    e->f = f;
    e->pub.addr = k->addr;
    VkImage img = VK_NULL_HANDLE;
    if (vk_sparse_create(&ci, d, k->addr, L.size, &img, &e->sparse_tail)) e->sparse = 1;
    else if (nvn_gpu_only(k->addr)) {   // storage in a physical or virtual pool: alias the pool memory (section 3.2)
        if (vkCreateImage(c->device, &ci, NULL, &img) == VK_SUCCESS && !bind_pool_memory(c, e, img, L.size)) {
            vkDestroyImage(c->device, img, NULL);
            img = VK_NULL_HANDLE;
            log_limited(&n_unbound, "texture %#llx (%ux%u fmt %#x, %u levels, %u layers) cannot alias its pool memory; "
                        "own memory instead", (unsigned long long)k->addr, w, h, d->format, ci.mipLevels, ci.arrayLayers);
        }
    }
    if (!img) {
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        tl_rt = nvn_gpu_only(k->addr) &&
                (ci.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT));
#ifdef MKW_PS5_NATIVE
        // Isolate all ASTC-decoded BC1/BC7 textures (f.astc_bc7) in mir_pool: <256x256 UI/data ASTC textures already
        // cleared f.astc_bc7 to RGBA8 above, and non-ASTC permanent mirrored_ro textures stay tightly packed in the
        // default pool instead of pinning 25-29 empty 16 MiB blocks in mir_pool (ko-sw21: 396 MiB empty at Rally 1->2).
        tl_mir = !tl_rt && tex_mirrored(t) && !nvn_gpu_only(k->addr) && f.astc_bc7;
#endif
        int rec = tl_rt && !tex_pf_thread && tex_rt_recycle_on();
        if (rec) rt_shape_of(&ci, &e->rt_shape), e->rt_rec = 1;
        uint64_t v0 = plat_now_ns();
        VkResult r = rec && rt_recycle_take(&e->rt_shape, &img, &e->alloc) ? VK_SUCCESS
                                                                        : vma_image(c, &ci, &ai, &img, &e->alloc);
        tl_vma_ns = plat_now_ns() - v0;
        uint64_t vram_used = 0, vram_budget = 0;
        int vram_exact = 0;
        // the probe image only when its size is used, out of memory (MKW_TEX_MAKE_FAST; before, every new texture made
        // and destroyed one more image: 0.26 ms per 60 frames in a race)
        if (make_fast < 0) make_fast = rt_knob("TEX_MAKE_FAST", "1");
        VkDeviceSize need = r == VK_ERROR_OUT_OF_DEVICE_MEMORY || !RT_KNOB_ON(make_fast) ? image_bytes(c, &ci) : 0;
        // Skip relief/eviction retries when the image alone exceeds the device-local heap budget:
        // freeing existing textures cannot make a >budget non-sparse image fit (e.g. 11.35 GiB arrays).
        int can_fit = r != VK_ERROR_OUT_OF_DEVICE_MEMORY ||
                      !vk_mem_vram(&vram_used, &vram_budget, &vram_exact) || need < vram_budget;
        // Render targets share rt_pool with RR's already-GPU-finished kept targets: when a resolution change or the
        // 55.7 MiB shadow map misses RR and rt_pool is full, draining RR frees space directly inside rt_pool's
        // already-allocated 64 MiB blocks without hitting evict_idle or vk_mem_relieve's GPU wait under tex_lock
        // (13 of top-20 112-336 ms slow frames in ko-sw21).
        if (tl_rt && can_fit && r == VK_ERROR_OUT_OF_DEVICE_MEMORY && !tex_pf_thread && vk_texture_rt_recycle_drain())
            r = vma_image(c, &ci, &ai, &img, &e->alloc);
        // Out of memory: released entries kept for a re-use go first, oldest first, then the retry (run115: 1 230
        // released entries held 596 MiB while new textures failed). Their images go to the deferred list; what the
        // GPU finished with is freed by vk_mem_collect.
        for (int round = 0; can_fit && r == VK_ERROR_OUT_OF_DEVICE_MEMORY && !tex_pf_thread && rel_oldest() && round < 8;
             round++) {
            VkDeviceSize freed = 0;
            int cause0 = tex_churn_cause;
            tex_churn_cause = VK_TC_OOM;
            for (Tex *rl; freed < 2 * need + (16ull << 20) && (rl = rel_oldest());) {
                VmaAllocationInfo vi = {0};
                if (rl->alloc) vmaGetAllocationInfo(c->vma, rl->alloc, &vi);
                freed += vi.size;
                destroy_idle(rl);
            }
            tex_churn_cause = cause0;
            vk_mem_collect();
            r = vma_image(c, &ci, &ai, &img, &e->alloc);
        }
        // A thread making entries off tex_lock frees nothing (released and idle entries are tex_lock's): the slot's
        // serial check makes it instead (MKW_PRECHECK_MAKE, vk_tex_slots.c; from upstream b2aa929c)
        if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY && tex_pf_thread) {
            tl_rt = 0;
#ifdef MKW_PS5_NATIVE
            tl_mir = 0;
#endif
            free(e);
            return NULL;
        }
        if (can_fit && r == VK_ERROR_OUT_OF_DEVICE_MEMORY && drop_overwritten_live()) {   // issue 11
            vk_mem_collect();
            r = vma_image(c, &ci, &ai, &img, &e->alloc);
        }
        if (can_fit && r == VK_ERROR_OUT_OF_DEVICE_MEMORY) r = evict_idle(c, &ci, &ai, &img, &e->alloc);
        // Last: what the releases and evictions above left waiting for the open upload batch or the GPU (tt6a,
        // 09/11/2026: 23 images not made at the time trial's load right after 256 evictions). Cooldown after an
        // allocation still fails post-relieve so retrying the same un-fittable texture every draw does not spin in
        // vkQueueWaitIdle (ko-sw3-cr Rally 2: 189,199 relieves).
        if (can_fit && r == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
            static uint64_t oom_cool_ms;
            static VkDeviceSize oom_cool_need;
            uint64_t now_ms = plat_now_ms();
            if (!oom_cool_ms || now_ms - oom_cool_ms >= 2000 || need < oom_cool_need) {
                vk_mem_relieve(2 * need + (16ull << 20), "an image");
                r = vma_image(c, &ci, &ai, &img, &e->alloc);
                if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
                    oom_cool_ms = plat_now_ms();
                    if (!oom_cool_need || need < oom_cool_need) oom_cool_need = need;
                } else if (r == VK_SUCCESS) {
                    oom_cool_ms = 0, oom_cool_need = 0;
                }
            }
        }
        if (r != VK_SUCCESS) {
            // Once per shape, up to 64: one texture retried every frame used up the shared limit (run107: a 8192x8192x68
            // array 16 times) and hid the render targets that failed after it.
            static struct { int32_t fmt; uint32_t w, h, layers; } seen[64];
            static int nseen;
            int k = 0;
            while (k < nseen && !(seen[k].fmt == d->format && seen[k].w == w && seen[k].h == h && seen[k].layers == layers)) k++;
            if (k == nseen && nseen < 64) {
                seen[nseen++] = (typeof(seen[0])){d->format, w, h, layers};
                rt_log("vk: image creation failed (%d): nvn fmt %#x %ux%ux%u target %d levels %u layers %u", (int)r,
                       d->format, w, h, depth, d->target, levels, layers);
                vk_oom_census("image");
                if (nseen <= 4) vram_log_now();
            }
            tl_rt = 0;
#ifdef MKW_PS5_NATIVE
            tl_mir = 0;
#endif
            plat_inc32(&n_failed);
            if (nvn_gpu_only(e->pub.addr) &&
                (ci.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)))
                plat_inc32(&n_failed_rt);
            free(e);
            return NULL;
        }
    }
    tl_rt = 0;
#ifdef MKW_PS5_NATIVE
    tl_mir = 0;
#endif
    if (e->alloc) {
        VmaAllocationInfo vi;
        vmaGetAllocationInfo(c->vma, e->alloc, &vi);
        tex_shape_made(d->format, w, h, layers, levels, vi.size);   // issue 11 (vk_texture_gpu_shapes)
        if (!tex_mirrored(t)) tex_gpu_made(vi.size);   // issue 11: old live copies a newer write covered go
        if (vi.size >= (64ull << 20))   // what fills the heap (run110: 1 571 MiB in images over 64 MiB)
            rt_log("vk: large image %.0f MiB: addr %#llx nvn fmt %#x %ux%ux%u target %d levels %u layers %u flags %#x%s",
                   vi.size / 1048576.0, (unsigned long long)k->addr, d->format, w, h, depth, d->target, levels, layers,
                   d->flags, nvn_gpu_only(k->addr) ? " (GPU pool, not aliased)" : "");
    }
    VkTexImage *p = &e->pub;
    p->image = img;
    p->format = f.vk;
    p->type = type;
    p->usage = usage;
    p->aspect = aspect_of(&f);
    p->width = w, p->height = h, p->depth = depth, p->levels = levels, p->layers = layers, p->samples = samples;
    p->drop = (uint8_t)drop;
    e->lod_pending = lod != 0;
    p->view_type = type == VK_IMAGE_TYPE_1D ? (d->target == NVN_TEXTURE_TARGET_1D_ARRAY ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D)
                 : type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D
                 : d->target == NVN_TEXTURE_TARGET_CUBEMAP && (flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) ? VK_IMAGE_VIEW_TYPE_CUBE
                 : d->target == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY && (flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
                 : layers > 1 || d->target == NVN_TEXTURE_TARGET_2D_ARRAY || d->target == NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY
                     ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    p->alpha_one = f.alpha_one;
    memcpy(p->chan, f.chan, sizeof p->chan);
    p->swz[0] = (uint8_t)d->swizzle_r, p->swz[1] = (uint8_t)d->swizzle_g;
    p->swz[2] = (uint8_t)d->swizzle_b, p->swz[3] = (uint8_t)d->swizzle_a;
    if (!(p->swz[0] | p->swz[1] | p->swz[2] | p->swz[3]))   // descriptors built without nvnTextureBuilderSetDefaults
        p->swz[0] = NVN_TEXTURE_SWIZZLE_R, p->swz[1] = NVN_TEXTURE_SWIZZLE_G, p->swz[2] = NVN_TEXTURE_SWIZZLE_B,
        p->swz[3] = NVN_TEXTURE_SWIZZLE_A;
    p->mirrored = (uint8_t)tex_mirrored(t);
    p->bound = e->bound_to != NULL;
    // MKW_GPU_ONLY_RELEASE: a render target's (depth, multisample, compressible or display) storage in a CPU_NO_ACCESS
    // pool is never read from guest memory: its guest backing goes. A packaged texture over such storage is reported.
    if (t->pool && (t->pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS) && t->mem && !p->bound) {
        int gpu_owned = !p->mirrored && !t->has_layout &&
                        ((d->flags & (NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_COMPRESSIBLE)) || d->samples > 1 ||
                         (d->format >= 0x31 && d->format <= 0x36));
        static volatile int32_t n_lost;
        if (gpu_owned) vk_mem_cna_gpu_texture((uintptr_t)t->mem, t->L.size);
        else if (p->mirrored && vk_mem_cna_lost((uintptr_t)t->mem, t->L.size))
            log_limited(&n_lost, "packaged texture %#llx (fmt %#x %ux%u) lies over released GPU-only storage: its "
                        "bytes are lost (MKW_GPU_ONLY_RELEASE)", (unsigned long long)(uintptr_t)t->mem, d->format,
                        d->width, d->height);
    }
    p->block_views = (uint8_t)block_views, p->block_ca_skipped = (uint8_t)block_ca_skipped;
    p->listed = (uint8_t)list, p->twin = listed[1];
    p->fb_usage = (uint8_t)fb_usage;

    if (!defer_init) {
        init_image(e, vk_upload_begin());
        vk_upload_end();
    }
    return e;
}

